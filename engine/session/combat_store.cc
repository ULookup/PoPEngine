// 只有 Platform 业务线程访问战斗存储。沿用现有原单、归属校验与提交事务。
#include "engine/session/combat_store.h"

#include <google/protobuf/util/json_util.h>
#include <google/protobuf/wrappers.pb.h>
#include <grpcpp/grpcpp.h>
#include <yaml-cpp/yaml.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#include "engine/core/types.h"
#include "godogs/combat_schedule.h"
#include "godogs/inventory_reader.h"
#include "services/assets/repository.h"
#include "storage/session_mysql.h"
#include "storage/world_query.h"

namespace pop {
namespace {

// 存储过程以主键分页，单行 JSON 结果必须落在原有读取缓冲区内。
constexpr std::size_t HISTORY_LIMIT = 256;

// 只用于同机时序观测。跨机器时不能拿本数值与 Worker 时钟相减。
Id Micros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             Clock::now().time_since_epoch())
      .count();
}

// 显式列出同一受击操作涉及的实体。两个执行器共享 CombatSchedule 的解析规则。
std::string Subjects(const journal::Decision& event) {
  const auto impact = journal::ReadImpact(event);
  if (impact.m_scope == journal::Access::World)
    throw std::invalid_argument("incomplete combat dependencies");
  std::string keys = "[";
  for (const auto& [kind, id] : impact.m_keys) {
    if (keys.size() > 1) keys += ",";
    keys += "[" + std::to_string(static_cast<int>(kind)) + "," +
            std::to_string(id) + "]";
  }
  return keys + "]";
}

// 用 Protobuf 的 JSON 编码保留完整原始参数，方向和大整数不转成浮点再比较。
std::string OrderInput(wire::MiningRequest intent) {
  intent.clear_finish();
  google::protobuf::BytesValue bytes;
  if (!intent.SerializeToString(bytes.mutable_value()))
    throw std::invalid_argument("invalid combat input");
  std::string encoded;
  if (!google::protobuf::util::MessageToJsonString(bytes, &encoded).ok())
    throw std::invalid_argument("invalid combat input");
  return encoded;
}

// 通用业务单固定四个数量格。
std::string Amounts(const wire::MiningRequest& q) {
  std::string amounts = "[";
  for (int i = 0; i < 4; ++i) {
    if (i) amounts += ",";
    amounts += std::to_string(i < q.amounts_size() ? q.amounts(i) : 0);
  }
  return amounts + "]";
}

// 收件过程仍由原始角色和原号定位首单。其余成员随同一个参数提交，
// 保留各自会话、装备、原请求和决定。数值均来自已绑定的 Worker。
std::string RecordFacts(const journal::Decision& event) {
  const auto str = [](auto n) { return std::to_string(n); };
  auto facts = event.facts();
  // 仅专用战斗输入和同刻组需要额外保存方向及序号。独立事件与已有在途原单保持原文。
  if (!event.intent().intent_kind() && event.peers().empty()) return facts;
  const auto end = facts.find_last_not_of(" \t\r\n");
  if (end == std::string::npos || facts[end] != '}')
    throw std::invalid_argument("invalid combat facts");
  facts.resize(end);
  facts += ",\"wire\":" + OrderInput(event.intent());
  if (event.peers().empty()) return facts + "}";
  facts += ",\"peers\":[";
  bool first = true;
  for (const auto& peer : event.peers()) {
    const auto& q = peer.intent();
    if (!first) facts += ",";
    first = false;
    google::protobuf::StringValue reason;
    reason.set_value(peer.reason());
    std::string title;
    if (!google::protobuf::util::MessageToJsonString(reason, &title).ok())
      throw std::invalid_argument("invalid combat reason");
    facts += "{\"acct\":" + str(peer.account()) +
             ",\"who\":" + str(peer.character()) +
             ",\"sess\":" + str(peer.session()) +
             ",\"rid\":" + str(q.request_id()) +
             ",\"op\":" + str(q.op()) + ",\"qty\":" + str(q.qty()) +
             ",\"quoted\":" + str(q.price_version()) +
             ",\"tool\":" + str(q.tool_id()) + ",\"slot\":" + str(q.slot()) +
             ",\"choices\":" + Amounts(q) + ",\"reason\":" + title +
             ",\"intent\":{\"site\":" + str(q.site_id()) +
             ",\"box\":" + str(q.box_id()) + ",\"ver\":" + str(q.box_version()) +
             ",\"kind\":" + str(q.kind()) + ",\"ask\":" + str(q.ask_price()) +
             ",\"cargo\":" + str(q.target_cargo()) +
             ",\"owner\":" + str(q.target_owner()) +
             ",\"cargo_ver\":" + str(q.target_version()) +
             ",\"placement\":" + str(q.placement_id()) +
             ",\"life\":" + str(q.life_id()) +
             ",\"remains\":" + str(q.remains_id()) +
             ",\"wire\":" + OrderInput(q);
    if (q.op() == 50 || q.op() == 51)
      facts += ",\"contract\":0,\"skill_root\":" + str(q.contract_id());
    else
      facts += ",\"contract\":" + str(q.contract_id());
    facts += "},\"facts\":" + peer.facts() + "}";
  }
  return facts + "]}";
}

