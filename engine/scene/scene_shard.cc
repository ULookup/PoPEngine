// 按固定步长推进分片内的各个 Space，采纳实体输入并发布运行统计。
// 计算结果在所属分片核对任务身份与版本后提交。

#include "engine/scene/scene_shard.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <stdexcept>
#include <thread>
#include <utility>

#include "engine/core/log.h"
#include "engine/scene/map_config.h"
#include "engine/scene/space_management.h"
#include "realtime.pb.h"

namespace pop {
namespace {

// 移动边界保持原始单调时钟精度。以相同原点划分战斗毫秒，负偏移向下取整。
TimePoint SceneMillisecond(TimePoint now, TimePoint boundary) {
  return boundary + std::chrono::floor<Milliseconds>(now - boundary);
}

// 只收取这一逻辑毫秒结束以前、且在本轮调度采样时已经到达的意图。
TimePoint SkillCutoff(TimePoint now, TimePoint instant) {
  return std::min(now, instant + Milliseconds(1) - Clock::duration(1));
}

// 与整机和进程利用率分开。无独立线程时钟时保留缺样。
std::int64_t ThreadCpuMicros() {
#if defined(CLOCK_THREAD_CPUTIME_ID)
  timespec value{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) == 0)
    return value.tv_sec * 1000000LL + value.tv_nsec / 1000;
#endif
  return -1;
}

// 首次进入或恢复时开启一段线程占用，不把轮询间隙算作该场耗时。
void BeginTraceSlice(SceneTrace& trace, TimePoint at) {
  trace.m_slice = at;
  trace.m_cpuStart = ThreadCpuMicros();
}

// 只在主动让出分片或发布完成时累加。本步总墙钟仍含全部等待。
void EndTraceSlice(SceneTrace& trace, TimePoint at) {
  trace.m_occupied += at - trace.m_slice;
  const auto end = ThreadCpuMicros();
  if (trace.m_cpuStart < 0 || end < trace.m_cpuStart)
    trace.m_cpuMicros = -1;
  else if (trace.m_cpuMicros >= 0)
    trace.m_cpuMicros += end - trace.m_cpuStart;
}

}  // namespace

// 每个分片独立写入有界环，只在写线程格式化。多个分片可能共用一个
// 演练目录，每行独立追加，停机时先取走最后一批再退出。
class SceneShard::PhaseWriter {
 public:
  // 创建时分配全部记录空间。路径由技能计时文件所在目录决定。
  explicit PhaseWriter(const char* path)
      : m_writer([this, path](std::stop_token stop) { run(path, stop); }) {}

