// Scene 发布内存事实。独立写线程落盘，Platform 可靠接管后即可回收该批。
// 技能命中直接由 Scene 反馈。资产查询另查 Platform 的最终提交状态。
#include "godogs/combat_delivery.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "combat_batch.pb.h"
#include "combat_store.grpc.pb.h"
#include "engine/session/platform_rpc.h"
#include "godogs/combat_schedule.h"
#include "session_rpc.pb.h"

namespace pop {
namespace {
namespace fs = std::filesystem;
using Callback = std::function<void(wire::SessionResult)>;

// 关键事实与独立成长各自拥有固定预算。包括在途、写盘和未回收的记录。
constexpr size_t LANE_CAPACITY = 2048;
constexpr size_t CAPACITY = 2 * LANE_CAPACITY;
constexpr size_t BATCH_LIMIT = 64;
constexpr size_t ACK_LIMIT = 512;
constexpr size_t HISTORY_WORDS = 1 << 20;
constexpr size_t CACHE_SETS = 2048;
constexpr size_t APPLY_THREADS = 4;  // 一路独立成长，其余线程只处理关键决定。

// 单调微秒仅用于诊断，同一台机器内作差。
Id Micros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
      Clock::now().time_since_epoch()).count();
}

// 独占文件描述符，进程退出时由操作系统释放目录锁。
struct File {
  explicit File(int fd) : m_fd(fd) {
    if (fd < 0) throw std::runtime_error("cannot open combat journal");
  }
  File(const File&) = delete;
  ~File() { ::close(m_fd); }
  int m_fd;  // 当前打开的目录或文件。
};

// 每次演练沿用本次独立数据库的目录。常驻部署可指定持久卷。
fs::path Directory() {
  auto path = std::getenv("GODOGS_COMBAT_DIR");
  auto root = std::getenv("GODOGS_TRIPS");
  if ((!path || !*path) && (!root || !*root))
    throw std::runtime_error("missing Godogs journal directory");
  auto dir = path && *path ? fs::path(path) : fs::path(root) / "combat";
  fs::create_directories(dir);
  return dir;
}

// 原单必须匹配该角色和原请求内容，收招标志可以不同。
bool Same(const wire::MiningRequest& a, const wire::MiningRequest& b) {
  auto copy = a;
  copy.set_finish(b.finish());
  return copy.SerializeAsString() == b.SerializeAsString();
}

// 只有服务器生成的固定第二段占用对应起手号。合同编号不是动作身份。
Id RootId(const wire::MiningRequest& intent) {
  if ((intent.op() == 50 || intent.op() == 51) && intent.contract_id() &&
      intent.request_id() == (intent.contract_id() ^ Id{1}))
    return intent.contract_id();
  return 0;
}

// 原单索引、查询与拒收必须覆盖整组，不能只看第一名出手者。
template <class Visit>
void ForEachMember(const journal::Decision& row, Visit visit) {
  visit(row);
  for (const auto& peer : row.peers()) visit(peer);
}

// 无论是否附带完整快照，均移除只供服务端使用的裁定。
wire::SessionResult Respond(wire::MiningReply reply, bool ready = true) {
  wire::SessionResult result;
  result.set_request_id(reply.request_id());
  result.set_status(ready ? wire::SESSION_READY : wire::SESSION_UNKNOWN);
  if (ready) {
    reply.clear_scene_facts();
    result.mutable_mining()->Swap(&reply);
  }
  return result;
}

// 旧号只回原决定，不将当时的背包或公开角色重新发布为最新快照。
void StripView(wire::MiningReply& reply) {
  reply.set_bag_max_slots(0);
  reply.clear_actors();
  reply.clear_market_entries();
  reply.clear_market_boxes();
  reply.clear_remains();
  reply.clear_contracts();
  reply.clear_escort_entries();
  reply.clear_beasts();
}

// 写线程将已经持久化的事件移出发布环。慢记录不会占用后续环形位置。
struct Fact {
  journal::Decision m_event;  // 同一接触产生的完整决定。
  Id m_decided = 0;           // 现场判定的单调微秒。
  Id m_recorded = 0;          // WAL 已同步的单调微秒。
  Id m_batch = 0;             // 所在文件的第一个序号。
  bool m_growth = false;      // 对应预留的预算。
};

// Scene 写完事件后发布序号。写线程读走数据前不会归还预算。
struct Cell {
  Fact m_fact;                    // 只有发布前的 Scene 或发布后的写线程可访问。
  std::atomic<Id> m_sequence{0};  // 最新一次完整发布的序号。
};

// 每批独立回收，只有整批得到明确终态后才释放对应的内存名额。
struct BatchState {
  size_t m_left = 0;      // 尚未可靠接管或明确失权的条数。
  size_t m_critical = 0;  // 关键事实占用量。
  size_t m_growth = 0;    // 独立成长占用量。
  bool m_fenced = false;  // 保留整批原文，供失权核查。
};

