// 经真实 Scene 的邮箱、地图模块和提交窗口，按显式 Tick 验收墙体和绕行。
#include <chrono>
#include <cmath>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>

#include "engine/core/config.h"
#include "engine/scene/map_simulation.h"
#include "engine/scene/scene_shard.h"

namespace {
using namespace pop;

// 报告当前场景步骤失败的原因。
void Check(bool ok, const std::string& message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

// 从观察者正式入口读取自身，返回值用于核对本步权威位姿。
VisibleEntity Self(const SpaceChannel& channel, EntityBinding binding) {
  const auto view = channel.observe(binding);
  if (view) {
    for (const auto& entity : view->m_entities) {
      if (entity.m_entity == binding.m_entity) {
        return entity;
      }
    }
  }
  throw std::runtime_error("missing observer's own position");
}

// 让同一实体先撞墙再寻路绕墙，计算与分片提交之间显式控制结果到达顺序。
void CrossMap(const Config& config) {
  const auto& placement = config.m_spaces.at(0);
  const auto& seed = placement.m_scene->m_spawns.at(0);
  auto vm = CreateLuaVm();
  SpaceChannel channel(placement, config.m_budgets);
  SceneShard scene([](SpaceChannel& target, Work work, TimePoint now) {
    const auto source = work.m_key.m_entity;
    return target.m_mailbox.post({source, now, std::move(work), {}}, now);
  });
  auto simulation =
      CreateMapSimulation(vm.get(), placement.m_id, *placement.m_scene);
  TimePoint now{};
  scene.addSpace(channel, now, std::move(simulation));
  Id seq = 0;
  auto control = [&](Bytes state) {
    const ControlInput input{.m_binding = seed.m_binding,
                             .m_seq = ++seq,
                             .m_state = std::move(state),
                             .m_validUntil = now + std::chrono::seconds(2)};
    const auto status =
        channel.m_mailbox.post({seed.m_binding.m_entity, now, input, {}}, now);
    Check(status == Admission::Accepted, "sample input not accepted");
  };
  auto step = [&](bool obsolete = false) {
    now += TICK_STEP;
    scene.advance(now);
    // 回投走正式队列。下一 Tick 的分片提交前，网络读者仍观察原有整步。
    auto batch = channel.m_mailbox.take(Lane::Background, now, now);
    for (auto& item : batch) {
      auto result = Compute(std::get<Work>(item.m_message.m_payload));
      if (obsolete) {
        ++result.m_key.m_resourceVersion;
      }
      const auto status = channel.m_mailbox.post(
          {result.m_key.m_entity, now, std::move(result), {}}, now);
      Check(status == Admission::Accepted, "map result not accepted");
    }
    return Self(channel, seed.m_binding);
  };

  control({std::byte{'x'}});
  auto first = step(true);
  auto discarded = step();
  Check(first.m_x == 2 && discarded.m_x == 2 &&
            channel.snapshot().m_resultCommits == 0,
        "obsolete map result changed the published position");
  auto crossed = step();
  Check(crossed.m_x == 3 && channel.snapshot().m_resultCommits == 1,
        "current map result was not committed");
  for (int i = 0; i < 8; ++i) {
    step();
  }
  auto blocked = Self(channel, seed.m_binding);
  Check(blocked.m_x >= 5 && blocked.m_x <= 6 && blocked.m_z == 6,
        "direct movement crossed the courtyard wall");

  control({std::byte{'n'}, std::byte{12}, std::byte{6}});
  bool detoured = false;
  bool reached = false;
  for (int i = 0; i < 32; ++i) {
    const auto position = step();
    if (position.m_z < 4 || position.m_z > 8) {
      detoured = true;
    }
    if (std::hypot(position.m_x - 12.f, position.m_z - 6.f) < 0.01f) {
      reached = true;
      break;
    }
  }
  Check(detoured && reached,
        "navigation failed to reach the far side of the wall");
  auto binding = seed.m_binding;
  ++binding.m_generation;
  BindEntity request{binding, {}};
  auto done = request.m_reply.get_future();
  const auto admission = channel.m_mailbox.post(
      {binding.m_entity, now, std::move(request), {}}, now);
  Check(admission == Admission::Accepted, "replacement binding not queued");
  scene.advance(now + TICK_STEP);
  Check(done.wait_for(std::chrono::seconds(0)) == std::future_status::ready,
        "replacement binding did not finish at the next Tick");
  Check(done.get() == RequestStatus::Completed &&
            !channel.observe(seed.m_binding),
        "old observer retained access after entity replacement");
  const auto fresh = Self(channel, binding);
  Check(fresh.m_x == 2 && fresh.m_z == 6,
        "new generation inherited old position or in-flight movement");
}

}  // namespace

// 加载与 Worker 入口相同的配置及资源，向 CTest 报告执行结果。
int main(int argc, char** argv) {
  try {
    if (argc != 2) {
      throw std::invalid_argument("expected generated Worker config");
    }
    CrossMap(pop::LoadConfig(argv[1], "game_worker"));
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
