// 按固定步长推进分片内的各个 Space，采纳实体输入并发布运行统计。
// 计算结果在所属分片核对任务身份与版本后提交。

#include "engine/scene/scene_shard.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "engine/core/log.h"
#include "engine/scene/map_config.h"
#include "engine/scene/space_management.h"

namespace pop {

SpaceChannel::SpaceChannel(SpaceConfig config, Budgets budgets)
    : m_config(config), m_mailbox(budgets) {}

Snapshot SpaceChannel::snapshot() const {
  // 读锁与发布共用同一互斥量，保证一次复制能读到完整的一步。
  std::lock_guard lock(m_mutex);
  return m_snapshot;
}

std::optional<Snapshot> SpaceChannel::routedSnapshot(Id epoch) const {
  std::lock_guard lock(m_mutex);
  if (!epoch || epoch != m_ownerEpoch) {
    return std::nullopt;
  }
  return m_snapshot;
}

Id SpaceChannel::ownerEpoch() const {
  std::lock_guard lock(m_mutex);
  return m_ownerEpoch;
}

std::optional<ObserverView> SpaceChannel::observe(
    EntityBinding binding, Id epoch, std::size_t max_entities) const {
  std::shared_ptr<const ObservationFrame> frame;
  Tick tick;
  {
    std::lock_guard lock(m_mutex);
    if (!m_ownerEpoch || (epoch && epoch != m_ownerEpoch)) {
      return std::nullopt;
    }
    frame = m_frame;
    tick = m_snapshot.m_tick;
  }
  if (!tick) {
    return ObserverView{.m_tick = 0, .m_entities = {}, .m_busy = true};
  }
  return frame ? frame->observe(
                     binding, tick,
                     std::min<std::size_t>(max_entities, MAX_STREAM_ENTITIES))
               : std::nullopt;
}

void SpaceChannel::publish(const Snapshot& snapshot, Id active_epoch,
                           std::shared_ptr<const ObservationFrame> frame) {
  std::lock_guard lock(m_mutex);
  m_ownerEpoch = active_epoch;
  m_snapshot = snapshot;
  m_snapshot.m_durableEffects = bool(m_economy);
  m_frame = std::move(frame);
}

SceneShard::SceneShard(Dispatch dispatch) : m_dispatch(std::move(dispatch)) {}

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
  channel.publish(space.m_state, space.m_epoch, {});
}