// 等待者只在调用线程阻塞期间存在，拒收不会被误当作已接收。
struct ReceiptWait {
  Id m_target;            // 本次动作已观察到的本地发布上界。
  CombatScope m_scope;    // 实际相关的角色或场景。
  bool m_fenced = false;  // 正在等待的记录已被明确拒收。
};

// 短期原单，按角色与请求号分组替换，历史单通过后台查询。
struct Receipt {
  Id m_who;                      // 原角色。
  wire::MiningRequest m_intent;   // 请求内容。
  wire::MiningReply m_reply;      // 只回放结果。
};

// 有界的组相联缓存。只有 Scene 修改，永不与后台 SQL 共用锁。
struct Recent {
  std::atomic<unsigned> m_next{0};  // 下个写位置。
  std::array<std::shared_ptr<const Receipt>, 4> m_items{};
};

// 只对未确认的可靠事件或历史查询挂起响应。队满以原号查结果。
struct Pending {
  Id m_snapshot;                 // 查询发起时的发布上界。
  SpaceId m_space;               // 已核验绑定的场景。
  Id m_who;                      // 查询的角色。
  wire::MiningRequest m_query;    // 历史号关联内容。
  wire::MiningReply m_reply;      // 等待发送的原结果。
  Callback m_done;               // 持有 RPC 完成回调。
  TimePoint m_until;             // 原 RPC 截止点。
};

// 一实例一个分发器。场景只写内存，日志、平台提交、确认与冷查询相互独立。
class Delivery final : public CombatPort {
 public:
  // 独占本地日志目录，交付与冷查询线程共用内部客户端。
  explicit Delivery(const std::string& instance)
      : m_instance(instance),
        m_store(session::CombatStore::NewStub(CombatChannel())),
        m_dir(Directory()),
        m_directory(::open(m_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)) {
    if (flock(m_directory.m_fd, LOCK_EX | LOCK_NB))
      throw std::runtime_error("combat journal already in use");
  }

 private:
  // 只等待收件事务。通信不确定时由调用方保留 WAL，按原身份重投。
  session::CombatAcceptance accept(
      const std::string& instance, const journal::Decision& event,
      std::chrono::system_clock::time_point until =
          std::chrono::system_clock::time_point::max()) {
    session::CombatCommit request;
    request.set_instance(instance);
    *request.mutable_decision() = event;
    auto result = AwaitPlatform<session::CombatAcceptance>(
        [&](auto* ctx, auto* cq) {
          return m_store->AsyncAccept(ctx, request, cq);
        },
        until);
    using Receipt = session::CombatAcceptance;
    if (result.request_id() != event.intent().request_id() ||
        (result.outcome() != Receipt::COMMITTED &&
         result.outcome() != Receipt::FENCED &&
         result.outcome() != Receipt::ACTOR_FENCED &&
         !(result.outcome() == Receipt::RECORDED && result.seq())))
      throw std::runtime_error("combat acceptance unknown");
    return result;
  }

  // 旧批次可能混合关键记录和成长。重放仍使用原承载、原请求和原始次序。
  journal::Batch readBatch(const fs::path& path) {
    journal::Batch batch;
    std::ifstream input(path, std::ios::binary);
    if (!batch.ParseFromIstream(&input) || batch.version() != 1 ||
        !batch.rows_size() || batch.rows_size() > int(LANE_CAPACITY))
      throw std::runtime_error("invalid combat journal " +
                               path.filename().string());
    return batch;
  }

  // 短暂故障按原号重试，所有尝试共用原三秒截止。未知结果保留 WAL 并停止开服。
  session::CombatAcceptance replay(const std::string& instance,
                                   const journal::Decision& row) {
    using Wall = std::chrono::system_clock;
    const auto until = Wall::now() + std::chrono::seconds(3);
    for (;;) {
      try {
        return accept(instance, row, until);
      } catch (const std::exception& error) {
        if (Wall::now() + Milliseconds(100) >= until) {
          std::fprintf(stderr,
                       "combat replay pending space=%lu request=%lu: %.180s\n",
                       row.space(), row.intent().request_id(), error.what());
          throw;
        }
        std::this_thread::sleep_for(Milliseconds(100));
      }
    }
  }

  // 独占目录内保留原件。系统重启后单调时钟可能重复，避免覆盖先前的核查文件。
  void quarantine(Id first) {
    Id name = Micros();
    fs::path target;
    do {
      target = m_dir / (std::to_string(name++) + "-" + std::to_string(first) +
                        ".fenced");
    } while (fs::exists(target));
    fs::rename(file(first), target);
  }

  // 已失权的旧号也要拦截，防止同一攻击在新服或重启后被当成新请求。
  void markRejected(const journal::Decision& row, bool lostSpace) {
    if (lostSpace) {
      auto& epoch = m_fenced[row.space()];
      epoch = std::max(epoch, row.epoch());
    }
    ForEachMember(row, [&](const auto& member) {
      if (member.intent().op() <= 0) return;
      const auto who = member.character();
      const auto rid = member.intent().request_id();
      mark(who, rid);
      if (const auto root = RootId(member.intent())) mark(who, root);
      for (auto& entry : m_cache[index(who, rid) % CACHE_SETS].m_items) {
        auto saved = std::atomic_load(&entry);
        if (saved && saved->m_who == who && saved->m_intent.request_id() == rid)
          std::atomic_compare_exchange_strong(
              &entry, &saved, std::shared_ptr<const Receipt>{});
      }
    });
  }