// 短事务只核对写权并持久化。调用方拿到同一原号后才允许回收本地日志。
YAML::Node Record(const std::string& instance, const journal::Decision& event) {
  const Id received = Micros();
  const auto& q = event.intent();
  const auto str = [](auto n) { return std::to_string(n); };
  const auto subjects = Subjects(event);
  return YAML::Load(AssetScalar(
      AssetDomain::CombatInbox,
      "CALL pop_world.godogs_combat_accept(?,?,?,?,?,?,?,?,?,?,?,?,?,"
      "?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
      {str(event.account()),
       str(event.character()),
       str(event.session()),
       str(event.space()),
       instance,
       str(event.epoch()),
       str(q.request_id()),
       str(q.op()),
       str(q.qty()),
       str(q.price_version()),
       event.accepted() ? "1" : "0",
       str(q.tool_id()),
       str(q.slot()),
       Amounts(q),
       str(q.site_id()),
       str(q.box_id()),
       str(q.box_version()),
       str(q.kind()),
       str(q.ask_price()),
       str(q.target_cargo()),
       str(q.target_owner()),
       str(q.target_version()),
       str(q.placement_id()),
       event.reason(),
       RecordFacts(event),
       subjects,
       str(received)}));
}

// 领取时只占短租约。业务提交与完成标记在同一事务，超时由下一次领取恢复。
class SettlementWorkers {
 public:
  // 启动即扫描数据库。重启后即使没有新请求也能恢复上一次未执行的原单。
  SettlementWorkers() {
    if (const auto* path = std::getenv("GODOGS_PLATFORM_TIMES"))
      m_trace.open(path, std::ios::app);
    for (std::size_t i = 0; i < m_threads.size(); ++i)
      m_threads[i] =
          std::jthread([this, i](std::stop_token stop) { run(stop, i == 0); });
  }

  // 等待在途 SQL 返回，结果未知的原号留在持久收件表。
  ~SettlementWorkers() {
    for (auto& thread : m_threads) thread.request_stop();
    for (auto& queue : m_wake) queue.notify_all();
  }

  // 唤醒一个空闲线程；若错过通知，下一轮定时恢复仍会发现此行。
  void notify(bool growth) {
    ++m_generation[growth];
    m_wake[growth].notify_one();
  }

