// 在完整结果窗口边界冻结和恢复样例 Space；持久归属由调用方先行验证。
#include "engine/scene/space_management.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

#include "engine/core/log.h"
#include "engine/scene/scene_shard.h"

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
  space.m_frozenImage.reset();
}

void SceneShard::manage(Space& space, SpaceManagement& request, TimePoint now) {
  SpaceCommandResult reply;
  const auto& command = request.m_command;
  const auto phase = space.m_placement;
  const bool matches = command.m_epoch == space.m_epoch;
  try {
    Require(space.m_managed, "space is statically placed");
    Require(command.m_epoch, "epoch must be positive");
    switch (command.m_action) {
      case SpaceAction::Freeze:
      case SpaceAction::Checkpoint: {
        Require(matches &&
                    (phase == Placement::Active || phase == Placement::Frozen),
                "space is not the expected owner");
        request.m_image =
            space.m_frozenImage ? space.m_frozenImage : capture(space, now);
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
        space.m_epoch = command.m_epoch;
        space.m_placement = Placement::Active;
        break;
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
  const bool active = space.m_placement == Placement::Active;
  if (space.m_channel.m_economy)
    space.m_channel.m_economy->activate(active ? space.m_epoch : 0);
  space.m_channel.publish(space.m_state, active ? space.m_epoch : 0,
                          active && space.m_simulation
                              ? space.m_simulation->observationFrame()
                              : nullptr);
  LOG_INFO(
      "event=space_control space={} epoch={} action={} tick={} active={} ok={} "
      "reason={}",
      space.m_channel.m_config.m_id, space.m_epoch,
      static_cast<int>(command.m_action), reply.m_tick, active, reply.m_ok,
      reply.m_error);
  request.m_reply.set_value(std::move(reply));
}

}  // namespace pop