  // 交付线程先按日志原身份重放，再从平台分页恢复查重索引。
  void recover() {
    std::vector<Id> files;
    for (const auto& item : fs::directory_iterator(m_dir)) {
      if (item.path().extension() == ".wal") {
        files.push_back(std::stoull(item.path().stem().string()));
      } else if (item.path().extension() == ".fenced") {
        // 整批原件中也可能有已接收记录。只恢复索引，不再次提交或推断失权范围。
        const auto archived = readBatch(item.path());
        for (const auto& row : archived.rows())
          markRejected(row, false);
      }
    }
    std::sort(files.begin(), files.end());
    for (const auto first : files) {
      const auto batch = readBatch(file(first));
      bool fenced = false;
      for (const auto& row : batch.rows()) {
        const auto result = replay(batch.instance(), row);
        const bool lostSpace =
            result.outcome() == session::CombatAcceptance::FENCED;
        if (lostSpace ||
            result.outcome() == session::CombatAcceptance::ACTOR_FENCED) {
          markRejected(row, lostSpace);
          std::fprintf(stderr,
                       "combat replay fenced batch=%lu space=%lu epoch=%lu "
                       "actor=%lu request=%lu outcome=%d\n",
                       first, row.space(), row.epoch(), row.character(),
                       row.intent().request_id(), int(result.outcome()));
          fenced = true;
        } else {
          m_accepted = std::max(m_accepted, result.seq());
        }
      }
      if (fenced)
        quarantine(first);
      else
        fs::remove(file(first));
    }
    if (fsync(m_directory.m_fd))
      throw std::runtime_error("cannot sync recovered combat journal");
    // 先读历史，再覆盖已接收但尚未产生原单的记录。两页重复是幂等的。
    for (bool inbox : {false, true}) {
      session::CombatCursor cursor;
      for (;;) {
        const auto page =
            AwaitPlatform<session::CombatPage>([&](auto* ctx, auto* cq) {
              return inbox ? m_store->AsyncRecorded(ctx, cursor, cq)
                           : m_store->AsyncHistory(ctx, cursor, cq);
            });
        for (const auto& key : page.keys()) {
          mark(key.character(), key.request_id());
          if (key.root_id()) mark(key.character(), key.root_id());
        }
        if (inbox) m_accepted = std::max(m_accepted, page.through_seq());
        if (!page.more()) break;
        if (page.next_seq() <= cursor.after_seq())
          throw std::runtime_error("bad combat history cursor");
        cursor.set_after_seq(page.next_seq());
      }
    }
    if (auto path = std::getenv("GODOGS_COMBAT_TRACE"))
      m_trace.open(path, std::ios::app);
    m_tracing = m_trace.is_open();
  }

 public:
  // 启动方仅等待初始化结果，恢复失败时不开服，也不删除尚未确认的日志。
  void start() {
    std::promise<void> ready;
    auto initialized = ready.get_future();
    m_database[0] = std::thread([this, ready = std::move(ready)]() mutable {
      try {
        recover();
      } catch (...) {
        ready.set_exception(std::current_exception());
        return;
      }
      ready.set_value();
      applyLoop(true);
    });
    initialized.get();
    for (size_t i = 1; i < m_database.size(); ++i)
      m_database[i] = std::thread([this] { applyLoop(false); });
    m_writer = std::thread([this] { writeLoop(); });
    m_confirm = std::thread([this] { replyLoop(false); });
    m_lookup = std::thread([this] { replyLoop(true); });
  }

  // 先封闭预留，再让已发布记录脱离易失内存。SQL 失败不删除日志。
  ~Delivery() override {
    {
      std::lock_guard lock(m_schedule);
      m_stop = true;
    }
    m_dispatch.notify_all();
    m_wake.notify_all();
    for (auto* task : {&m_writer, &m_confirm, &m_lookup})
      if (task->joinable()) task->join();
    for (auto& task : m_database)
      if (task.joinable()) task.join();
  }

  bool reserve(bool growth) override {
    if (m_broken || m_stop) return false;
    auto& used = growth ? m_growth : m_used;
    if (used.fetch_add(1) < LANE_CAPACITY) return true;
    --used;
    return false;
  }

  void release(bool growth) override { --(growth ? m_growth : m_used); }

  bool healthy() const override { return !m_broken && !m_stop; }

