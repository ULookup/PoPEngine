// 通过真实 GameWorker 的同一 Scene 分片验证两场独立规则、配置及失败隔离。
#include <chrono>
#include <cstddef>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#include "engine/core/config.h"
#include "engine/scene/map_config.h"
#include "services/game_worker.h"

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
void Send(GameWorker& worker, SpaceId space, EntityBinding binding, Id seq,
          char action) {
  auto reply = std::make_shared<std::promise<InputResult>>();
  auto done = reply->get_future();
  ControlInput input{
      .m_binding = binding,
      .m_seq = seq,
      .m_state = {static_cast<std::byte>(action)},
      .m_validUntil = Clock::now() + 1s,
  };
  const auto status = worker.postInput(
      space, std::move(input), {},
      [reply](InputResult result, Tick) { reply->set_value(result); });
  Check(status == Admission::Accepted, "input not admitted");
  Check(done.wait_for(2s) == std::future_status::ready, "input timed out");
  Check(done.get() == InputResult::Applied, "input did not reach Scene");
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

// 两场使用相同实体身份、地图和正 X 输入，以坐标及规则失败后的派发数区分装配。
void CheckBinding(Config config, const char* other_config,
                  const char* other_script) {
  constexpr SpaceId SECOND = 102;
  const auto first = config.m_spaces.at(0);
  const auto spawn = first.m_scene->m_spawns.at(0);
  auto alternate = std::make_shared<MapConfig>(*first.m_scene);
  alternate->m_ruleConfigFile = other_config;
  alternate->m_rulesFile = other_script;
  config.m_spaces.push_back({
      .m_id = SECOND,
      .m_shard = first.m_shard,
      .m_scene = alternate,
  });

  GameWorker worker(config);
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
    CheckBinding(pop::LoadConfig(argv[1], "game_worker"), argv[2], argv[3]);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
