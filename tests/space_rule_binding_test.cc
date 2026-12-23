// 通过真实 GameWorker 验证按场隔离的规则，以及地图实体入场、重绑与恢复。
#include <chrono>
#include <cstddef>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "engine/core/config.h"
#include "engine/scene/map_config.h"
#include "services/game_worker.h"
#include "space_checkpoint.pb.h"

namespace {
using namespace pop;
using namespace std::chrono_literals;

// 将观察结果中的缺失或不匹配报告给 CTest。
void Check(bool matches, const std::string& message) {
  if (!matches) {
    throw std::runtime_error(message);
  }
}

// 提交实际控制输入并等待 Scene 发布本步后的完成回执。
InputResult Submit(GameWorker& worker, SpaceId space, EntityBinding binding,
                   Id seq, char action, Id epoch = 1) {
  auto reply = std::make_shared<std::promise<InputResult>>();
  auto done = reply->get_future();
  ControlInput input{
      .m_binding = binding,
      .m_seq = seq,
      .m_state = {static_cast<std::byte>(action)},
      .m_validUntil = Clock::now() + 1s,
      .m_ownerEpoch = epoch,
  };
  const auto status = worker.postInput(
      space, std::move(input), {},
      [reply](InputResult result, Tick) { reply->set_value(result); });
  Check(status == Admission::Accepted, "input not admitted");
  Check(done.wait_for(2s) == std::future_status::ready, "input timed out");
  return done.get();
}

// 通过正式入口等待一条新控制状态生效。
void Send(GameWorker& worker, SpaceId space, EntityBinding binding, Id seq,
          char action) {
  const auto result = Submit(worker, space, binding, seq, action);
  Check(result == InputResult::Applied, "input did not reach Scene");
}

// 按游戏观察入口读同一场自己的已发布位置。
VisibleEntity Self(const GameWorker& worker, SpaceId space, EntityBinding me) {
  const auto view = worker.observe(space, me);
  if (view) {
    for (const auto& entity : view->m_entities) {
      if (entity.m_entity == me.m_entity) {
        return entity;
      }
    }
  }
  throw std::runtime_error("missing observer in Space " +
                           std::to_string(space));
}

// 模拟已取得席位的可信调用方，等待 Scene 安装此会话绑定的本地回执。
RequestStatus Attach(GameWorker& worker, SpaceId space, EntityBinding binding,
                     Id epoch, std::optional<Position> spawn = {}) {
  BindEntity request{.m_binding = binding,
                     .m_reply = {},
                     .m_ownerEpoch = epoch,
                     .m_spawn = spawn};
  auto done = request.m_reply.get_future();
  const auto admission = worker.bindEntity(space, std::move(request));
  Check(admission == Admission::Accepted, "attach did not reach mailbox");
  Check(done.wait_for(2s) == std::future_status::ready, "attach timed out");
  return done.get();
}

// 用配置之外的角色验证出生点、入场重试以及接管后重连的控制资格。
void CheckDynamicAdmission(const Config& config) {
  const auto& placement = config.m_spaces.at(0);
  const SpaceId space = placement.m_id;
  const Position spawn = placement.m_scene->m_spawns.at(0).m_position;
  const EntityBinding first{
      .m_entity = 901, .m_generation = 1, .m_sessionEpoch = 1};
  GameWorker source(config, {}, true);
  const auto active = source.manageSpace(space, {SpaceAction::Activate, 1});
  Check(active.m_ok, "source did not activate");

  auto reserved_id = placement.m_scene->m_spawns.at(0).m_binding;
  ++reserved_id.m_sessionEpoch;
  const auto collision = Attach(source, space, reserved_id, 1, spawn);
  Check(collision == RequestStatus::UnknownEntity &&
            !source.observe(space, reserved_id),
        "dynamic admission took control of a map entity");
  const auto invalid = Attach(source, space, first, 1, Position{-2, 0, 0});
  Check(
      invalid == RequestStatus::UnknownEntity && !source.observe(space, first),
      "invalid spawn installed a binding");
  const auto joined = Attach(source, space, first, 1, spawn);
  Check(joined == RequestStatus::Completed, "dynamic avatar did not join");
  const auto initial = Self(source, space, first);
  Check(initial.m_x == spawn.m_x && initial.m_z == spawn.m_z,
        "dynamic avatar not visible at the assigned position");
  Send(source, space, first, 1, '0');
  const Position other{spawn.m_x + 1, spawn.m_y, spawn.m_z};
  const auto retry = Attach(source, space, first, 1, other);
  const auto repeated = Submit(source, space, first, 1, '0');
  Check(retry == RequestStatus::Completed && repeated == InputResult::Stale &&
            Self(source, space, first).m_x == spawn.m_x &&
            source.snapshot(space)->m_entities ==
                placement.m_scene->m_spawns.size() + 1,
        "repeated admission moved, duplicated or reset the avatar");

  const auto frozen = source.manageSpace(space, {SpaceAction::Freeze, 1});
  Check(frozen.m_ok, "could not freeze dynamic avatar");
  GameWorker target(config, {}, true);
  const auto restored =
      target.manageSpace(space, {.m_action = SpaceAction::Restore,
                                 .m_epoch = 2,
                                 .m_checkpoint = frozen.m_checkpoint});
  Check(restored.m_ok, "checkpoint lost a dynamic avatar");
  const auto successor = target.manageSpace(space, {SpaceAction::Activate, 2});
  Check(successor.m_ok, "target did not activate");
  auto next = first;
  ++next.m_sessionEpoch;
  BindEntity obsolete{.m_binding = next, .m_reply = {}, .m_ownerEpoch = 1};
  const auto stale_route = target.bindEntity(space, std::move(obsolete));
  Check(stale_route == Admission::UnknownSpace && target.observe(space, first),
        "obsolete route replaced the restored session binding");
  const auto rebound = Attach(target, space, next, 2, other);
  const auto old_input = target.postInput(
      space, ControlInput{first, 2, {std::byte{'x'}}, Clock::now() + 1s, 2});
  const auto fresh_input = Submit(target, space, next, 1, '0', 2);
  Check(rebound == RequestStatus::Completed && !target.observe(space, first) &&
            old_input == Admission::Stale &&
            fresh_input == InputResult::Applied &&
            Self(target, space, next).m_x == spawn.m_x,
        "reconnect lost position or failed to isolate old controls");
}

// 以正式输入回执等待可观察的位移，覆盖真实计算池的异步结果提交。
VisibleEntity MoveAndStop(GameWorker& worker, SpaceId space, EntityBinding me,
                          Id& seq, char direction, const Position& from) {
  const auto deadline = Clock::now() + 2s;
  do {
    Send(worker, space, me, ++seq, direction);
    const auto current = Self(worker, space, me);
    if (current.m_x != from.m_x || current.m_z != from.m_z) {
      Send(worker, space, me, ++seq, '0');
      return Self(worker, space, me);
    }
  } while (Clock::now() < deadline);
  throw std::runtime_error("no movement in Space " + std::to_string(space));
}

// 目标只读预装后收到损坏的最终包，原先的完整准备态仍可激活并拒绝重复序号。
void CheckHandoff(GameWorker& worker, const Config& config, SpaceId space,
                  SpaceId other_space, EntityBinding binding, Id sequence,
                  VisibleEntity expected, const RulePackage& rules) {
  Send(worker, space, binding, ++sequence, '0');
  auto frozen = worker.manageSpace(space, {SpaceAction::Freeze, 1});
  Check(frozen.m_ok && !worker.observe(space, binding) &&
            worker.ownerEpoch(other_space) == 1,
        "freeze did not isolate the selected Space");

  GameWorker target(config, {}, true);
  auto prepared =
      target.manageSpace(space, {.m_action = SpaceAction::Restore,
                                 .m_epoch = 2,
                                 .m_checkpoint = frozen.m_checkpoint,
                                 .m_rules = rules});
  Check(prepared.m_ok && prepared.m_tick == frozen.m_tick &&
            prepared.m_rulesetId == rules.m_rulesetId &&
            !target.observe(space, binding),
        "prepared target should match the cutover and remain read-only");

  checkpoint::SpaceImage damaged;
  Check(damaged.ParseFromString(frozen.m_checkpoint), "invalid source package");
  const auto rule_state = damaged.rule_state();
  Check(rule_state > 0, "released rule did not commit its state");
  damaged.mutable_entities(0)->set_x(-1);
  auto rejected_restore =
      target.manageSpace(space, {.m_action = SpaceAction::Restore,
                                 .m_epoch = 2,
                                 .m_checkpoint = damaged.SerializeAsString(),
                                 .m_rules = rules});
  auto target_active = target.manageSpace(space, {SpaceAction::Activate, 2});
  auto obsolete =
      target.manageSpace(space, {.m_action = SpaceAction::SwitchRules,
                                 .m_epoch = 2,
                                 .m_rules = rules,
                                 .m_decisionSeq = 1});
  Check(!obsolete.m_ok && obsolete.m_decisionSeq == 2,
        "restored target forgot the release decision watermark");
  Check(!rejected_restore.m_ok && target_active.m_ok,
        "incomplete replacement destroyed prepared target");
  const auto recovered = Self(target, space, binding);
  Check(recovered.m_x == expected.m_x && recovered.m_z == expected.m_z,
        "recovered actor did not preserve the cutover position");
  const auto stale = Submit(target, space, binding, sequence, '0', 2);
  Check(stale == InputResult::Stale, "recovery reopened an applied sequence");
  auto rollback = target.manageSpace(space, {SpaceAction::Checkpoint, 2});
  checkpoint::SpaceImage resumed;
  Check(rollback.m_ok && resumed.ParseFromString(rollback.m_checkpoint) &&
            resumed.rule_state() == rule_state,
        "replacement lost committed Lua schema state");
  const auto fresh = Submit(target, space, binding, sequence + 1, 'x', 2);
  Check(fresh == InputResult::Applied, "successor rejected new input");
  target.stop();
}

// 两场使用相同实体身份、地图和正 X 输入，以坐标及规则失败后的派发数区分装配。
void CheckBinding(Config config, const char* other_config,
                  const char* other_script) {
  constexpr SpaceId SECOND = 102;
  const auto first = config.m_spaces.at(0);
  const auto spawn = first.m_scene->m_spawns.at(0);
  const auto alternate = LoadRulePackage(other_config, other_script);
  auto second_scene = std::make_shared<MapConfig>(*first.m_scene);
  second_scene->m_ruleConfigFile = other_config;
  second_scene->m_rulesFile = other_script;
  config.m_spaces.push_back({
      .m_id = SECOND,
      .m_shard = first.m_shard,
      .m_scene = second_scene,
  });

  GameWorker worker(config, {}, true);
  auto first_active =
      worker.manageSpace(first.m_id, {SpaceAction::Activate, 1});
  auto second_active = worker.manageSpace(SECOND, {SpaceAction::Activate, 1});
  Check(first_active.m_ok && second_active.m_ok &&
            first_active.m_rulesetId != second_active.m_rulesetId &&
            second_active.m_rulesetId == alternate.m_rulesetId,
        "configured spaces did not start with independent rules");

  auto bad = alternate;
  bad.m_source = "incomplete(";
  auto refused = worker.manageSpace(
      SECOND,
      {.m_action = SpaceAction::ValidateRules, .m_epoch = 1, .m_rules = bad});
  Check(!refused.m_ok && refused.m_rulesetId == second_active.m_rulesetId,
        "invalid candidate changed target rules");
  Id first_seq = 0;
  Id second_seq = 0;
  const auto normal = MoveAndStop(worker, first.m_id, spawn.m_binding,
                                  first_seq, 'x', spawn.m_position);
  Check(normal.m_x > spawn.m_position.m_x && normal.m_z == spawn.m_position.m_z,
        "first Space must preserve X direction");
  const auto rotated = MoveAndStop(worker, SECOND, spawn.m_binding, second_seq,
                                   'x', spawn.m_position);
  Check(rotated.m_x == spawn.m_position.m_x &&
            rotated.m_z >= spawn.m_position.m_z + 2,
        "second Space must use its own rule and two-meter configuration");

  const auto before = worker.snapshot(SECOND).value();
  Send(worker, SECOND, spawn.m_binding, ++second_seq, 'z');
  const Position normal_start{normal.m_x, normal.m_y, normal.m_z};
  const auto continued = MoveAndStop(worker, first.m_id, spawn.m_binding,
                                     first_seq, 'z', normal_start);
  const auto after = worker.snapshot(SECOND).value();
  const auto rejected = Self(worker, SECOND, spawn.m_binding);
  Check(after.m_tick > before.m_tick &&
            after.m_dispatched == before.m_dispatched &&
            rejected.m_x == rotated.m_x && rejected.m_z == rotated.m_z,
        "failed rule in the second Space must discard its staged move");
  Check(continued.m_x == normal.m_x && continued.m_z > normal.m_z,
        "first Space must continue after the other Space aborts its callback");
  Send(worker, SECOND, spawn.m_binding, ++second_seq, '0');
  const auto replacement = LoadRulePackage(first.m_scene->m_ruleConfigFile,
                                           first.m_scene->m_rulesFile);
  auto release =
      worker.manageSpace(SECOND, {.m_action = SpaceAction::SwitchRules,
                                  .m_epoch = 1,
                                  .m_rules = replacement,
                                  .m_decisionSeq = 2});
  Check(release.m_ok && release.m_rulesetId == replacement.m_rulesetId,
        "selected Space did not switch rules");
  auto obsolete =
      worker.manageSpace(SECOND, {.m_action = SpaceAction::SwitchRules,
                                  .m_epoch = 1,
                                  .m_rules = alternate,
                                  .m_decisionSeq = 1});
  Check(!obsolete.m_ok && obsolete.m_decisionSeq == 2,
        "delayed decision replaced a newer release");
  const Position rotated_start{rejected.m_x, rejected.m_y, rejected.m_z};
  const auto moved = MoveAndStop(worker, SECOND, spawn.m_binding, second_seq,
                                 'x', rotated_start);
  Check(moved.m_x > rotated_start.m_x && moved.m_z == rotated_start.m_z,
        "released rules did not change movement");
  CheckHandoff(worker, config, SECOND, first.m_id, spawn.m_binding, second_seq,
               moved, replacement);
  worker.stop();
}

}  // namespace

// 加载实际样例 Worker 配置，在同一分片增加指定的第二套规则与配置。
int main(int argc, char** argv) {
  try {
    if (argc != 4) {
      throw std::invalid_argument(
          "expected Worker config, second config and Lua");
    }
    const auto config = pop::LoadConfig(argv[1], "game_worker");
    CheckBinding(config, argv[2], argv[3]);
    CheckDynamicAdmission(config);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
