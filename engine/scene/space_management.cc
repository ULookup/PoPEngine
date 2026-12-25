// 在完整结果窗口边界冻结和恢复样例 Space；持久归属由调用方先行验证。
#include "engine/scene/space_management.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

#include "engine/core/log.h"
#include "engine/scene/scene_shard.h"
#include "godogs/combat_delivery.h"
#include "realtime.pb.h"

namespace pop {
namespace {

// 持久记录使用 Unix 毫秒，跨实例不传递源机器单调时钟的绝对值。
std::int64_t UnixMillis() {
  return std::chrono::duration_cast<Milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// 拒绝当前状态或恢复包不满足的前置条件。命令处理会捕获该异常。
void Require(bool condition, const char* reason) {
  if (!condition) {
    throw std::invalid_argument(reason);
  }
}

}  // namespace

std::shared_ptr<const checkpoint::SpaceImage> SceneShard::capture(
    const Space& space, TimePoint now) const {
  auto image = std::make_shared<checkpoint::SpaceImage>();
  image->set_schema(1);
  image->set_decision_seq(space.m_decisionSeq);
  image->set_space_id(space.m_channel.m_config.m_id);
  image->set_owner_epoch(space.m_epoch);
  image->set_tick(space.m_state.m_tick);
  image->set_inputs(space.m_state.m_inputs);
  image->set_dispatched(space.m_state.m_dispatched);
  image->set_result_commits(space.m_state.m_resultCommits);
  const auto wall = UnixMillis();
  for (const auto& [id, entity] : space.m_entities) {
    auto* saved = image->add_entities();
    saved->set_entity_id(id);
    saved->set_generation(entity.m_binding.m_generation);
    saved->set_session_epoch(entity.m_binding.m_sessionEpoch);
    saved->set_version(entity.m_version);
    saved->set_avatar_epoch(entity.m_avatarEpoch);
    saved->set_input_seq(entity.m_inputSeq);
    if (entity.m_input && entity.m_input->m_validUntil > now) {
      const auto& input = *entity.m_input;
      const auto left =
          std::chrono::duration_cast<Milliseconds>(input.m_validUntil - now);
      saved->set_input(input.m_state.data(), input.m_state.size());
      saved->set_input_expires_unix_ms(wall + left.count());
    }
  }
  if (space.m_simulation) {
    space.m_simulation->save(*image);
  }
  return image;
}

void SceneShard::restore(Space& space, const checkpoint::SpaceImage& image,
                         const RulePackage* rules, Id new_epoch,
                         TimePoint now) {
  Require((image.schema() >= 1 && image.schema() <= 3) &&
              image.space_id() == space.m_channel.m_config.m_id &&
              image.owner_epoch() && image.owner_epoch() < new_epoch &&
              image.tick() < std::numeric_limits<std::int64_t>::max() &&
              image.result_commits() <= image.dispatched(),
          "checkpoint identity or schema mismatch");
  Require(space.m_placement != Placement::Prepared ||
              space.m_epoch < new_epoch || space.m_state.m_tick <= image.tick(),
          "obsolete preparation");
  std::map<Id, Entity> entities;
  const auto wall = UnixMillis();
  for (const auto& saved : image.entities()) {
    Entity entity{.m_binding = {.m_entity = saved.entity_id(),
                                .m_generation = saved.generation(),
                                .m_sessionEpoch = saved.session_epoch()},
                  .m_version = saved.version(),
                  .m_inputSeq = saved.input_seq()};
    entity.m_avatarEpoch = std::max<Id>(1, saved.avatar_epoch());
    Require(entity.m_binding.valid() && entity.m_version &&
                entity.m_version < std::numeric_limits<Id>::max(),
            "invalid checkpoint binding");
    if (!saved.input().empty()) {
      Bytes bytes(saved.input().size());
      std::memcpy(bytes.data(), saved.input().data(), bytes.size());
      Require(
          entity.m_inputSeq && saved.input_expires_unix_ms() > 0 &&
              (!space.m_simulation || space.m_simulation->acceptsInput(bytes)),
          "invalid checkpoint input");
      if (saved.input_expires_unix_ms() > wall) {
        const Milliseconds left(saved.input_expires_unix_ms() - wall);
        const auto maximum =
            std::chrono::duration_cast<Milliseconds>(TimePoint::max() - now);
        Require(left < maximum, "invalid checkpoint expiry");
        entity.m_input = ControlInput{.m_binding = entity.m_binding,
                                      .m_seq = entity.m_inputSeq,
                                      .m_state = std::move(bytes),
                                      .m_validUntil = now + left,
                                      .m_ownerEpoch = new_epoch};
      }
    }
    Require(entities.emplace(saved.entity_id(), std::move(entity)).second,
            "duplicate checkpoint entity");
  }
  if (space.m_simulation) {
    space.m_simulation->restore(image, rules);
  } else {
    Require(image.schema() == 1 && !image.resource_id() &&
                !image.ruleset_id() && !image.config_id() &&
                !image.rule_state() && !rules,
            "cannot restore map state without map resources");
  }
  space.m_entities = std::move(entities);
  space.m_state = {.m_tick = image.tick(),
                   .m_entities = space.m_entities.size(),
                   .m_inputs = image.inputs(),
                   .m_dispatched = image.dispatched(),
                   .m_resultCommits = image.result_commits()};
  space.m_epoch = new_epoch;
  space.m_decisionSeq = image.decision_seq();
  space.m_savedTick = image.tick();
  space.m_capturedTick = image.tick();
  space.m_placement = Placement::Prepared;
  space.m_departures.clear();
  space.m_frozenImage.reset();
}

void SceneShard::installMember(Space& space, const AvatarMember& member) {
  const auto id = member.m_binding.m_entity;
  auto it = space.m_entities.find(id);
  bool install = it == space.m_entities.end();
  if (!install && it->second.m_avatarEpoch < member.m_avatarEpoch) {
    space.m_simulation->removeAvatar(id);
    space.m_entities.erase(it);
    install = true;
  } else if (!install) {
    Require(it->second.m_avatarEpoch == member.m_avatarEpoch,
            "stale avatar arrival");
  }
  Require(bindEntity(space, member.m_binding, member.m_position) ==
              RequestStatus::Completed,
          "durable member cannot be restored");
  if (install && !member.m_carry.empty()) {
    try {
      space.m_simulation->importAvatar(member.m_binding, space.m_state.m_tick,
                                       member.m_carry);
    } catch (...) {
      space.m_simulation->removeAvatar(id);
      space.m_entities.erase(id);
      throw;
    }
  }
  space.m_entities.at(id).m_avatarEpoch = member.m_avatarEpoch;
}

void SceneShard::manage(Space& space, SpaceManagement& request, TimePoint now,
                        TimePoint logical) {
  SpaceCommandResult reply;
  const auto& command = request.m_command;
  const auto phase = space.m_placement;
  const bool matches = command.m_epoch == space.m_epoch;
  try {
    Require(space.m_managed, "space is statically placed");
    Require(command.m_epoch, "epoch must be positive");
    switch (command.m_action) {
      case SpaceAction::PrepareTruck:
      case SpaceAction::CommitTruck:
      case SpaceAction::AbortTruck: {
        // 两个 Space 在同一分片有序执行，数据库等待在 Player 线程完成。
        Require(matches && phase == Placement::Active && space.m_simulation &&
                    command.m_members.size() == 1 && command.m_decisionSeq,
                "truck origin unavailable");
        const auto xid = command.m_decisionSeq;
        const auto src = space.m_channel.m_config.m_id;
        const SpaceId dst = src == 101 ? 102 : 101;
        auto& next = m_spaces.at(dst);
        // 目标场的在途快照未考虑此次交接，撤销也会触发目标帧更新。
        // 保持双方现状，让同号重试在下一轮优先于目标场采样。
        if (next.m_step) {
          m_transferFirst = src;
          throw std::invalid_argument("truck destination busy");
        }
        Require(next.m_placement == Placement::Active && next.m_simulation &&
                    next.m_managed && next.m_simulation->resourceVersion() ==
                        space.m_simulation->resourceVersion(),
                "truck destination unavailable");
        reply.m_destinationEpoch = next.m_epoch;
        auto& origin = *space.m_simulation;
        auto& target = *next.m_simulation;
        wire::VehiclePose car;
        auto raw = origin.vehicleSnapshot();
        if (raw.empty()) {
          // 同一业务号重试只读已安装现场，禁止第二次转走。
          raw = target.vehicleSnapshot();
          Require(car.ParseFromString(raw) && car.transfer_id() == xid &&
                      car.transfer_state() == 2, "truck moved");
          if (m_transferFirst == src) m_transferFirst.reset();
          reply.m_checkpoint = raw;
          break;
        }
        Require(car.ParseFromString(raw) && target.vehicleSnapshot().empty(),
                "truck conflict");
        const auto driver = command.m_members.front().m_binding;
        Require(car.driver_id() == driver.m_entity &&
                    space.m_entities.at(driver.m_entity).m_binding == driver,
                "driver changed");
        if (command.m_action == SpaceAction::AbortTruck) {
          target.abortVehicle(xid);
          origin.abortVehicle(xid);
          if (m_transferFirst == src) m_transferFirst.reset();
          break;
        }
        for (auto who : car.occupants()) {
          if (!who) continue;
          Require(space.m_entities.contains(who) && !next.m_entities.contains(who)
                      && !space.m_departures.contains(who),
                  "passenger unavailable");
        }
        if (command.m_action == SpaceAction::PrepareTruck) {
          if (car.transfer_state() != 1) raw = origin.freezeVehicle(xid, dst);
          Require(!raw.empty() && car.ParseFromString(raw) &&
                      car.transfer_id() == xid && car.transfer_state() == 1,
                  "truck not stopped or occupied");
          if (!target.acceptsVehicle(raw)) {
            origin.abortVehicle(xid);
            throw std::invalid_argument("arrival area occupied");
          }
          reply.m_checkpoint = raw;
          break;
        }
        Require(car.transfer_id() == xid && car.transfer_state() == 1 &&
                    car.destination() == dst, "truck decision mismatch");
        std::vector<Id> installed;
        try {
          for (auto who : car.occupants()) {
            if (!who) continue;
            const auto& previous = space.m_entities.at(who);
            installMember(next, {.m_binding = previous.m_binding,
                                 .m_position = {car.x(), 0, car.z()},
                                 .m_avatarEpoch = previous.m_avatarEpoch + 1});
            installed.push_back(who);
            target.importPassenger(who, origin.offlineState(who));
            // 连接未换，保留输入水位但不带入旧控制意图。
            next.m_entities.at(who).m_inputSeq = previous.m_inputSeq;
          }
          target.installVehicle(raw);
        } catch (...) {
          for (auto who : installed) {
            target.removeAvatar(who);
            next.m_entities.erase(who);
          }
          throw;
        }
        origin.removeVehicle(xid);
        for (auto who : installed) {
          origin.removeAvatar(who);
          space.m_entities.erase(who);
        }
        space.m_state.m_entities = space.m_entities.size();
        next.m_state.m_entities = next.m_entities.size();
        // 先让目标观察者读到新成员，再通知网关切换基线。
        syncInputBindings(next);
        next.m_channel.publish(
            next.m_state, next.m_channel.nextPublication(next.m_epoch, logical),
            target.observationFrame());
        reply.m_checkpoint = target.vehicleSnapshot();
        if (m_transferFirst == src) m_transferFirst.reset();
        break;
      }
      case SpaceAction::Skill:
      case SpaceAction::Mining:
      case SpaceAction::CharacterPresence: {
        Require(matches && phase == Placement::Active && space.m_simulation &&
                    command.m_members.size() == 1,
                "presence owner changed");
        const auto binding = command.m_members.front().m_binding;
        const auto it = space.m_entities.find(binding.m_entity);
        if (it == space.m_entities.end() &&
            command.m_presence == Presence::Remove)
          break;  // 终态清理可重试。
        Require(it != space.m_entities.end() &&
                    it->second.m_binding == binding &&
                    !space.m_departures.contains(binding.m_entity),
                "presence binding changed");
        if (command.m_action == SpaceAction::Skill) {
          // 保护期结束与首次生命装配分两次到达时，战斗仍与步行共用控制资格。
          Require(space.m_simulation->controllable(binding.m_entity),
                  "not controllable");
          reply.m_checkpoint = space.m_simulation->skill(
              binding, command.m_operation, command.m_members.front().m_carry,
              command.m_account, space.m_epoch);
          break;
        }
        if (command.m_action == SpaceAction::Mining) {
          const bool controlled =
              space.m_simulation->controllable(binding.m_entity);
          reply.m_checkpoint = space.m_simulation->mining(
              binding, command.m_operation, command.m_members.front().m_carry,
              command.m_account, space.m_epoch);
          // 准入投影安装生命时同时开放控制，不等待下一次换绑或业务刷新。
          if (controlled != space.m_simulation->controllable(binding.m_entity))
            syncInputBindings(space);
          break;
        }
        const bool resumed = command.m_presence == Presence::Resume &&
                             space.m_simulation->controllable(binding.m_entity);
        const auto [position, stance] = space.m_simulation->presence(
            binding, command.m_presence, command.m_deadline);
        reply.m_position = position;
        reply.m_stance = stance;
        if (resumed) break;  // 重复恢复不能清掉玩家刚采用的输入。
        if (command.m_presence == Presence::Leave || command.m_presence == Presence::Expire)
          reply.m_offlineState = space.m_simulation->offlineState(binding.m_entity);
        it->second.m_pending.reset();
        it->second.m_input.reset();
        ++it->second.m_version;
        if (command.m_presence == Presence::Remove) {
          space.m_simulation->removeAvatar(binding.m_entity);
          space.m_entities.erase(it);
          space.m_state.m_entities = space.m_entities.size();
        }
        break;
      }
      case SpaceAction::Freeze:
      case SpaceAction::Checkpoint: {
        Require(matches &&
                    (phase == Placement::Active || phase == Placement::Frozen),
                "space is not the expected owner");
        Require(space.m_departures.empty(), "avatar cutover in progress");
        request.m_image =
            space.m_frozenImage ? space.m_frozenImage : capture(space, now);
        if (auto port = std::atomic_load(&g_combatPort))
          request.m_combatThrough = port->published();
        space.m_capturedTick = space.m_state.m_tick;
        if (command.m_action == SpaceAction::Freeze &&
            phase != Placement::Frozen) {
          // 结果窗口已在本边界消费，之后到达的旧结果没有可匹配任务。
          for (auto& [id, entity] : space.m_entities) {
            entity.m_pending.reset();
          }
          space.m_frozenImage = request.m_image;
          space.m_placement = Placement::Frozen;
        }
        break;
      }
      case SpaceAction::ConfirmCheckpoint:
        Require(
            matches &&
                (phase == Placement::Active || phase == Placement::Frozen) &&
                command.m_checkpointTick <= space.m_capturedTick,
            "checkpoint confirmation outside captured range");
        space.m_savedTick =
            std::max(space.m_savedTick, command.m_checkpointTick);
        break;
      case SpaceAction::Restore:
        Require(phase != Placement::Active && request.m_image &&
                    (command.m_epoch > space.m_epoch ||
                     (phase == Placement::Prepared && matches)),
                "target is active or has a newer epoch");
        restore(space, *request.m_image,
                command.m_rules ? &*command.m_rules : nullptr, command.m_epoch,
                now);
        break;
      case SpaceAction::Activate:
        Require((phase == Placement::Standby && command.m_epoch == 1) ||
                    (matches && (phase == Placement::Prepared ||
                                 phase == Placement::Active)),
                "activation requires initial placement or prepared successor");
        if (phase == Placement::Prepared && command.m_reconcileMembers) {
          std::set<Id> keep;
          if (const auto& map = space.m_channel.m_config.m_scene) {
            for (const auto& seed : map->m_spawns)
              keep.insert(seed.m_binding.m_entity);
          }
          for (const auto& member : command.m_members)
            keep.insert(member.m_binding.m_entity);
          std::erase_if(space.m_entities, [&](const auto& entry) {
            if (keep.contains(entry.first)) return false;
            if (space.m_simulation)
              space.m_simulation->removeAvatar(entry.first);
            return true;
          });
          for (const auto& member : command.m_members) {
            installMember(space, member);
            if (!member.m_lostUntil) continue;
            auto& entity = space.m_entities.at(member.m_binding.m_entity);
            space.m_simulation->presence(member.m_binding, Presence::Lost,
                                         member.m_lostUntil);
            entity.m_input.reset();
            entity.m_pending.reset();
            ++entity.m_version;
          }
          space.m_state.m_entities = space.m_entities.size();
        }
        if (space.m_simulation && phase != Placement::Active)
          space.m_simulation->activateWorld(request.m_initialWorld,
                                            command.m_reconcileMembers);
        space.m_epoch = command.m_epoch;
        space.m_placement = Placement::Active;
        break;
      case SpaceAction::InspectArrival:
      case SpaceAction::DepartAvatar:
      case SpaceAction::ArriveAvatar:
      case SpaceAction::FinishDeparture: {
        Require(matches && phase == Placement::Active && space.m_simulation &&
                    command.m_members.size() == 1 &&
                    !command.m_operation.empty(),
                "avatar transfer requires active space");
        const auto& member = command.m_members.front();
        const Id id = member.m_binding.m_entity;
        if (command.m_action == SpaceAction::InspectArrival) {
          Require(
              space.m_state.m_tick - space.m_savedTick <= MAX_CHECKPOINT_LAG,
              "target checkpoint behind");
          Require(space.m_simulation->acceptsArrival(id, member.m_position),
                  "target refuses avatar spawn");
        } else if (command.m_action == SpaceAction::DepartAvatar) {
          auto prior = space.m_departures.find(id);
          if (prior == space.m_departures.end()) {
            const auto it = space.m_entities.find(id);
            Require(it != space.m_entities.end() &&
                        it->second.m_binding == member.m_binding &&
                        it->second.m_avatarEpoch == member.m_avatarEpoch,
                    "stale departing avatar");
            auto frozen = member;
            frozen.m_carry = space.m_simulation->depart(member.m_binding,
                                                        space.m_state.m_tick);
            space.m_entities.erase(it);
            prior = space.m_departures
                        .emplace(id, std::make_pair(command.m_operation,
                                                    std::move(frozen)))
                        .first;
          }
          Require(prior->second.first == command.m_operation,
                  "different avatar transfer");
          reply.m_checkpoint = prior->second.second.m_carry;
        } else if (command.m_action == SpaceAction::ArriveAvatar) {
          installMember(space, member);
        } else {
          auto prior = space.m_departures.find(id);
          if (prior != space.m_departures.end() &&
              prior->second.first == command.m_operation)
            space.m_departures.erase(prior);
        }
        space.m_state.m_entities = space.m_entities.size();
        break;
      }
      case SpaceAction::Resume:
        Require(matches &&
                    (phase == Placement::Frozen || phase == Placement::Active),
                "resume requires the cancelled transfer's source epoch");
        // 冻结期间未推进 Tick；保留序号、绝对输入截止和整场已提交状态。
        space.m_frozenImage.reset();
        space.m_placement = Placement::Active;
        break;
      case SpaceAction::ValidateRules:
      case SpaceAction::SwitchRules: {
        const bool install = command.m_action == SpaceAction::SwitchRules;
        Require(space.m_simulation && command.m_rules &&
                    (matches || (phase == Placement::Standby && !install)) &&
                    (!install || phase == Placement::Active ||
                     phase == Placement::Prepared),
                "rules cannot be installed on this placement");
        if (install) {
          Require(command.m_decisionSeq &&
                      command.m_decisionSeq >= space.m_decisionSeq,
                  "obsolete release decision");
          if (command.m_decisionSeq == space.m_decisionSeq) {
            const auto [rules, config] = space.m_simulation->ruleVersions();
            Require(rules == command.m_rules->m_rulesetId &&
                        config == command.m_rules->m_configId,
                    "conflicting release decision");
            break;
          }
        }
        space.m_simulation->prepareRules(*command.m_rules, install);
        if (install) {
          space.m_decisionSeq = command.m_decisionSeq;
        }
        break;
      }
    }
    reply.m_ok = true;
  } catch (const std::exception& error) {
    reply.m_error = error.what();
  }

  reply.m_epoch = space.m_epoch;
  reply.m_tick = space.m_state.m_tick;
  reply.m_decisionSeq = space.m_decisionSeq;
  if (space.m_simulation) {
    const auto [ruleset, config] = space.m_simulation->ruleVersions();
    reply.m_rulesetId = ruleset;
    reply.m_configId = config;
  }
  if (reply.m_ok && command.m_action == SpaceAction::ValidateRules) {
    reply.m_rulesetId = command.m_rules->m_rulesetId;
    reply.m_configId = command.m_rules->m_configId;
  }
  // 同刻全部意图和接触由 resolveCombat 统一发布，不暴露半份位姿或伤害。
  if (command.m_action == SpaceAction::Skill ||
      command.m_presence == Presence::Skill) {
    reply.m_skillInstant = now;
    reply.m_skillMs = static_cast<unsigned>(
        std::chrono::duration_cast<Milliseconds>(
            now - (space.m_nextTick - TICK_STEP)).count() % TICK_STEP.count());
    request.complete(std::move(reply));
    return;
  }
  // 私有预览只消费已发布状态，不能触发整场经济激活和观察帧重新发布。
  if (command.m_action == SpaceAction::Mining && command.m_members.size() == 1 &&
      (command.m_members.front().m_carry.starts_with("view") ||
       command.m_members.front().m_carry == "cached")) {
    request.complete(std::move(reply));
    return;
  }
  const bool active = space.m_placement == Placement::Active;
  // 交接失败也可能回滚部分成员。只按照分片最终保留的实体更新控制资格。
  if (!IsInterstepAction(command.m_action) &&
      command.m_action != SpaceAction::Checkpoint &&
      command.m_action != SpaceAction::ConfirmCheckpoint &&
      command.m_action != SpaceAction::InspectArrival &&
      command.m_action != SpaceAction::ValidateRules &&
      command.m_action != SpaceAction::SwitchRules) {
    syncInputBindings(space);
  }
  if (space.m_channel.m_economy && !IsInterstepAction(command.m_action))
    space.m_channel.m_economy->activate(active ? space.m_epoch : 0);
  space.m_channel.publish(
      space.m_state,
      space.m_channel.nextPublication(active ? space.m_epoch : 0, logical),
      active && space.m_simulation ? space.m_simulation->observationFrame()
                                   : nullptr);
  // 常规技能和观察消息只更新可见帧，不向控制日志逐条同步写入。
  if (IsInterstepAction(command.m_action)) {
    request.complete(std::move(reply));
    return;
  }
  LOG_INFO(
      "event=space_control space={} epoch={} action={} tick={} active={} ok={} "
      "reason={}",
      space.m_channel.m_config.m_id, space.m_epoch,
      static_cast<int>(command.m_action), reply.m_tick, active, reply.m_ok,
      reply.m_error);
  request.complete(std::move(reply));
}

}  // namespace pop