 private:
  // 每个执行线程最多持有一个原单，积压不复制到内存队列。
  void run(std::stop_token stop, bool growth) {
    bool reported = false;
    while (!stop.stop_requested()) {
      const auto generation = m_generation[growth].load();
      Id seq = 0;
      try {
        const auto claim = YAML::Load(AssetScalar(
            AssetDomain::Combat, "CALL pop_world.godogs_combat_take(?)",
            {growth ? "1" : "0"}));
        seq = claim["seq"].as<Id>();
        if (seq) {
          const auto result = AssetScalar(
              AssetDomain::Combat, "CALL pop_world.godogs_combat_execute(?)",
              {std::to_string(seq)});
          const Id committed = Micros();
          const auto reply = YAML::Load(result);
          const Id rid = claim["rid"].as<Id>();
          if (reply["ok"].as<int>() != 1 || reply["request_id"].as<Id>() != rid)
            throw std::runtime_error("combat execution result unknown");
          {
            std::lock_guard lock(m_traceMutex);
            if (m_trace.is_open())
              m_trace << seq << '\t' << claim["who"].as<Id>() << '\t' << rid
                      << '\t' << claim["op"].as<int>() << '\t'
                      << claim["received_us"].as<Id>() << '\t' << committed
                      << std::endl;
          }
          reported = false;
          notify(growth);
          continue;
        }
      } catch (const std::exception& error) {
        if (!reported)
          std::fprintf(stderr, "combat execution pending seq=%lu: %.160s\n",
                       seq, error.what());
        reported = true;
      }
      std::unique_lock lock(m_idle);
      m_wake[growth].wait_for(lock, Milliseconds(250), [&] {
        return stop.stop_requested() ||
               m_generation[growth].load() != generation;
      });
    }
  }

  std::array<std::atomic<Id>, 2> m_generation{};  // 两类收件分别唤醒。
  std::mutex m_idle;  // 仅用于空闲等待，不覆盖 SQL 执行。
  std::array<std::condition_variable, 2> m_wake;  // 关键事件与成长。
  std::mutex m_traceMutex;                        // 独立演练文件的写入顺序。
  std::ofstream m_trace;  // 序号、角色、原号、操作、接收和提交微秒。
  std::array<std::jthread, 4> m_threads;  // 一路独立成长，三路关键决定。
};

// 只有数据库确认精确原单后才能装入持久化阶段。
void ReadAcceptance(const YAML::Node& row, Id rid,
                    session::CombatAcceptance& result) {
  const Id seq = row["seq"].as<Id>();
  const int stage = row["outcome"].as<int>();
  if (row["request_id"].as<Id>() != rid || stage < 0 || stage > 4 ||
      (stage == 1 && !seq))
    throw std::runtime_error("combat acceptance mismatch");
  result.set_request_id(rid);
  result.set_seq(seq);
  result.set_outcome(static_cast<session::CombatAcceptance::Outcome>(stage));
}