  // 分片只写空闲槽，满时只增加缺样计数，不等待写线程。
  void push(SceneTrace& row) {
    const auto head = m_head.load(std::memory_order_relaxed);
    if (head - m_tail.load(std::memory_order_acquire) == m_rows.size()) {
      m_lost.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    m_rows[head % m_rows.size()] = std::move(row);
    m_head.store(head + 1, std::memory_order_release);
  }

 private:
  // 与 skill-times.tsv 使用同一单调微秒原点。列名和缺样语义见 ds_phases.py。
  static void Write(std::ofstream& out, const SceneTrace& r) {
    const auto us = [](TimePoint value) {
      return std::chrono::duration_cast<std::chrono::microseconds>(
                 value.time_since_epoch())
          .count();
    };
    out << r.m_kind << '\t' << r.m_space << '\t' << r.m_epoch << '\t'
        << r.m_tick << '\t' << us(r.m_logical) << '\t' << us(r.m_begin) << '\t'
        << us(r.m_end) << '\t' << r.m_skills << '\t' << us(r.m_regionsSent)
        << '\t' << us(r.m_regionsReady) << '\t' << us(r.m_entitiesDone)
        << '\t' << us(r.m_finishDone) << '\t' << us(r.m_regionsDone) << '\t'
        << us(r.m_skillsBegin) << '\t' << us(r.m_combatBegin) << '\t'
        << us(r.m_combatDone) << '\t' << us(r.m_published) << '\t' << r.m_who
        << '\t' << r.m_request << '\t' << r.m_intent << '\t' << us(r.m_queued)
        << '\t' << us(r.m_due) << '\t' << us(r.m_returned) << '\t'
        << r.m_firstCommit << '\t' << r.m_lastCommit << '\t'
        << us(r.m_contactsBegin) << '\t' << us(r.m_contactsDone) << '\t'
        << us(r.m_dispatchBegin) << '\t' << us(r.m_dispatchDone) << '\t'
        << r.m_loss << '\t' << r.m_binding << '\t' << r.m_generation << '\t'
        << r.m_op << '\t' << us(r.m_schedule) << '\t' << us(r.m_post) << '\t'
        << r.m_exhausted << '\t' << r.m_expired << '\t' << r.m_life << '\t'
        << us(r.m_taken) << '\t' << r.m_applied << '\t' << r.m_superseded
        << '\t' << r.m_inputExpired << '\t' << r.m_invalid << '\t'
        << r.m_cpuMicros << '\t'
        << std::chrono::duration_cast<std::chrono::microseconds>(r.m_occupied)
               .count()
        << '\t' << r.m_entities << '\t' << r.m_saveLag << std::endl;
  }

  // 每个提交记录发起者和每个命中项。逐击实际扣血与该版本最终生命分列。
  // 不写各接收者的副本、输入序号、原始请求正文或私人资源。
  static void WriteCombat(std::ofstream& out, const wire::CombatEvent& e) {
    const auto& stamp = e.publication();
    const auto& result = e.result();
    // 批末姿态按玩家生命唯一，逐击记录仍按原始下标输出，怪物没有玩家姿态。
    std::map<std::pair<Id, Id>, const wire::CombatPose*> poses;
    for (const auto& pose : e.final_poses())
      poses[{pose.entity_id(), pose.life_id()}] = &pose;
    for (int index = -1; index < result.hits_size(); ++index) {
      const auto* hit = index < 0 ? nullptr : &result.hits(index);
      const Id entity = hit ? hit->victim_id() : e.actor_id();
      const Id life = hit ? hit->victim_life() : e.life_id();
      out << e.space_id() << '\t' << stamp.owner_epoch() << '\t'
          << stamp.revision() << '\t' << stamp.logical_ms() << '\t'
          << e.commit_seq() << '\t' << e.actor_id() << '\t' << e.life_id()
          << '\t' << e.root_id() << '\t' << e.stage() << '\t' << e.segment()
          << '\t' << e.op() << '\t' << result.hit_result() << '\t'
          << result.ok() << '\t' << e.source_id() << '\t' << e.movement_tick()
          << '\t' << e.start_ms() << '\t' << e.due_ms() << '\t'
          << e.actual_ms() << '\t' << (hit ? "hit" : "actor") << '\t'
          << index << '\t' << entity << '\t' << life << '\t'
          << (hit ? hit->damage() : 0) << '\t'
          << (hit ? hit->theoretical_damage() : 0) << '\t'
          << (hit ? hit->hit_result() : 0) << '\t'
          << (hit ? hit->victim_hp() : 0);
      const auto it = poses.find({entity, life});
      if (it == poses.end()) {
        out << "\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\n";
        continue;
      }
      const auto* pose = it->second;
      out << "\t1\t" << pose->entity_generation() << '\t' << pose->action_id()
          << '\t' << pose->x() << '\t' << pose->y() << '\t' << pose->z()
          << '\t' << pose->yaw() << '\t' << pose->pitch() << '\t'
          << pose->flags() << '\t' << pose->control() << '\t' << pose->seat()
          << '\t' << pose->hp() << '\t' << pose->dead() << '\t'
          << pose->stagger_until_ms() << '\n';
    }
  }

  // 仅写线程执行文件操作。停止信号之后仍读取最后一次发布的上界。
  void run(const char* path, std::stop_token stop) {
    const auto folder = std::filesystem::path(path).parent_path();
    std::ofstream out(folder / "ds-phases.tsv", std::ios::app);
    // 同进程的分片共享演练目录，只有后台写线程之间协调表头和批次。
    static std::mutex combat_mutex;
    std::ofstream combat(folder / "ds-combat.tsv", std::ios::app);
    {
      std::lock_guard lock(combat_mutex);
      combat.seekp(0, std::ios::end);
      if (combat.tellp() == 0)
        combat << "space\towner_epoch\trevision\tlogical_ms\tcommit_seq\tactor"
                  "\tactor_life\troot\tstage\tsegment\top\tresult\tok\tsource_id"
                  "\tmovement_tick\tstart_ms\tdue_ms\tactual_ms\trole\thit_index"
                  "\tentity\tlife\tdamage\ttheoretical_damage\thit_result\tvictim_hp"
                  "\thas_pose\tentity_generation\taction_id\tx\ty\tz\tyaw\tpitch"
                  "\tflags\tcontrol\tseat\thp\tdead\tstagger_until_ms" << std::endl;
      combat << std::setprecision(std::numeric_limits<float>::max_digits10);
    }
    std::size_t tail = 0;
    while (out) {
      const bool closing = stop.stop_requested();
      const auto end = m_head.load(std::memory_order_acquire);
      while (tail < end && out) {
        auto& row = m_rows[tail % m_rows.size()];
        Write(out, row);
        if (!row.m_events.empty()) {
          std::lock_guard lock(combat_mutex);
          for (const auto& event : row.m_events) WriteCombat(combat, *event);
          combat.flush();
          row.m_events.clear();
        }
        m_tail.store(++tail, std::memory_order_release);
      }
      const auto lost = m_lost.exchange(0, std::memory_order_relaxed);
      const auto exhausted =
          SceneTrace::s_exhausted.exchange(0, std::memory_order_relaxed);
      if (lost || exhausted) {
        Write(out, {.m_kind = "loss",
                    .m_begin = Clock::now(),
                    .m_loss = lost,
                    .m_exhausted = exhausted});
      }
      if (closing || !out) break;
      std::this_thread::sleep_for(Milliseconds(20));
    }
    if (!out || !combat)
      LOG_INFO("event=scene_trace_write_failed dir={}", folder.string());
  }

  std::array<SceneTrace, 2048> m_rows;  // 每个分片预留的固定容量。
  std::atomic_size_t m_head{};          // 分片已发布的记录总数。
  std::atomic_size_t m_tail{};          // 写线程已归还的槽数。
  std::atomic_size_t m_lost{};          // 本次尚未写出的缺样数。
  std::jthread m_writer;                // 析构时先结束写线程再释放缓冲。
};

SpaceChannel::SpaceChannel(SpaceConfig config, Budgets budgets)
    : m_config(config), m_mailbox(budgets) {}

Snapshot SpaceChannel::snapshot() const {
  // 读锁与发布共用同一互斥量，保证一次复制能读到完整的一步。
  std::lock_guard lock(m_mutex);
  return m_snapshot;
}

std::optional<Snapshot> SpaceChannel::routedSnapshot(Id epoch) const {
  std::lock_guard lock(m_mutex);
  if (!epoch || epoch != m_publication.m_ownerEpoch) {
    return std::nullopt;
  }
  return m_snapshot;
}

Id SpaceChannel::ownerEpoch() const {
  std::lock_guard lock(m_mutex);
  return m_publication.m_ownerEpoch;
}

bool SpaceChannel::matchesObserver(Id epoch, EntityBinding binding) const {
  std::lock_guard lock(m_mutex);
  return epoch && epoch == m_publication.m_ownerEpoch && m_frame &&
         m_frame->matches(binding);
}

CombatSource SpaceChannel::combatSource(Id epoch, EntityBinding binding) const {
  std::lock_guard lock(m_mutex);
  if (!epoch || epoch != m_publication.m_ownerEpoch || !m_frame) return {};
  auto source = m_frame->combatSource(binding, m_snapshot.m_tick);
  if (source.m_feed) {
    source.m_frame = m_frame;
    source.m_stateVersion = m_publication.m_stateVersion;
    source.m_logicalMs = m_publication.m_logicalMs;
  }
  return source;
}

std::optional<ObserverView> SpaceChannel::observe(
    EntityBinding binding, Id epoch, std::size_t max_entities) const {
  std::shared_ptr<const ObservationFrame> frame;
  Tick tick;
  PublicationStamp publication;
  {
    std::lock_guard lock(m_mutex);
    publication = m_publication;
    if (!publication.m_ownerEpoch ||
        (epoch && epoch != publication.m_ownerEpoch)) {
      return std::nullopt;
    }
    frame = m_frame;
    tick = m_snapshot.m_tick;
  }
  if (!tick) {
    return ObserverView{.m_tick = 0, .m_entities = {}, .m_busy = true};
  }
  if (!frame) return std::nullopt;
  auto view = frame->observe(
      binding, tick, std::min<std::size_t>(max_entities, MAX_STREAM_ENTITIES));
  if (view) {
    view->m_stateVersion = publication.m_stateVersion;
    view->m_logicalMs = publication.m_logicalMs;
  }
  return view;
}

PublicationStamp SpaceChannel::nextPublication(Id active_epoch,
                                               TimePoint logical) const {
  // 只有本分片会写入版本。冻结、取消移交和无事件时也不复用旧版本。
  return {.m_ownerEpoch = active_epoch,
          .m_stateVersion = m_publication.m_stateVersion + 1,
          .m_logicalMs = std::chrono::duration_cast<Milliseconds>(
                             logical.time_since_epoch()).count()};
}

void SpaceChannel::publish(const Snapshot& snapshot, PublicationStamp publication,
                           std::shared_ptr<const ObservationFrame> frame) {
  {
    std::lock_guard lock(m_mutex);
    m_publication = publication;
    m_snapshot = snapshot;
    m_snapshot.m_durableEffects = bool(m_economy);
    m_frame.swap(frame);
    // 读帧在解锁后即可被其他线程取得，首个订阅者可能在最后一次唤醒前
    // 已经派发。取替换完成时刻，不把后续投递耗时算入首次可读时间。
    if (auto* trace = SceneTrace::s_current;
        trace && trace->m_combatDone != TimePoint{})
      trace->m_published = Clock::now();
  }
  // 场景已完成提交，释放读帧锁后只唤醒有新事件的观察者。
  // 只有场景线程能替换 m_frame。旧帧析构在锁外，避免查绑定等待空间索引释放。
  if (m_frame) m_frame->publishCombat(snapshot.m_tick, m_delivery);
}

SceneShard::SceneShard(Dispatch dispatch) : m_dispatch(std::move(dispatch)) {
  if (const char* path = std::getenv("GODOGS_SKILL_TIMES"); path && *path)
    m_phases = std::make_unique<PhaseWriter>(path);
}

SceneShard::~SceneShard() {
  // 已出队的回执不再由 Mailbox::cancelRemaining 管理。管理请求在进入
  // 区域阶段之前已答复，只清理等待本步发布的绑定、检查和输入回调。
  for (auto& [id, space] : m_spaces) {
    if (!space.m_step) continue;
    auto& current = *space.m_step;
    for (auto& item : current.m_skills) {
      auto& request = std::get<std::shared_ptr<SpaceManagement>>(
          item.m_message.m_payload);
      if (request) request->complete({.m_error = "cancelled"});
    }
    for (auto& item : current.m_controls) {
      auto& payload = item.m_message.m_payload;
      if (auto* bind = std::get_if<BindEntity>(&payload))
        bind->m_reply.set_value(RequestStatus::Cancelled);
      if (auto* inspect = std::get_if<Inspect>(&payload))
        inspect->m_reply.set_value(RequestStatus::Cancelled);
    }
    for (const auto& reply : current.m_inputs.m_actionReplies)
      if (reply) NotifyInput(reply, InputResult::Cancelled, 0);
    for (const auto& [reply, receipt] : current.m_inputs.m_replies)
      NotifyInput(reply, InputResult::Cancelled, 0);
  }
}

void SceneShard::addSpace(SpaceChannel& channel, TimePoint now,
                          std::unique_ptr<SpaceSimulation> simulation,
                          bool standby) {
  const auto insertion =
      m_spaces.emplace(channel.m_config.m_id,
                       Space{channel, now + TICK_STEP, std::move(simulation)});
  if (!insertion.second) {
    throw std::logic_error("duplicate Space on Scene shard");
  }
  auto& space = insertion.first->second;
  space.m_open = now;
  if (standby) {
    space.m_placement = Placement::Standby;
    space.m_epoch = 0;
    space.m_managed = true;
  }
  if (channel.m_economy) {
    space.m_simulation->setEconomy(channel.m_economy);
    channel.m_economy->activate(space.m_epoch);
  }
  if (channel.m_config.m_scene) {
    for (const auto& spawn : channel.m_config.m_scene->m_spawns) {
      if (bindEntity(insertion.first->second, spawn.m_binding) !=
          RequestStatus::Completed) {
        throw std::invalid_argument("could not install configured entity");
      }
    }
  }
  syncInputBindings(space);
  channel.publish(space.m_state, channel.nextPublication(space.m_epoch, now),
                  {});
}

void SceneShard::syncInputBindings(Space& space) {
  const bool active = space.m_placement == Placement::Active;
  std::vector<EntityBinding> bindings;
  if (active) {
    bindings.reserve(space.m_entities.size());
    for (const auto& [id, entity] : space.m_entities) {
      if (!space.m_simulation || space.m_simulation->controllable(id))
        bindings.push_back(entity.m_binding);
    }
  }
  space.m_channel.m_mailbox.setInputBindings(
      active ? space.m_epoch : 0, space.m_nextTick, bindings,
      space.m_state.m_tick + 1);
}

RequestStatus SceneShard::bindEntity(Space& space, EntityBinding binding,
                                     std::optional<Position> spawn,
                                     const FootState& stance) {
  if (space.m_departures.contains(binding.m_entity))
    return RequestStatus::StaleBinding;
  const auto& map = space.m_channel.m_config.m_scene;
  if (spawn && map && std::ranges::any_of(map->m_spawns, [&](const auto& seed) {
        return seed.m_binding.m_entity == binding.m_entity;
      })) {
    // 动态角色与地图预置实体共享标识空间，撞号不能取得预置实体的控制权。
    return RequestStatus::UnknownEntity;
  }
  auto it = space.m_entities.find(binding.m_entity);
  Id version = 1;
  if (it != space.m_entities.end()) {
    const auto& current = it->second.m_binding;
    if (current == binding) {
      return RequestStatus::Completed;
    }
    if (binding.m_generation < current.m_generation ||
        (binding.m_generation == current.m_generation &&
         binding.m_sessionEpoch < current.m_sessionEpoch)) {
      return RequestStatus::StaleBinding;
    }
    // 重连延续此生命周期的位姿和状态版本。重新提交出生位置不能移动它。
    if (binding.m_generation == current.m_generation) {
      spawn.reset();
      version = it->second.m_version + 1;
    }
  }

  if (spawn) {
    if (!space.m_simulation || !space.m_simulation->bindAt(binding, *spawn, stance)) {
      return RequestStatus::UnknownEntity;
    }
  } else if (space.m_simulation && !space.m_simulation->bind(binding)) {
    return RequestStatus::UnknownEntity;
  }

  // 只有模拟模块采纳绑定后才清除旧会话的序号、控制和待提交任务。
  const Id avatar_epoch =
      it == space.m_entities.end() ? 1 : it->second.m_avatarEpoch;
  space.m_entities.insert_or_assign(binding.m_entity,
                                    Entity{.m_binding = binding,
                                           .m_version = version,
                                           .m_avatarEpoch = avatar_epoch});
  return RequestStatus::Completed;
}

void SceneShard::receiveResults(Space& space, TimePoint now) {
  auto& channel = space.m_channel;
  auto batch = channel.m_mailbox.take(Lane::Result, now, now);

  // 按实体标识派发，同一窗口内的提交顺序与计算线程的完成先后无关。
  std::stable_sort(
      batch.begin(), batch.end(),
      [](const Delivery& left, const Delivery& right) {
        return std::get<WorkResult>(left.m_message.m_payload).m_key.m_entity <
               std::get<WorkResult>(right.m_message.m_payload).m_key.m_entity;
      });

  for (const auto& item : batch) {
    const auto& result = std::get<WorkResult>(item.m_message.m_payload);
    const auto& key = result.m_key;
    auto it = space.m_entities.find(key.m_entity);

    const char* reason = nullptr;  // 非空时记录丢弃原因并跳过提交。
    if (item.m_expired) {
      reason = "expired";
    } else if (it == space.m_entities.end() || !it->second.m_pending) {
      reason = "no_pending_task";
    } else if (key.m_version != it->second.m_version) {
      reason = "version_mismatch";
    } else if (key.m_resourceVersion != space.m_simulation->resourceVersion()) {
      reason = "resource_mismatch";
    } else if (key != *it->second.m_pending) {
      reason = "task_mismatch";
    }

    if (reason) {
      ++space.m_droppedResults;
      LOG_INFO(
          "event=result_discard shard={} space={} tick={} task_tick={} "
          "version={} reason={}",
          channel.m_config.m_shard, channel.m_config.m_id, space.m_state.m_tick,
          key.m_tick, key.m_version, reason);
      continue;
    }

    auto& entity = it->second;
    space.m_simulation->commit(entity.m_binding, key.m_stage, result.m_output);
    ++space.m_state.m_resultCommits;
    ++entity.m_version;
    entity.m_pending.reset();
  }
}

SceneShard::TickInputs SceneShard::receiveInputs(Space& space, TimePoint now) {
  TickInputs batch;
  auto& channel = space.m_channel;
  const Tick tick = space.m_state.m_tick;
  // 同一角色的本步候选连续排列。保留步前序号，区分迟到旧包和本步替换。
  Id selected = 0;
  Id prior_seq = 0;
  for (auto& item :
       channel.m_mailbox.take(Lane::Input, now, space.m_nextTick)) {
    auto finish = [&](InputResult result) {
      if (m_phases && std::holds_alternative<ControlInput>(
                          item.m_message.m_payload)) {
        auto& trace = *space.m_step->m_trace;
        if (result == InputResult::Applied)
          ++trace.m_applied;
        else if (result == InputResult::Superseded)
          ++trace.m_superseded;
        else if (result == InputResult::Expired)
          ++trace.m_inputExpired;
        else
          ++trace.m_invalid;
      }
      if (item.m_message.m_inputReply) {
        batch.m_replies.emplace_back(std::move(item.m_message.m_inputReply),
                                     CombatReceipt{result, tick});
      }
    };
    if (auto* action = std::get_if<CombatAction>(&item.m_message.m_payload)) {
      const auto actor = space.m_entities.find(action->m_binding.m_entity);
      if (space.m_placement != Placement::Active ||
          action->m_ownerEpoch != space.m_epoch ||
          actor == space.m_entities.end() ||
          actor->second.m_binding != action->m_binding) {
        finish(InputResult::Stale);
      } else if (!space.m_simulation ||
                 !space.m_simulation->controllable(action->m_binding.m_entity)) {
        finish(item.m_expired ? InputResult::Expired : InputResult::Invalid);
      } else {
        if (item.m_expired) {
          action->m_validUntil = std::min(action->m_validUntil, space.m_nextTick);
        }
        batch.m_actions.push_back(*action);
        batch.m_actionReplies.push_back(std::move(item.m_message.m_inputReply));
      }
      continue;
    }
    auto& input = std::get<ControlInput>(item.m_message.m_payload);
    auto it = space.m_entities.find(input.m_binding.m_entity);
    const bool chosen = selected == input.m_binding.m_entity;
    if (space.m_placement != Placement::Active ||
        input.m_ownerEpoch != space.m_epoch || it == space.m_entities.end() ||
        it->second.m_binding != input.m_binding ||
        input.m_seq <= (chosen ? prior_seq : it->second.m_inputSeq)) {
      LOG_INFO(
          "event=input_discard space={} tick={} entity={} input_seq={} "
          "reason=invalid_binding_or_sequence",
          channel.m_config.m_id, space.m_state.m_tick, input.m_binding.m_entity,
          input.m_seq);
      finish(InputResult::Stale);
      continue;
    }

    if (space.m_simulation &&
        (!space.m_simulation->controllable(input.m_binding.m_entity) ||
         !space.m_simulation->acceptsControl(input))) {
      finish(InputResult::Invalid);
      continue;
    }
    if (chosen) {
      finish(item.m_expired ? InputResult::Expired : InputResult::Superseded);
      continue;
    }
    auto& entity = it->second;
    selected = input.m_binding.m_entity;
    prior_seq = entity.m_inputSeq;
    entity.m_inputSeq = input.m_seq;
    ++entity.m_version;
    ++space.m_state.m_inputs;
    if (item.m_expired) {
      entity.m_input.reset();
      if (space.m_simulation) {
        space.m_simulation->stopInput(entity.m_binding, entity.m_inputSeq);
      }
    } else {
      entity.m_input = std::move(input);
    }
    finish(item.m_expired ? InputResult::Expired : InputResult::Applied);
    LOG_INFO(
        "event=input_applied shard={} space={} tick={} entity={} input_seq={} "
        "status={} trace={}",
        channel.m_config.m_shard, channel.m_config.m_id, space.m_state.m_tick,
        entity.m_binding.m_entity, entity.m_inputSeq,
        item.m_expired ? "expired_stop" : "applied", item.m_message.m_trace);
  }
  return batch;
}

void SceneShard::expireInput(Space& space, Entity& entity, TimePoint now) {
  if (!entity.m_input || now < entity.m_input->m_validUntil) return;
  entity.m_input.reset();
  if (space.m_simulation)
    space.m_simulation->stopInput(entity.m_binding, entity.m_inputSeq);
  ++entity.m_version;
}

void SceneShard::advanceEntities(Space& space, TimePoint now) {
  const auto& config = space.m_channel.m_config;
  for (auto& [id, entity] : space.m_entities) {
    entity.m_pending.reset();  // 上一步的回投窗口到此关闭。
    expireInput(space, entity, now);

    if (!space.m_simulation) {
      continue;
    }
    auto update = space.m_simulation->advance(
        entity.m_binding, space.m_state.m_tick,
        entity.m_input ? &*entity.m_input : nullptr);
    if (update.m_changed) {
      ++entity.m_version;
    }
    if (!update.m_work) {
      continue;
    }

    auto& request = *update.m_work;
    // 任务身份固定于派发时的承载代次，回流时只匹配该代窗口。
    WorkKey key{
        .m_space = config.m_id,
        .m_ownerEpoch = space.m_epoch,
        .m_tick = space.m_state.m_tick,
        .m_stage = request.m_stage,
        .m_version = entity.m_version,
        .m_entity = id,
        .m_generation = entity.m_binding.m_generation,
        .m_resourceVersion = space.m_simulation->resourceVersion(),
    };
    auto status = m_dispatch(
        space.m_channel,
        {key, std::move(request.m_snapshot), std::move(request.m_compute)},
        now);
    if (status == Admission::Accepted) {
      entity.m_pending = key;
      ++space.m_state.m_dispatched;
    } else {
      LOG_INFO("event=work_rejected space={} tick={} entity={} status={}",
               config.m_id, key.m_tick, id, Name(status));
    }
  }
}

void SceneShard::beginStep(Space& space, TimePoint now) {
  auto& current = space.m_step.emplace();
  current.m_now = now;
  current.m_start = Clock::now();
  if (m_phases) {
    auto& trace = current.m_trace.emplace();
    trace.m_kind = "step";
    trace.m_begin = current.m_start;
    BeginTraceSlice(trace, trace.m_begin);
  }
  auto& channel = space.m_channel;
  auto& state = space.m_state;

  auto& controls = current.m_controls;
  controls = channel.m_mailbox.take(Lane::Control, now, space.m_nextTick);
  if (space.m_simulation)
    space.m_simulation->setSceneTime(space.m_nextTick, state.m_tick);
  // 同刻先移动再判定技能。一旦本步开始计算，后续入队的意图不能补入。
  current.m_skills = channel.m_mailbox.take(
      Lane::Skill, now, SkillCutoff(now, space.m_nextTick));
  if (current.m_trace) current.m_trace->m_taken = Clock::now();
  auto pending = channel.m_mailbox.take(Lane::Mining, now, space.m_nextTick);
  for (auto& item : pending) controls.push_back(std::move(item));
  for (auto& item : controls) {
    if (auto* bind = std::get_if<BindEntity>(&item.m_message.m_payload)) {
      RequestStatus status = RequestStatus::Expired;
      if (!item.m_expired) {
        const bool new_admission =
            !space.m_entities.contains(bind->m_binding.m_entity);
        const bool lagged = state.m_tick - space.m_savedTick > MAX_CHECKPOINT_LAG;
        const Id epoch = bind->m_ownerEpoch.value_or(INITIAL_SPACE_OWNER_EPOCH);
        status = space.m_placement == Placement::Active &&
                         space.m_epoch == epoch &&
                         !(space.m_managed && lagged && new_admission)
                     ? bindEntity(space, bind->m_binding, bind->m_spawn,
                                  bind->m_stance)
                     : RequestStatus::Unavailable;
      }
      current.m_bindReplies.emplace_back(bind, status);
    }
  }

  if (!current.m_bindReplies.empty()) syncInputBindings(space);
  receiveResults(space, now);
  for (auto& item : controls) {
    if (auto* request = std::get_if<std::shared_ptr<SpaceManagement>>(
            &item.m_message.m_payload)) {
      if (item.m_expired) {
        (*request)->complete({.m_error = "expired"});
      } else {
        manage(space, **request, now, space.m_nextTick);
      }
    }
  }
  const bool active = space.m_placement == Placement::Active;
  if (active) {
    ++state.m_tick;
    if (space.m_simulation)
      space.m_simulation->setSceneTime(space.m_nextTick, state.m_tick);
  }
  current.m_inputs = receiveInputs(space, now);
  if (!active || !space.m_simulation ||
      !space.m_simulation->beginRegions(space.m_epoch, state.m_tick,
                                        space.m_nextTick))
    return;

  current.m_phase = StepPhase::Movement;
  for (auto& [id, entity] : space.m_entities) {
    expireInput(space, entity, now);
    space.m_simulation->regionInput(
        entity.m_binding, entity.m_input ? &*entity.m_input : nullptr);
  }
  space.m_simulation->dispatchRegions();
  if (current.m_trace) current.m_trace->m_regionsSent = Clock::now();
}

bool SceneShard::step(Space& space, TimePoint now) {
  if (!space.m_step)
    beginStep(space, now);
  else if (space.m_step->m_trace)
    BeginTraceSlice(*space.m_step->m_trace, Clock::now());
  auto& current = *space.m_step;
  // 等待区域会使已到期的动作继续迟到时，按原输入在本地补齐缺失结果。
  const auto urgent = [&] {
    return !current.m_skills.empty() || space.m_channel.m_mailbox.hasSkill() ||
           space.m_simulation->nextCombatTime() <= now;
  };
  if (current.m_phase == StepPhase::Movement &&
      !space.m_simulation->collectRegions(urgent())) {
    if (current.m_trace) EndTraceSlice(*current.m_trace, Clock::now());
    return false;
  }

  if (space.m_placement == Placement::Active &&
      current.m_phase != StepPhase::Vehicle) {
    if (current.m_trace && current.m_phase == StepPhase::Movement)
      current.m_trace->m_regionsReady = Clock::now();
    auto& inputs = current.m_inputs;
    auto& state = space.m_state;
    advanceEntities(space, current.m_now);
    if (current.m_trace) current.m_trace->m_entitiesDone = Clock::now();
    if (space.m_simulation) {
      space.m_simulation->allowEconomicDecisions(
          !space.m_managed ||
          state.m_tick - space.m_savedTick <= MAX_CHECKPOINT_LAG);
      auto receipts = space.m_simulation->finishStep(
          state.m_tick, space.m_nextTick, inputs.m_actions);
      if (receipts.size() != inputs.m_actions.size()) {
        throw std::logic_error("combat reply count differs from request count");
      }
      for (std::size_t i = 0; i < receipts.size(); ++i) {
        if (inputs.m_actionReplies[i]) {
          inputs.m_replies.emplace_back(std::move(inputs.m_actionReplies[i]),
                                        receipts[i]);
        }
      }
      inputs.m_actionReplies.clear();
    }
    if (current.m_trace) current.m_trace->m_finishDone = Clock::now();
    if (current.m_phase == StepPhase::Movement)
      current.m_phase = StepPhase::Vehicle;
  }

  if (current.m_phase == StepPhase::Vehicle) {
    if (!space.m_simulation->collectRegions(urgent())) {
      if (current.m_trace) EndTraceSlice(*current.m_trace, Clock::now());
      return false;
    }
    space.m_simulation->publishRegions(space.m_state.m_tick, space.m_nextTick);
    if (current.m_trace) current.m_trace->m_regionsDone = Clock::now();
  }

  const auto publication =
      resolveCombat(space, space.m_nextTick, current.m_skills, true,
                    current.m_trace ? &*current.m_trace : nullptr);

  // 将控制消息和回执一起移出，发布期间即使抛出异常也不会再次取消回执。
  auto done = std::move(current);
  space.m_step.reset();
  publishStep(space, done, publication);
  return true;
}

PublicationStamp SceneShard::resolveCombat(Space& space, TimePoint instant,
                                           std::vector<Delivery>& skills,
                                           bool movement, SceneTrace* trace) {
  space.m_open = instant + Milliseconds(1);
  const auto tick = space.m_state.m_tick;
  const bool active = space.m_placement == Placement::Active;
  if (trace) {
    trace->m_space = space.m_channel.m_config.m_id;
    trace->m_epoch = space.m_epoch;
    trace->m_tick = tick;
    trace->m_logical = instant;
    trace->m_skills = skills.size();
    trace->m_skillsBegin = Clock::now();
  }
  if (active && space.m_simulation)
    space.m_simulation->setSceneTime(instant, tick);
  for (auto& item : skills) {
    auto request = std::move(std::get<std::shared_ptr<SpaceManagement>>(
        item.m_message.m_payload));
    std::optional<SceneTrace> command;
    if (trace) {
      auto& row = command.emplace();
      row.m_kind = "skill";
      row.m_space = trace->m_space;
      row.m_epoch = trace->m_epoch;
      row.m_tick = tick;
      row.m_logical = instant;
      row.m_queued = request->m_skillQueued;
      row.m_due = request->m_skillDue;
      row.m_taken = trace->m_taken;
      row.m_expired = item.m_expired;
      row.m_begin = Clock::now();
    }
    SceneTraceScope scope(command ? &*command : nullptr);
    if (item.m_expired)
      request->complete({.m_error = "expired"});
    else
      manage(space, *request, instant, instant);
    if (command) {
      command->m_end = Clock::now();
      m_phases->push(*command);
    }
  }
  const auto publication =
      space.m_channel.nextPublication(active ? space.m_epoch : 0, instant);
  if (!active || !space.m_simulation) return publication;
  SceneTraceScope scope(trace);
  if (trace) trace->m_combatBegin = Clock::now();
  space.m_simulation->advanceCombat(instant, tick, movement, publication);
  if (trace) trace->m_combatDone = Clock::now();
  if (!movement) {
    space.m_channel.publish(space.m_state, publication,
                            space.m_simulation->observationFrame());
    if (trace) {
      trace->m_end = Clock::now();
      EndTraceSlice(*trace, trace->m_end);
      m_phases->push(*trace);
    }
  }
  return publication;
}

void SceneShard::publishStep(Space& space, PendingStep& current,
                             PublicationStamp publication) {
  const auto now = current.m_now;
  auto& channel = space.m_channel;
  const auto& config = channel.m_config;
  auto& state = space.m_state;
  const bool active = space.m_placement == Placement::Active;
  state.m_phases = active && space.m_simulation
                       ? space.m_simulation->phaseMetrics()
                       : PhaseMetrics{};
  state.m_entities = space.m_entities.size();
  {
    SceneTraceScope scope(current.m_trace ? &*current.m_trace : nullptr);
    channel.publish(
        state, publication,
        space.m_simulation ? space.m_simulation->observationFrame() : nullptr);
  }
  // 同批后续重绑或冻结可能使早先采纳的绑定失效。只对发布点的有效绑定确认。
  for (auto [bind, status] : current.m_bindReplies) {
    if (status == RequestStatus::Completed) {
      if (!active ||
          bind->m_ownerEpoch.value_or(INITIAL_SPACE_OWNER_EPOCH) !=
              space.m_epoch) {
        status = RequestStatus::Unavailable;
      } else if (space.m_entities.at(bind->m_binding.m_entity).m_binding !=
                 bind->m_binding) {
        status = RequestStatus::StaleBinding;
      }
    }
    bind->m_reply.set_value(status);
  }
  for (const auto& [reply, receipt] : current.m_inputs.m_replies) {
    NotifyInput(reply, receipt.m_result, receipt.m_tick);
  }

  for (auto& item : current.m_controls) {
    if (auto* request = std::get_if<Inspect>(&item.m_message.m_payload)) {
      request->m_reply.set_value(item.m_expired ? RequestStatus::Expired
                                                : RequestStatus::Completed);
      LOG_INFO("event=request_done space={} tick={} request_id={} expired={}",
               config.m_id, state.m_tick, request->m_requestId, item.m_expired);
    }
  }

  space.m_nextTick += TICK_STEP;
  if (current.m_trace) {
    current.m_trace->m_end = Clock::now();
    current.m_trace->m_entities = state.m_entities;
    current.m_trace->m_saveLag =
        space.m_managed ? state.m_tick - space.m_savedTick : 0;
    EndTraceSlice(*current.m_trace, current.m_trace->m_end);
    m_phases->push(*current.m_trace);
  }
  if (active && (state.m_tick == 1 || state.m_tick % 20 == 0)) {
    // lag 是相对预定截止点的调度迟到量，elapsed 是本步已耗费的执行时间。
    auto lag = std::chrono::duration_cast<Milliseconds>(std::max(
        now - (space.m_nextTick - TICK_STEP), Clock::duration::zero()));
    auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        Clock::now() - current.m_start);
    LOG_INFO(
        "event=tick shard={} space={} tick={} entities={} inputs={} "
        "dispatched={} commits={} dropped_results={} tick_lag_ms={} tick_us={} "
        "checkpoint_lag_ticks={}",
        config.m_shard, config.m_id, state.m_tick, state.m_entities,
        state.m_inputs, state.m_dispatched, state.m_resultCommits,
        space.m_droppedResults, lag.count(), elapsed.count(),
        space.m_managed ? state.m_tick - space.m_savedTick : 0);

    const auto& phase = state.m_phases;
    LOG_INFO(
        "event=scene_phases space={} tick={} contact_pairs={} projectiles={} "
        "skill_candidates={} observer_candidates={} worker_batches={} "
        "wait_us={} "
        "collision_us={} projectile_us={} lua_us={} observer_us={}",
        config.m_id, state.m_tick, phase.m_contactPairs, phase.m_projectiles,
        phase.m_skillCandidates, phase.m_observerCandidates,
        phase.m_workerBatches, phase.m_waitMicros, phase.m_collisionMicros,
        phase.m_projectileMicros, phase.m_ruleMicros, phase.m_observerMicros);

    for (Lane lane :
         {Lane::Control, Lane::Input, Lane::Result, Lane::Background,
          Lane::Skill, Lane::Mining}) {
      const auto stats = channel.m_mailbox.stats(lane, now);
      LOG_INFO(
          "event=queue space={} lane={} entries={} bytes={} oldest_ms={} "
          "merged={} rejected={} full={} stale={} invalid={} "
          "expired_at_post={} closed={} expired_at_take={} peak_entries={}",
          config.m_id, static_cast<int>(lane), stats.m_entries, stats.m_bytes,
          stats.m_oldestAge.count(), stats.m_merged, stats.m_rejected,
          stats.rejectedFor(Admission::Full),
          stats.rejectedFor(Admission::Stale),
          stats.rejectedFor(Admission::Invalid),
          stats.rejectedFor(Admission::Expired),
          stats.rejectedFor(Admission::Closed), stats.m_expired, stats.m_peak);
    }
  }
}