  // 填入不可变决定，热回执只保留日志位置。场景不等待写入器或远端响应。
  void prepare(journal::Decision& event, Id through, SpaceId space, Id epoch,
               Id account, Id character, Id session,
               const wire::MiningRequest& intent, wire::MiningReply& reply) {
    event.set_space(space);
    event.set_epoch(epoch);
    event.set_account(account);
    event.set_character(character);
    event.set_session(session);
    *event.mutable_intent() = intent;
    event.set_accepted(reply.ok() == 1);
    event.set_reason(reply.reason());
    event.mutable_facts()->swap(*reply.mutable_scene_facts());
    reply.set_scene_facts("wal:" + std::to_string(through));
    if (intent.op() >= 0) remember(character, intent, reply);
  }

  void publish(bool growth, SpaceId space, Id epoch, Id account, Id character,
               Id session, const wire::MiningRequest& intent,
               wire::MiningReply& reply) override {
    const Id seq = ++m_last;
    auto& slot = cell(seq);
    slot.m_fact.m_growth = growth;
    slot.m_fact.m_decided = Micros();
    auto& event = slot.m_fact.m_event;
    event.Clear();
    prepare(event, seq, space, epoch, account, character, session, intent, reply);
    slot.m_sequence.store(seq, std::memory_order_release);
    m_wake.notify_all();
  }

  // 一次领取所有已预留的连续序号，只发布首格。写线程拆分独立组后才
  // 推进整个区间的同步水位。同一毫秒不会被文件边界或并发发布切断。
  void publishGroup(std::vector<CombatMember>& members) override {
    const Id first = m_last.fetch_add(members.size()) + 1;
    const Id through = first + members.size() - 1;
    auto& slot = cell(first);
    slot.m_fact.m_growth = false;
    slot.m_fact.m_decided = Micros();
    auto& event = slot.m_fact.m_event;
    event.Clear();
    for (auto& member : members) {
      auto* part = &member == &members.front() ? &event : event.add_peers();
      prepare(*part, through, member.m_space, member.m_epoch, member.m_account,
              member.m_character, member.m_session, member.m_intent,
              member.m_reply);
    }
    slot.m_sequence.store(first, std::memory_order_release);
    m_wake.notify_all();
  }

  void mark(Id who, Id request) override {
    auto key = index(who, request);
    for (unsigned i = 0; i < 5; ++i) {
      m_history[(key >> 6) % HISTORY_WORDS].fetch_or(Id{1} << (key & 63));
      key = advance(key);
    }
  }

  void remember(Id who, const wire::MiningRequest& intent,
                const wire::MiningReply& reply) override {
    mark(who, intent.request_id());
    if (const auto root = RootId(intent)) mark(who, root);
    auto& set = m_cache[index(who, intent.request_id()) % CACHE_SETS];
    auto saved = std::make_shared<Receipt>(Receipt{who, intent, reply});
    StripView(saved->m_reply);
    if (!saved->m_reply.scene_facts().starts_with("wal:"))
      saved->m_reply.clear_scene_facts();
    std::shared_ptr<const Receipt> completed = std::move(saved);
    for (auto& entry : set.m_items) {
      auto prior = std::atomic_load(&entry);
      if (!prior || prior->m_who != who ||
          prior->m_intent.request_id() != intent.request_id())
        continue;
      // 同号从缓存到起手再到接触只占一格，终态不能被迟到的进度覆盖。
      if ((prior->m_reply.ok() == 2 || prior->m_reply.ok() == 3) &&
          Same(prior->m_intent, intent))
        std::atomic_store(&entry, std::move(completed));
      return;
    }
    std::atomic_store(&set.m_items[set.m_next++ % set.m_items.size()],
                      std::move(completed));
  }

  bool query(Id who, Id request, wire::MiningReply& reply) override {
    for (auto& entry : m_cache[index(who, request) % CACHE_SETS].m_items) {
      auto saved = std::atomic_load(&entry);
      if (saved && saved->m_who == who &&
          saved->m_intent.request_id() == request) {
        reply = saved->m_reply;
        return true;
      }
    }
    return false;
  }

  bool recall(Id who, const wire::MiningRequest& intent,
              wire::MiningReply& reply) override {
    auto key = index(who, intent.request_id());
    for (auto& entry : m_cache[key % CACHE_SETS].m_items) {
      auto saved = std::atomic_load(&entry);
      if (!saved || saved->m_who != who ||
          saved->m_intent.request_id() != intent.request_id()) continue;
      if (Same(saved->m_intent, intent)) {
        reply = saved->m_reply;
      } else {
        reply.Clear();
        reply.set_request_id(intent.request_id());
        reply.set_op(intent.op());
        reply.set_reason("请求号已用于其他操作");
      }
      return true;
    }
    for (unsigned i = 0; i < 5; ++i) {
      if (!(m_history[(key >> 6) % HISTORY_WORDS] & (Id{1} << (key & 63))))
        return false;
      key = advance(key);
    }
    reply.Clear();
    reply.set_request_id(intent.request_id());
    reply.set_op(intent.op());
    reply.set_scene_facts("history");
    return true;
  }