RequestStatus SceneShard::bindEntity(Space& space, EntityBinding binding,
                                     std::optional<Position> spawn) {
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
    if (!space.m_simulation || !space.m_simulation->bindAt(binding, *spawn)) {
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
  for (auto& item :
       channel.m_mailbox.take(Lane::Input, now, space.m_nextTick)) {
    auto finish = [&](InputResult result) {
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
      } else if (!space.m_simulation) {
        finish(item.m_expired ? InputResult::Expired : InputResult::Invalid);
      } else {
        if (item.m_expired) {
          action->m_validUntil = std::min(action->m_validUntil, now);
        }
        batch.m_actions.push_back(*action);
        batch.m_actionReplies.push_back(std::move(item.m_message.m_inputReply));
      }
      continue;
    }
    auto& input = std::get<ControlInput>(item.m_message.m_payload);
    auto it = space.m_entities.find(input.m_binding.m_entity);
    if (space.m_placement != Placement::Active ||
        input.m_ownerEpoch != space.m_epoch || it == space.m_entities.end() ||
        it->second.m_binding != input.m_binding ||
        input.m_seq <= it->second.m_inputSeq) {
      LOG_INFO(
          "event=input_discard space={} tick={} entity={} input_seq={} "
          "reason=invalid_binding_or_sequence",
          channel.m_config.m_id, space.m_state.m_tick, input.m_binding.m_entity,
          input.m_seq);
      finish(InputResult::Stale);
      continue;
    }

    if (space.m_simulation &&
        !space.m_simulation->acceptsInput(input.m_state)) {
      finish(InputResult::Invalid);
      continue;
    }
    auto& entity = it->second;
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

void SceneShard::advanceEntities(Space& space, TimePoint now) {
  const auto& config = space.m_channel.m_config;
  for (auto& [id, entity] : space.m_entities) {
    entity.m_pending.reset();  // 上一步的回投窗口到此关闭。
    if (entity.m_input && now >= entity.m_input->m_validUntil) {
      entity.m_input.reset();
      if (space.m_simulation) {
        space.m_simulation->stopInput(entity.m_binding, entity.m_inputSeq);
      }
      ++entity.m_version;
    }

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

void SceneShard::step(Space& space, TimePoint now) {
  const auto start = Clock::now();  // 本步实际开始时间，用于统计执行耗时。
  auto& channel = space.m_channel;
  const auto& config = channel.m_config;
  auto& state = space.m_state;

  auto controls = channel.m_mailbox.take(Lane::Control, now, space.m_nextTick);
  std::vector<std::pair<BindEntity*, RequestStatus>> bind_replies;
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
                     ? bindEntity(space, bind->m_binding, bind->m_spawn)
                     : RequestStatus::Unavailable;
      }
      bind_replies.emplace_back(bind, status);
    }
  }

  receiveResults(space, now);
  for (auto& item : controls) {
    if (auto* request = std::get_if<std::shared_ptr<SpaceManagement>>(
            &item.m_message.m_payload)) {
      if (item.m_expired) {
        (*request)->m_reply.set_value({.m_error = "expired"});
      } else {
        manage(space, **request, now);
      }
    }
  }
  const bool active = space.m_placement == Placement::Active;
  if (active) {
    ++state.m_tick;
  }
  auto inputs = receiveInputs(space, now);
  if (active) {
    advanceEntities(space, now);
    if (space.m_simulation) {
      space.m_simulation->allowEconomicDecisions(
          !space.m_managed ||
          state.m_tick - space.m_savedTick <= MAX_CHECKPOINT_LAG);
      auto receipts =
          space.m_simulation->finishStep(state.m_tick, now, inputs.m_actions);
      if (receipts.size() != inputs.m_actions.size()) {
        throw std::logic_error("combat reply count differs from request count");
      }
      for (std::size_t i = 0; i < receipts.size(); ++i) {
        if (inputs.m_actionReplies[i]) {
          inputs.m_replies.emplace_back(std::move(inputs.m_actionReplies[i]),
                                        receipts[i]);
        }
      }
    }
  }

  state.m_phases = active && space.m_simulation
                       ? space.m_simulation->phaseMetrics()
                       : PhaseMetrics{};
  state.m_entities = space.m_entities.size();
  channel.publish(
      state, active ? space.m_epoch : 0,
      space.m_simulation ? space.m_simulation->observationFrame() : nullptr);
  // 同批后续重绑或冻结可能使早先采纳的绑定失效。只对发布点的有效绑定确认。
  for (auto [bind, status] : bind_replies) {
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
  for (const auto& [reply, receipt] : inputs.m_replies) {
    NotifyInput(reply, receipt.m_result, receipt.m_tick);
  }

  for (auto& item : controls) {
    if (auto* request = std::get_if<Inspect>(&item.m_message.m_payload)) {
      request->m_reply.set_value(item.m_expired ? RequestStatus::Expired
                                                : RequestStatus::Completed);
      LOG_INFO("event=request_done space={} tick={} request_id={} expired={}",
               config.m_id, state.m_tick, request->m_requestId, item.m_expired);
    }
  }

  space.m_nextTick += TICK_STEP;
  if (active && (state.m_tick == 1 || state.m_tick % 20 == 0)) {
    // lag 是相对预定截止点的调度迟到量，elapsed 是本步已耗费的执行时间。
    auto lag = std::chrono::duration_cast<Milliseconds>(std::max(
        now - (space.m_nextTick - TICK_STEP), Clock::duration::zero()));
    auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        Clock::now() - start);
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
         {Lane::Control, Lane::Input, Lane::Result, Lane::Background}) {
      const auto stats = channel.m_mailbox.stats(lane, now);
      LOG_INFO(
          "event=queue space={} lane={} entries={} bytes={} oldest_ms={} "
          "merged={} rejected={} full={} stale={} invalid={} "
          "expired_at_post={} closed={} expired_at_take={}",
          config.m_id, static_cast<int>(lane), stats.m_entries, stats.m_bytes,
          stats.m_oldestAge.count(), stats.m_merged, stats.m_rejected,
          stats.rejectedFor(Admission::Full),
          stats.rejectedFor(Admission::Stale),
          stats.rejectedFor(Admission::Invalid),
          stats.rejectedFor(Admission::Expired),
          stats.rejectedFor(Admission::Closed), stats.m_expired);
    }
  }
}

TimePoint SceneShard::advance(TimePoint now) {
  auto deadline = TimePoint::max();  // 各 Space 下一截止点中的最早时刻。
  for (auto& [id, space] : m_spaces) {
    int steps = 0;  // 本场在当前调度轮已推进的步数。
    while (steps < MAX_CATCH_UP && now >= space.m_nextTick) {
      step(space, now);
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
          space.m_channel.m_config.m_shard, id, space.m_state.m_tick, steps,
          remaining);
    }
    deadline = std::min(deadline, space.m_nextTick);
  }
  return deadline;
}

}  // namespace pop