// 收件、查询和资产执行采用独立资源。新接口不会把已记录当作已到账。
class CombatStoreService final : public session::CombatStore::Service {
 public:
  // 首次受理检查承载代次，重复请求必须匹配原文。临时失败保留 Worker 日志。
  grpc::Status Accept(grpc::ServerContext* context,
                      const session::CombatCommit* request,
                      session::CombatAcceptance* result) override {
    if (context->IsCancelled()) return grpc::Status::CANCELLED;
    const auto& event = request->decision();
    if (request->instance().empty() || !event.intent().request_id() ||
        !event.space() || !event.epoch() || !event.accepted() ||
        event.facts().empty())
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid combat decision"};
    try {
      ReadAcceptance(Record(request->instance(), event),
                     event.intent().request_id(), *result);
      if (result->outcome() == session::CombatAcceptance::RECORDED)
        m_workers.notify(event.intent().op() == -3);
      return grpc::Status::OK;
    } catch (const std::invalid_argument&) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid combat scope"};
    } catch (const std::exception& error) {
      const std::string_view reason(error.what());
      if (reason == "Combat inbox full")
        return {grpc::StatusCode::RESOURCE_EXHAUSTED, "combat inbox full"};
      if (reason == "Combat journal request conflict")
        return {grpc::StatusCode::ALREADY_EXISTS, "combat request conflict"};
      return {grpc::StatusCode::UNAVAILABLE, "combat recording unavailable"};
    }
  }

  // 查询原实例和原空间下的同一笔记录。重放查询不要求保留本地事实副本。
  grpc::Status Status(grpc::ServerContext* context,
                      const session::CombatCommit* request,
                      session::CombatAcceptance* result) override {
    if (context->IsCancelled()) return grpc::Status::CANCELLED;
    const auto& event = request->decision();
    const auto& q = event.intent();
    if (request->instance().empty() || !event.space() || !q.request_id())
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid combat status"};
    try {
      const auto row = YAML::Load(AssetScalar(
          AssetDomain::CombatInbox,
          "CALL pop_world.godogs_combat_status(?,?,?,?,?)",
          {request->instance(), std::to_string(event.space()),
           std::to_string(event.character()), std::to_string(q.request_id()),
           std::to_string(q.op())}));
      ReadAcceptance(row, q.request_id(), *result);
      return grpc::Status::OK;
    } catch (const std::exception&) {
      return {grpc::StatusCode::UNAVAILABLE, "combat status unavailable"};
    }
  }

  // 只读已接收的相关前置任务，不等其他玩家或随后发布的操作。
  grpc::Status Pending(grpc::ServerContext* context,
                       const session::CombatScopeQuery* request,
                       session::CombatPending* result) override {
    if (context->IsCancelled()) return grpc::Status::CANCELLED;
    try {
      const auto value =
          AssetScalar(AssetDomain::CombatInbox,
                      "CALL pop_world.godogs_combat_pending(?,?,?,?)",
                      {std::to_string(request->space()),
                       std::to_string(request->character()),
                       std::to_string(request->through_seq()),
                       request->critical_only() ? "1" : "0"});
      if (value != "0" && value != "1")
        return {grpc::StatusCode::DATA_LOSS, "invalid pending combat status"};
      result->set_pending(value == "1");
      return grpc::Status::OK;
    } catch (const std::exception&) {
      return {grpc::StatusCode::UNAVAILABLE, "combat scope unavailable"};
    }
  }

  // 接管时一次读取同一视图。SQL 先核验当前承载或已登记的目标实例与代次。
  grpc::Status RecoverScene(grpc::ServerContext* context,
                            const session::CombatSceneQuery* request,
                            session::CombatSceneState* result) override {
    if (context->IsCancelled()) return grpc::Status::CANCELLED;
    if (request->instance().empty() || !request->space() || !request->epoch())
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid scene recovery"};
    try {
      constexpr std::size_t RECOVERY_LIMIT = 2 * 1024 * 1024;
      auto db = OpenSessionMysql("POP_PLAYER_MYSQL_");
      auto facts = ExecuteWorldScalar(
          *db, "CALL pop_world.godogs_scene_recover(?,?,?)",
          {std::to_string(request->space()), request->instance(),
           std::to_string(request->epoch())},
          RECOVERY_LIMIT);
      const auto state = YAML::Load(facts);
      if (state["ok"].as<int>() != 1)
        return {grpc::StatusCode::FAILED_PRECONDITION, "scene owner changed"};
      result->set_space(request->space());
      result->set_epoch(request->epoch());
      result->set_pending(state["pending"].as<int>() != 0);
      if (!result->pending()) result->set_facts(std::move(facts));
      return grpc::Status::OK;
    } catch (const std::length_error&) {
      return {grpc::StatusCode::RESOURCE_EXHAUSTED, "scene image too large"};
    } catch (const std::exception&) {
      return {grpc::StatusCode::UNAVAILABLE, "scene recovery unavailable"};
    }
  }

  // 在历史订单之后补齐已受理战斗，包含分页期间刚执行完成的操作。
  grpc::Status Recorded(grpc::ServerContext* context,
                        const session::CombatCursor* request,
                        session::CombatPage* result) override {
    return readHistory(context, request, result, true);
  }

  // 冷启动仅传角色和原单号，避免将业务快照和实际订单内容返回给 Worker。
  grpc::Status History(grpc::ServerContext* context,
                       const session::CombatCursor* request,
                       session::CombatPage* result) override {
    return readHistory(context, request, result, false);
  }

  // 两个索引分别按各自主键分页，避免在收件与资产单据间共用游标。
  grpc::Status readHistory(grpc::ServerContext* context,
                           const session::CombatCursor* request,
                           session::CombatPage* result, bool recorded) {
    if (context->IsCancelled()) return grpc::Status::CANCELLED;
    try {
      const auto page = YAML::Load(
          AssetScalar(AssetDomain::CombatInbox,
                      recorded ? "CALL pop_world.godogs_combat_recorded(?,?,?)"
                               : "CALL pop_world.godogs_combat_history(?,?,?)",
                      {"0", std::to_string(request->after_seq()),
                       std::to_string(HISTORY_LIMIT)}));
      auto rows = page["rows"];
      if (rows.IsScalar()) rows = YAML::Load(rows.as<std::string>());
      const auto next = page["next"].as<Id>();
      if (!rows.IsSequence() || rows.size() > HISTORY_LIMIT ||
          (rows.size() && next <= request->after_seq()))
        return {grpc::StatusCode::DATA_LOSS, "invalid combat history page"};
      for (const auto& row : rows) {
        auto* key = result->add_keys();
        key->set_character(row["who"].as<Id>());
        key->set_request_id(row["rid"].as<Id>());
        if (recorded) key->set_root_id(row["root"].as<Id>());
      }
      result->set_next_seq(next);
      if (recorded) result->set_through_seq(page["through"].as<Id>());
      result->set_more(rows.size() == HISTORY_LIMIT);
      return grpc::Status::OK;
    } catch (const std::exception&) {
      return {grpc::StatusCode::UNAVAILABLE, "combat history unavailable"};
    }
  }

  // 原单不匹配是明确拒绝，数据库不可达才返回未知结果。
  grpc::Status Lookup(grpc::ServerContext* context,
                      const session::CombatLookup* request,
                      wire::MiningReply* result) override {
    if (context->IsCancelled()) return grpc::Status::CANCELLED;
    const auto& q = request->intent();
    if (!request->character() || !q.request_id())
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid combat order"};
    try {
      const auto row = YAML::Load(AssetScalar(
          AssetDomain::PlayerView, "CALL pop_world.godogs_combat_order(?,?)",
          {std::to_string(request->character()),
           std::to_string(q.request_id())}));
      if (row["pending"].as<int>(0))
        return {grpc::StatusCode::UNAVAILABLE, "combat execution pending"};
      const auto wire = row["wire"].as<std::string>("");
      const bool matches =
          row["op"] && row["op"].as<int>() == q.op() &&
          row["slot"].as<int>() == q.slot() &&
          row["qty"].as<int>() == q.qty() &&
          row["tool_id"].as<Id>() == q.tool_id() &&
          row["life_id"].as<Id>() == q.life_id() &&
          row["skill_root"].as<Id>() == q.contract_id() &&
          (wire.empty() || OrderInput(q) == "\"" + wire + "\"");
      if (!matches) {
        result->set_request_id(q.request_id());
        result->set_op(q.op());
        if (const auto next = row["recorded_segment"].as<Id>(0)) {
          result->set_reason("上挑证据不足，下压已记录，请查询下压原单 " +
                             std::to_string(next));
        } else {
          result->set_reason("原号没有可核实的结果或参数不一致，本次未重新执行");
        }
      } else {
        ReadInventory(row, *result);
      }
      return grpc::Status::OK;
    } catch (const std::exception&) {
      return {grpc::StatusCode::UNAVAILABLE, "combat order unavailable"};
    }
  }

 private:
  SettlementWorkers m_workers;  // 生命周期随 Platform 持久化服务。
};

}  // namespace

std::unique_ptr<grpc::Service> MakeCombatStore() {
  return std::make_unique<CombatStoreService>();
}

}  // namespace pop