  std::string recoverScene(SpaceId space, Id epoch) override {
    session::CombatSceneQuery query;
    query.set_instance(m_instance);
    query.set_space(space);
    query.set_epoch(epoch);
    const auto result =
        AwaitPlatform<session::CombatSceneState>([&](auto* ctx, auto* cq) {
          return m_store->AsyncRecoverScene(ctx, query, cq);
        });
    if (result.space() != space || result.epoch() != epoch || result.pending())
      return {};
    return result.facts();
  }

  Id published() const override { return m_last.load(); }

  bool recorded(SpaceId space, Id epoch, Id target, TimePoint until) override {
    std::unique_lock lock(m_schedule);
    if (!awaitReceipt(lock, target, {.m_space = space}, until)) return false;
    auto old = m_fenced.find(space);
    return old == m_fenced.end() || old->second < epoch;
  }

  // 资产或写权真正冲突时才需要等执行。RPC 期间不占用 WAL 调度锁。
  bool drain(TimePoint until, CombatScope scope) override {
    const Id target = published();
    session::CombatScopeQuery query;
    query.set_space(scope.m_space);
    query.set_character(scope.m_character);
    query.set_critical_only(scope.m_criticalOnly);
    {
      std::unique_lock lock(m_schedule);
      if (!awaitReceipt(lock, target, scope, until)) return false;
      query.set_through_seq(m_accepted);
    }
    try {
      while (!m_stop && Clock::now() < until) {
        const auto pending = AwaitPlatform<session::CombatPending>(
            [&](auto* ctx, auto* cq) {
              return m_store->AsyncPending(ctx, query, cq);
            },
            std::chrono::system_clock::now() + (until - Clock::now()));
        if (!pending.pending()) return true;
        std::this_thread::sleep_until(
            std::min(until, Clock::now() + Milliseconds(20)));
      }
    } catch (const std::exception&) {
      return false;
    }
    return false;
  }

  // 慢路径仅持有回包，RPC 不占用角色队列或战斗调度线程。
  void finish(const session::CharacterPresence& call, wire::MiningReply reply,
              Callback done, TimePoint until) {
    const auto& marker = reply.scene_facts();
    Id required = 0;
    const bool cold = marker == "history";
    if (marker.starts_with("wal:")) {
      const auto* end = marker.data() + marker.size();
      const auto parsed = std::from_chars(marker.data() + 4, end, required);
      if (parsed.ec != std::errc{} || parsed.ptr != end || !required ||
          required > m_last) {
        done(Respond(std::move(reply), false));
        return;
      }
    }
    if (!cold && !required) {
      if (reply.op() == 11) reply.set_space_id(call.entry().space());
      done(Respond(std::move(reply)));
      return;
    }
    {
      std::lock_guard guard(m_callbacks);
      auto& queue = cold ? m_cold : m_pending;
      if (queue.size() < ACK_LIMIT && !m_stop) {
        queue.push_back({.m_snapshot = cold ? published() : required,
                         .m_space = call.entry().space(),
                         .m_who = call.entry().character(),
                         .m_query = call.mining(),
                         .m_reply = std::move(reply),
                         .m_done = std::move(done),
                         .m_until = until});
        m_wake.notify_all();
        return;
      }
    }
    done(Respond(std::move(reply), false));
  }

 private:
  // 将不连续的 64 位原单分散到内存索引；位图只用于排除，不能证明单据存在。
  static Id advance(Id value) {
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
  }
  // 角色分别拥有原单号空间。
  static Id index(Id who, Id rid) {
    return advance(advance(who) ^ rid);
  }
  // 仅在接收预留时消耗容量，写入和应用共享同一个有界环。
  Cell& cell(Id seq) { return m_buffer[(seq - 1) % CAPACITY]; }
  // 只有交付线程和管理调用者可以等待，场景线程只读取发布上界。
  bool awaitReceipt(std::unique_lock<std::mutex>& lock, Id target,
                    CombatScope scope, TimePoint until) {
    if (m_durable >= target && !m_jobs.pending(target, scope)) return true;
    const auto waiter =
        m_waiting.emplace(m_waiting.end(), ReceiptWait{target, scope});
    while (!waiter->m_fenced && !m_stop && !m_broken && Clock::now() < until &&
           (m_durable < target || m_jobs.pending(target, scope)))
      m_dispatch.wait_until(lock, until);
    const bool received = !waiter->m_fenced && m_durable >= target &&
                          !m_jobs.pending(target, scope);
    m_waiting.erase(waiter);
    return received;
  }
  // 文件按本次进程内首序号命名，旧批次在打开接收前全部恢复。
  fs::path file(Id first) const {
    return m_dir / (std::to_string(first) + ".wal");
  }

  // 已接管的批次可独立释放。失权的原件留在独立文件中，决不按成功处理。
  void reclaim() {
    for (;;) {
      Id first;
      BatchState batch;
      {
        std::lock_guard lock(m_schedule);
        if (m_ready.empty()) return;
        first = m_ready.front();
        batch = m_batches.at(first);
      }
      if (batch.m_fenced)
        quarantine(first);
      else
        fs::remove(file(first));
      // 正常回收文件即使在目录同步前恢复也只会重投原号。
      {
        std::lock_guard lock(m_schedule);
        m_batches.erase(first);
        m_ready.pop_front();
      }
      m_used.fetch_sub(batch.m_critical);
      m_growth.fetch_sub(batch.m_growth);
    }
  }

