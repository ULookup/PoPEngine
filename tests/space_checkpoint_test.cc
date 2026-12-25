// 用显式 Tick 核对冻结后迟到的计算结果，以及未落地检查点的准入保护。
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

#include "engine/core/config.h"
#include "engine/scene/map_simulation.h"
#include "engine/scene/scene_shard.h"
#include "engine/scene/space_management.h"

namespace {
using namespace pop;

// 将未满足的预期报告给 CTest。
void Check(bool matches, const char* reason) {
  if (!matches) {
    throw std::runtime_error(reason);
  }
}

// 向控制通道递交命令，推进一轮后返回管理结果及可能的不可变快照。
SpaceCommandResult Manage(
    SceneShard& scene, SpaceChannel& channel, TimePoint& now,
    SpaceCommand command,
    std::shared_ptr<const checkpoint::SpaceImage>* image = nullptr) {
  auto request = std::make_shared<SpaceManagement>();
  request->m_command = std::move(command);
  auto done = request->m_reply.get_future();
  auto accepted = channel.m_mailbox.post({0, now, request, {}}, now);
  Check(accepted == Admission::Accepted, "management command rejected");
  now += TICK_STEP;
  scene.advance(now);
  Check(done.wait_for(Milliseconds{0}) == std::future_status::ready,
        "control action did not complete at boundary");
  if (image) {
    *image = request->m_image;
  }
  return done.get();
}

// 首轮查询在冻结点以后才返回，重复取到的冻结包必须字节一致。
void FreezeIgnoresLateResult(const Config& config) {
  const auto& placement = config.m_spaces.at(0);
  const auto& spawn = placement.m_scene->m_spawns.at(0);
  TimePoint now{};
  auto vm = CreateLuaVm();
  std::optional<Work> pending;
  SceneShard scene([&](SpaceChannel&, Work work, TimePoint) {
    pending = std::move(work);
    return Admission::Accepted;
  });
  SpaceChannel channel(placement, config.m_budgets);
  scene.addSpace(
      channel, now,
      CreateMapSimulation(vm.get(), placement.m_id, *placement.m_scene), true);
  const auto active = Manage(scene, channel, now, {SpaceAction::Activate, 1});
  Check(active.m_ok && channel.ownerEpoch() == 1, "first placement failed");
  const auto initial = channel.observe(spawn.m_binding, 1);
  Check(initial && initial->m_stateVersion && !initial->m_throughEvent &&
            initial->m_logicalMs == TICK_STEP.count(),
        "首个可见发布缺少权威版本或逻辑时刻");

  ControlInput input{.m_binding = spawn.m_binding,
                     .m_seq = 7,
                     .m_state = {std::byte{'x'}},
                     .m_validUntil = now + Milliseconds{250}};
  const auto queued = channel.m_mailbox.post(
      {spawn.m_binding.m_entity, now, std::move(input), {}}, now);
  Check(queued == Admission::Accepted, "movement rejected");
  now += TICK_STEP;
  scene.advance(now);
  Check(pending.has_value(), "expected movement query in flight");
  const auto moved = channel.observe(spawn.m_binding, 1, MAX_STREAM_ENTITIES);
  const auto source = channel.combatSource(1, spawn.m_binding);
  Check(moved && moved->m_stateVersion == initial->m_stateVersion + 1 &&
            moved->m_logicalMs == 2 * TICK_STEP.count() &&
            source.m_stateVersion == moved->m_stateVersion &&
            source.m_logicalMs == moved->m_logicalMs &&
            !source.m_throughEvent && !moved->m_throughEvent,
        "无战斗的移动步未发布新版本或同一读帧版本不一致");

  std::shared_ptr<const checkpoint::SpaceImage> first;
  const auto frozen =
      Manage(scene, channel, now, {SpaceAction::Freeze, 1}, &first);
  Check(frozen.m_ok && first && first->entities(0).input_seq() == 7 &&
            first->entities(0).x() == spawn.m_position.m_x,
        "freeze lost input watermark or changed outstanding position");
  const auto old_result = Compute(*pending);
  pending.reset();
  const auto returned = channel.m_mailbox.post(
      {spawn.m_binding.m_entity, now, old_result, {}}, now);
  Check(returned == Admission::Accepted, "late result did not reach mailbox");
  std::shared_ptr<const checkpoint::SpaceImage> retry;
  const auto repeated =
      Manage(scene, channel, now, {SpaceAction::Freeze, 1}, &retry);
  Check(
      repeated.m_ok && first->SerializeAsString() == retry->SerializeAsString(),
      "late movement changed the cutover package");
  const auto obsolete = Manage(scene, channel, now, {SpaceAction::Activate, 1});
  Check(!obsolete.m_ok && !channel.routedSnapshot(1),
        "retired epoch reopened the source");
  const auto wrong_epoch =
      Manage(scene, channel, now, {SpaceAction::Resume, 2});
  Check(!wrong_epoch.m_ok && !channel.ownerEpoch(),
        "different epoch resumed a frozen source");

  const auto resumed = Manage(scene, channel, now, {SpaceAction::Resume, 1});
  const auto duplicate = Manage(scene, channel, now, {SpaceAction::Resume, 1});
  Check(resumed.m_ok && duplicate.m_ok && channel.ownerEpoch() == 1,
        "cancelled handoff did not resume the original epoch");
  const auto after_resume = channel.observe(spawn.m_binding, 1);
  Check(after_resume && after_resume->m_stateVersion > moved->m_stateVersion,
        "取消移交后复用了同承载代次内的旧发布版本");
  std::shared_ptr<const checkpoint::SpaceImage> current;
  const auto saved =
      Manage(scene, channel, now, {SpaceAction::Checkpoint, 1}, &current);
  Check(saved.m_ok && current->tick() > first->tick() &&
            current->entities(0).input_seq() == 7 &&
            current->entities(0).x() == spawn.m_position.m_x &&
            !first->entities(0).input().empty() &&
            current->entities(0).input().empty() && !pending.has_value(),
        "resume must retain cutover state and discard the expired control");
}

// 新成员受最近持久 Tick 保护。生成但尚未确认的包不能重新开放准入。
void CheckpointLagBlocksAdmission(const Config& config) {
  TimePoint now{};
  SceneShard scene(
      [](SpaceChannel&, Work, TimePoint) { return Admission::Invalid; });
  SpaceChannel channel({.m_id = 100, .m_shard = 0}, config.m_budgets);
  scene.addSpace(channel, now, {}, true);
  auto active = Manage(scene, channel, now, {SpaceAction::Activate, 1});
  Check(active.m_ok, "empty placement failed");
  for (int i = 0; i < 201; ++i) {
    now += TICK_STEP;
    scene.advance(now);
  }
  auto bind = [&] {
    BindEntity request{{.m_entity = 9, .m_generation = 1, .m_sessionEpoch = 1},
                       {}};
    auto done = request.m_reply.get_future();
    auto queued = channel.m_mailbox.post({9, now, std::move(request), {}}, now);
    Check(queued == Admission::Accepted, "binding not enqueued");
    now += TICK_STEP;
    scene.advance(now);
    Check(done.wait_for(Milliseconds{0}) == std::future_status::ready,
          "binding did not complete");
    return done.get();
  };
  auto saved = Manage(scene, channel, now, {SpaceAction::Checkpoint, 1});
  Check(saved.m_ok, "capture failed");
  const auto before = bind();
  Check(before == RequestStatus::Unavailable,
        "unconfirmed save opened admission");
  const auto confirmed = Manage(scene, channel, now,
                                {.m_action = SpaceAction::ConfirmCheckpoint,
                                 .m_epoch = 1,
                                 .m_checkpointTick = saved.m_tick});
  const auto after = bind();
  Check(confirmed.m_ok && after == RequestStatus::Completed,
        "durably saved boundary did not reopen admission");
}

// 同批重绑、冻结与基线采样共享同一个发布点。回执只能确认活跃场的最终绑定。
void CheckPublishedBinding(const Config& config) {
  const auto& placement = config.m_spaces.at(0);
  auto vm = CreateLuaVm();
  SpaceChannel channel(placement, config.m_budgets);
  SceneShard scene(
      [](SpaceChannel&, Work, TimePoint) { return Admission::Invalid; });
  TimePoint now{};
  scene.addSpace(
      channel, now,
      CreateMapSimulation(vm.get(), placement.m_id, *placement.m_scene), true);
  const auto active = Manage(scene, channel, now, {SpaceAction::Activate, 1});
  Check(active.m_ok, "source did not activate");

  auto queue = [&](EntityBinding binding) {
    BindEntity request{.m_binding = binding, .m_reply = {}, .m_ownerEpoch = 1};
    auto done = request.m_reply.get_future();
    const auto accepted = channel.m_mailbox.post(
        {binding.m_entity, now, std::move(request), {}}, now);
    Check(accepted == Admission::Accepted, "binding not queued");
    return done;
  };
  auto receive = [](std::future<RequestStatus>& done) {
    Check(done.wait_for(Milliseconds{0}) == std::future_status::ready,
          "binding did not complete at the published boundary");
    return done.get();
  };
  auto first = placement.m_scene->m_spawns.at(0).m_binding;
  ++first.m_sessionEpoch;
  auto second = first;
  ++second.m_sessionEpoch;
  auto older = queue(first);
  auto newer = queue(second);
  now += TICK_STEP;
  scene.advance(now);
  const auto old_status = receive(older);
  const auto new_status = receive(newer);
  Check(old_status == RequestStatus::StaleBinding &&
            new_status == RequestStatus::Completed && !channel.observe(first) &&
            channel.observe(second),
        "same-tick replies did not match the published session");

  auto duplicate = queue(second);
  const auto frozen = Manage(scene, channel, now, {SpaceAction::Freeze, 1});
  const auto frozen_status = receive(duplicate);
  Check(frozen.m_ok && frozen_status == RequestStatus::Unavailable &&
            !channel.observe(second),
        "frozen source confirmed a usable binding");
}

}  // namespace

// 装配与 Worker 一致的地图和预算，以显式时序驱动各个发布边界。
int main(int argc, char** argv) {
  try {
    Check(argc == 2, "expected Worker config");
    const auto config = pop::LoadConfig(argv[1], "game_worker");
    FreezeIgnoresLateResult(config);
    CheckpointLagBlocksAdmission(config);
    CheckPublishedBinding(config);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