TimePoint SceneShard::advance(TimePoint now) {
  auto deadline = TimePoint::max();  // 各 Space 下一截止点中的最早时刻。
  const auto advance_space = [&](Space& space) {
    const auto instant = SceneMillisecond(now, space.m_nextTick);
    const auto combat_due = [&] {
      if (!space.m_simulation || space.m_placement != Placement::Active)
        return TimePoint::max();
      return std::max(space.m_open, space.m_simulation->nextCombatTime());
    };
    // 已经送往区域计算的步不能被战斗越过。补算按时间处理两个移动步
    // 范围内的事件；同一毫秒只封闭一次，不等待仍在路上的命令。
    int steps = 0;
    auto& mailbox = space.m_channel.m_mailbox;
    const auto skill_due = [&] {
      const auto target = mailbox.firstSkill(now);
      if (!target) return TimePoint::max();
      // 已发布的移动和伤害不能回拨。尚未封闭的时间按校验后的目标毫秒裁定。
      if (*target > now) return *target;
      return std::max(space.m_open, SceneMillisecond(*target, space.m_nextTick));
    };
    while (steps < MAX_CATCH_UP) {
      const auto contact = combat_due();
      const auto next = space.m_step ? contact : std::min(contact, skill_due());
      if (!space.m_step && next < space.m_nextTick && next <= instant) {
        std::optional<SceneTrace> trace;
        if (m_phases) {
          trace.emplace().m_begin = Clock::now();
          BeginTraceSlice(*trace, trace->m_begin);
        }
        auto skills = mailbox.take(Lane::Skill, now, SkillCutoff(now, next));
        if (trace) trace->m_taken = Clock::now();
        // 两次取锁之间可能出现控制权变更。等待被阻塞的角色，不封闭空时点。
        if (!skills.empty() || next == contact)
          resolveCombat(space, next, skills, false, trace ? &*trace : nullptr);
        continue;
      }
      if (!space.m_step && space.m_nextTick > now) break;
      if (space.m_step && now < space.m_step->m_poll &&
          next > now && !mailbox.hasSkill())
        break;
      if (!step(space, now)) {
        space.m_step->m_poll = now + std::chrono::microseconds(500);
        break;
      }
      ++steps;
    }

    if (steps == MAX_CATCH_UP) {
      // 达到单轮上限后仍已到期的步数，留给后续调度轮补算。
      const auto remaining = now >= space.m_nextTick
                                 ? (now - space.m_nextTick) / TICK_STEP + 1
                                 : 0;
      LOG_INFO(
          "event=catch_up shard={} space={} tick={} steps={} "
          "remaining_ticks={}",
          space.m_channel.m_config.m_shard, space.m_channel.m_config.m_id,
          space.m_state.m_tick, steps, remaining);
    }
    if (space.m_step) {
      // 正在合并中的步只按区域轮询时刻唤醒。已经到期的事件不能触发空转。
      auto poll = space.m_step->m_poll;
      const auto next = combat_due();
      if (next > now) poll = std::min(poll, next);
      deadline = std::min(deadline, poll);
      return;
    }
    const auto wake = std::min({space.m_nextTick, combat_due(), skill_due()});
    deadline = std::min(deadline, wake);
  };
  // 同步到期的两场若永远按编号调度，后者的交接会总遇到前者正在计算。
  // 每轮只确定一次顺序，正在处理的命令改变的是下一轮的优先场。
  const auto first =
      m_transferFirst ? m_spaces.find(*m_transferFirst) : m_spaces.end();
  if (first != m_spaces.end()) advance_space(first->second);
  for (auto it = m_spaces.begin(); it != m_spaces.end(); ++it)
    if (it != first) advance_space(it->second);

  // 先遍历本分片所有已到安全点的场景，再收业务取证。区域轮询到期
  // 不阻塞另一场的技能，也不能借技能优先权把同场查询一并提前。
  for (auto& [id, space] : m_spaces) {
    if (space.m_step) continue;
    if (Clock::now() >= deadline) break;
    auto& mailbox = space.m_channel.m_mailbox;
    for (auto& item : mailbox.take(Lane::Mining, now, now)) {
      auto& request = *std::get<std::shared_ptr<SpaceManagement>>(
          item.m_message.m_payload);
      if (item.m_expired) {
        request.complete({.m_error = "expired"});
      } else {
        const auto instant = SceneMillisecond(now, space.m_nextTick);
        if (space.m_simulation)
          space.m_simulation->setSceneTime(instant, space.m_state.m_tick);
        manage(space, request, now, instant);
      }
    }
  }
  return deadline;
}

}  // namespace pop