  // 批次文件完成同步后才可移出发布环。交付线程只读取独立的待接收事实。
  void dispatch(Id first, Id end, journal::Batch& rows,
                std::vector<journal::Impact>& effects,
                const std::vector<Id>& decided) {
    const Id recorded = Micros();
    // 待投递副本已经在 rows 中。回收首格保留的大组缓冲，避免空闲时沿用峰值。
    for (Id i = first; i < end;) {
      auto& source = cell(i).m_fact.m_event;
      i += 1 + source.peers_size();
      journal::Decision empty;
      source.Swap(&empty);
    }
    {
      std::lock_guard lock(m_schedule);
      auto& batch = m_batches[first];
      batch.m_left = effects.size();
      for (std::size_t i = 0; i < effects.size(); ++i) {
        auto& fact = m_inflight[first + i];
        fact.m_event.Swap(rows.mutable_rows(static_cast<int>(i)));
        fact.m_growth = effects[i].m_growth;
        fact.m_decided = decided[i];
        fact.m_recorded = recorded;
        fact.m_batch = first;
        (fact.m_growth ? batch.m_growth : batch.m_critical) +=
            1 + fact.m_event.peers_size();
        m_jobs.add(first + i, std::move(effects[i]));
      }
      m_durable = end - 1;
      m_broken = false;
    }
    m_dispatch.notify_all();
  }

  // 唯一文件写线程。清理失败保留文件和容量，仍要记录已受理的后续裁定。
  void writeLoop() {
    TimePoint retry{};
    for (;;) {
      if (Clock::now() >= retry) {
        try {
          reclaim();
          retry = {};
        } catch (const std::system_error&) {
          if (retry == TimePoint{})
            std::fprintf(stderr, "combat journal cleanup pending seq=%lu\n",
                         m_durable);
          retry = Clock::now() + Milliseconds(100);
        }
      }
      const Id first = m_durable + 1;
      if (cell(first).m_sequence.load(std::memory_order_acquire) != first) {
        if (m_stop && first > m_last) return;
        std::unique_lock lock(m_sleep);
        m_wake.wait_for(lock, Milliseconds(2));
        continue;
      }
      Id end = first;
      std::vector<journal::Impact> effects;
      std::vector<Id> decided;
      journal::Batch batch;
      try {
        batch.set_version(1);
        batch.set_instance(m_instance);
        // 每批只占一种预算。成长收件积压不能扣住已接管的关键记录容量。
        const bool growth = cell(first).m_fact.m_growth;
        while (end - first < BATCH_LIMIT && cell(end).m_sequence == end &&
               cell(end).m_fact.m_growth == growth) {
          const auto& fact = cell(end).m_fact;
          const auto& event = fact.m_event;
          const auto count = 1 + event.peers_size();
          if (end != first && end - first + count > BATCH_LIMIT) break;
          journal::SplitDecisions(event, batch, effects);
          decided.resize(effects.size(), fact.m_decided);
          end += count;
        }
        const auto path = m_dir / "batch.tmp";
        File temp(::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY |
                         O_CLOEXEC | O_NOFOLLOW, 0600));
        if (!batch.SerializeToFileDescriptor(temp.m_fd) || fdatasync(temp.m_fd))
          throw std::runtime_error("combat journal write failed");
        fs::rename(path, file(first));
        if (fsync(m_directory.m_fd))
          throw std::runtime_error("combat journal sync failed");
      } catch (const std::exception&) {
        bool report;
        {
          std::lock_guard lock(m_schedule);
          report = !m_broken.exchange(true);
        }
        m_dispatch.notify_all();
        if (report)
          std::fprintf(stderr, "combat journal unavailable seq=%lu\n", first);
        if (m_stop) return;
        std::this_thread::sleep_for(Milliseconds(200));
        continue;
      }
      dispatch(first, end, batch, effects, decided);
    }
  }

  // 仅在后台取无冲突的单笔任务，超时重试到期也会唤醒等待者。
  Id take(bool growth) {
    std::unique_lock lock(m_schedule);
    while (!m_stop) {
      if (Id seq = m_jobs.take(growth)) return seq;
      const auto next = m_jobs.next(growth);
      if (next == TimePoint::max())
        m_dispatch.wait(lock);
      else
        m_dispatch.wait_until(lock, next);
    }
    return 0;
  }

  // 接收者可靠落库后才解除依赖。超时重试原单，失权不重试、不确认。
  void applyLoop(bool growth) {
    while (const Id seq = take(growth)) {
      const Fact* row;
      {
        std::lock_guard lock(m_schedule);
        row = &m_inflight.at(seq);
      }
      session::CombatAcceptance receipt;
      try {
        receipt = accept(m_instance, row->m_event);
      } catch (const std::exception& error) {
        bool report;
        {
          std::lock_guard lock(m_schedule);
          report = m_jobs.retry(seq);
        }
        m_dispatch.notify_all();
        if (report)
          std::fprintf(stderr, "combat acceptance pending seq=%lu: %.180s\n",
                       seq, error.what());
        continue;
      }
      const bool lost_space =
          receipt.outcome() == session::CombatAcceptance::FENCED;
      const bool fenced =
          lost_space ||
          receipt.outcome() == session::CombatAcceptance::ACTOR_FENCED;
      const Id accepted = Micros();
      const Id who = row->m_event.character();
      const Id rid = row->m_event.intent().request_id();
      const Id space = row->m_event.space();
      const Id epoch = row->m_event.epoch();
      const Id batch_id = row->m_batch;
      const Id decided = row->m_decided;
      const Id recorded = row->m_recorded;
      if (m_tracing) {
        std::lock_guard lock(m_traceMutex);
        ForEachMember(row->m_event, [&](const auto& member) {
          m_trace << seq << '\t' << member.character() << '\t'
                  << member.intent().request_id() << '\t'
                  << member.intent().op() << '\t' << decided << '\t'
                  << recorded << '\t' << accepted << '\t' << receipt.seq()
                  << '\t' << receipt.outcome() << '\n';
        });
        m_trace.flush();
      }
      {
        std::lock_guard lock(m_schedule);
        auto& batch = m_batches.at(row->m_batch);
        if (fenced) {
          batch.m_fenced = true;
          // 只作废当前受影响的等待，后续新会话仍可进入该场景。
          markRejected(row->m_event, lost_space);
          for (auto& wait : m_waiting)
            if (seq <= wait.m_target && m_jobs.affects(seq, wait.m_scope))
              wait.m_fenced = true;
        } else {
          m_accepted = std::max(m_accepted, receipt.seq());
        }
        if (!--batch.m_left) m_ready.push_back(row->m_batch);
        m_jobs.complete(seq);
        m_inflight.erase(seq);
      }
      m_dispatch.notify_all();
      m_wake.notify_all();
      if (fenced)
        std::fprintf(
            stderr,
            "combat owner fenced seq=%lu batch=%lu space=%lu epoch=%lu "
            "actor=%lu request=%lu outcome=%d\n",
            seq, batch_id, space, epoch, who, rid, int(receipt.outcome()));
    }
  }

  // 在调度锁内排除尚未接收的同号事件。资产状态始终另向 Platform 核对。
  bool received(const Pending& item) const {
    if (m_durable < item.m_snapshot) return false;
    for (const auto& [seq, row] : m_inflight) {
      if (seq > item.m_snapshot) break;
      const auto& event = row.m_event;
      bool pending = false;
      ForEachMember(event, [&](const auto& member) {
        if (member.character() == item.m_who && member.intent().op() > 0 &&
            (member.intent().request_id() == item.m_query.request_id() ||
             RootId(member.intent()) == item.m_query.request_id()))
          pending = true;
      });
      if (pending) return false;
    }
    return true;
  }

  // 热缓存保留的是现场结果。只有资产事务已提交才能返回查单成功。
  bool settled(const Pending& item) {
    if (m_stop || Clock::now() >= item.m_until) return false;
    try {
      session::CombatCommit query;
      query.set_instance(m_instance);
      auto& event = *query.mutable_decision();
      event.set_character(item.m_who);
      // 查收依据原场景，客户端响应只使用已经核验的新绑定。
      event.set_space(item.m_reply.space_id() ? item.m_reply.space_id()
                                              : item.m_space);
      event.mutable_intent()->set_request_id(item.m_query.request_id());
      event.mutable_intent()->set_op(item.m_reply.receipt_op());
      const auto answer = AwaitPlatform<session::CombatAcceptance>(
          [&](auto* ctx, auto* cq) {
            return m_store->AsyncStatus(ctx, query, cq);
          },
          std::chrono::system_clock::now() + (item.m_until - Clock::now()));
      return answer.request_id() == item.m_query.request_id() &&
             answer.outcome() == session::CombatAcceptance::COMMITTED;
    } catch (const std::exception&) {
      return false;
    }
  }

  // 历史命中只读原单。发生位图冲突或易失动作已经过期时要求换号，不重做动作。
  bool lookup(Pending& item) {
    if (m_stop || Clock::now() >= item.m_until) return false;
    try {
      session::CombatLookup request;
      request.set_character(item.m_who);
      *request.mutable_intent() = item.m_query;
      auto reply = AwaitPlatform<wire::MiningReply>(
          [&](grpc::ClientContext* ctx, grpc::CompletionQueue* cq) {
            // 排队和等待原单提交已经占用的时间不能额外补给本次查单。
            const auto remaining = item.m_until - Clock::now();
            const auto until = std::chrono::system_clock::now() + remaining;
            if (until < ctx->deadline()) ctx->set_deadline(until);
            return m_store->AsyncLookup(ctx, request, cq);
          });
      if (reply.request_id() != item.m_query.request_id() ||
          reply.op() != item.m_query.op())
        return false;
      item.m_reply.Swap(&reply);
      return true;
    } catch (...) {
      return false;
    }
  }

  // 历史查询和可靠回执分开调度。释放队列锁后才回调 gRPC。
  void replyLoop(bool cold) {
    auto& queue = cold ? m_cold : m_pending;
    for (;;) {
      std::unique_lock schedule(m_schedule);
      std::unique_lock lock(m_callbacks);
      const auto ready = [&](Pending& item) {
        if (m_stop || Clock::now() >= item.m_until) return true;
        return received(item);
      };
      auto found = queue.begin();
      while (found != queue.end() && !ready(*found)) ++found;
      schedule.unlock();
      if (found == queue.end()) {
        if (m_stop && queue.empty()) return;
        m_wake.wait_for(lock, Milliseconds(5));
        continue;
      }
      auto item = std::move(*found);
      queue.erase(found);
      lock.unlock();
      const bool ok = cold ? lookup(item) : settled(item);
      if (ok && (item.m_reply.op() == 11 || cold))
        item.m_reply.set_space_id(item.m_space);
      item.m_done(Respond(std::move(item.m_reply), ok));
    }
  }

  const std::string m_instance;  // 受理时的承载身份。
  // 仅交付和历史原单线程调用，等待 RPC 时不持有其他队列的锁。
  std::unique_ptr<session::CombatStore::Stub> m_store;
  const fs::path m_dir;          // 本世界、本 Worker 的专属日志目录。
  File m_directory;              // 目录独占锁。
  std::array<Cell, CAPACITY> m_buffer{};  // 有界提交环。
  std::atomic<size_t> m_used{0};          // 关键记录与预留。
  std::atomic<size_t> m_growth{0};        // 独立成长记录与预留。
  std::atomic<Id> m_last{0};              // Scene 分配的最高序号。
  Id m_durable = 0;               // 写线程已同步且进入调度器的连续序号。
  Id m_accepted = 0;              // 已见最大 Platform 收件号，仅用作查单上界。
  std::map<Id, Fact> m_inflight;  // 待接管事实，受两类预留总数限制。
  std::map<Id, BatchState> m_batches;    // 尚未回收的日志文件。
  std::deque<Id> m_ready;                // 所有行已有明确结果的文件。
  std::list<ReceiptWait> m_waiting;      // 仅由正在等待的控制或业务调用持有。
  std::map<SpaceId, Id> m_fenced;        // 各场已拒绝的最高承载代次。
  std::atomic<bool> m_stop{false};       // 正在停服。
  std::atomic<bool> m_broken{false};     // 本地记录异常，拒绝新裁定。
  std::array<Recent, CACHE_SETS> m_cache{};  // 热原单。
  std::array<std::atomic<Id>, HISTORY_WORDS> m_history{};  // 历史号位图。
  std::mutex m_schedule;                 // 只保护登记、取单、确认和原单定位。
  journal::CombatSchedule m_jobs;        // 可靠事件的提交依赖和待执行队列。
  std::condition_variable m_dispatch;    // 唤醒可提交的线程和按范围等待的业务。
  std::mutex m_callbacks;                // 只保护两个有界回执队列。
  std::mutex m_sleep;                    // 仅后台线程使用的休眠互斥量。
  std::condition_variable_any m_wake;    // 进度变化唤醒后台工作。
  std::deque<Pending> m_pending;         // 待可靠确认的回执。
  std::deque<Pending> m_cold;            // 冷查询。
  std::thread m_writer;                  // 本地日志线程。
  std::array<std::thread, APPLY_THREADS>
      m_database;                        // 首线程恢复，随后并发提交。
  std::thread m_confirm;                 // 可靠确认线程。
  std::thread m_lookup;                  // 历史原单查询线程。
  bool m_tracing = false;                // 只在启动恢复时确定是否开启采样。
  std::mutex m_traceMutex;               // 同一行采样不与其他交付线程交错。
  std::ofstream m_trace;                 // 可选演练采样，由后台线程写。
};
}  // namespace

CombatDelivery::CombatDelivery(const std::string& instance) {
  auto owner = std::make_shared<Delivery>(instance);
  owner->start();
  std::atomic_store(&g_combatPort, std::shared_ptr<CombatPort>(std::move(owner)));
}

CombatDelivery::~CombatDelivery() {
  std::atomic_store(&g_combatPort, std::shared_ptr<CombatPort>{});
}

void FinishCombat(const session::CharacterPresence& call, wire::MiningReply reply,
                  Callback done, TimePoint until) {
  if (auto owner = std::static_pointer_cast<Delivery>(std::atomic_load(&g_combatPort)))
    owner->finish(call, std::move(reply), std::move(done), until);
  else
    done(Respond(std::move(reply), false));
}
}  // namespace pop
