// 在一台真实分片 VM 上装配两套规则，验证调用隔离、事务回滚与配额后的恢复。
#include "engine/script/space_rules.h"

#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

#include "engine/script/lua_vm.h"

namespace {

// 报告具体未满足的规则行为，避免发布构建关闭 assert 后漏报。
void Check(bool matches, std::string_view scenario) {
  if (!matches) {
    throw std::runtime_error(std::string(scenario));
  }
}

// 在一个共享 VM 上验证独立包绑定，并显式安排脚本失败与恢复的 Tick。
void CheckRules(const char* config_path, const char* script_path) {
  auto vm = pop::CreateLuaVm();
  auto package = pop::LoadRulePackage(config_path, script_path);
  pop::SpaceRules first(vm.get(), 101, package);

  package.m_rulesetId = 2;
  package.m_configId = 3;
  package.m_resourceId = 4;
  package.m_stepMeters = 2;
  package.m_source = R"(
    local ctx = ...
    if _ENV or ctx.space_id ~= '102' or ctx.entity_id ~= '18446744073709551615'
       or ctx.entity_generation ~= '1' or ctx.session_epoch ~= '3'
       or ctx.ruleset_id ~= '2' or ctx.config_id ~= '3'
       or ctx.resource_id ~= '4' then ctx.abort() end
    _ENV = ctx
    ctx.set_state(ctx.state + 2)
    if ctx.tick == 3 then ctx.move(100, 0)
    else ctx.move(ctx.input_x * ctx.step_meters, 0) end
    if ctx.tick == 2 then ctx.abort() end
    if ctx.tick == 4 then while true do end end
    if ctx.tick == 5 then
      local data = 'abcdef'
      for i = 1, 32 do data = data .. data end
    end
  )";
  pop::SpaceRules second(vm.get(), 102, package);
  const pop::EntityBinding entity{
      .m_entity = std::numeric_limits<pop::Id>::max(),
      .m_generation = 1,
      .m_sessionEpoch = 3,
  };

  auto diagonal = first.move(entity, 1, 1, 1);
  Check(diagonal &&
            std::abs(std::hypot(diagonal->m_x, diagonal->m_z) - 1) < 1e-12,
        "sample config must bound diagonal movement to one meter");
  auto different = second.move(entity, 1, 1, 0);
  Check(different && different->m_x == 2 && first.state() == 1 &&
            second.state() == 2,
        "Space 102 must use its own rule, configuration and state");

  for (pop::Tick tick = 2; tick <= 5; ++tick) {
    auto aborted = second.move(entity, tick, 1, 0);
    Check(!aborted && second.state() == 2,
          "rule failure leaked state or movement at tick " +
              std::to_string(tick));
  }
  auto still_live = first.move(entity, 6, -1, 0);
  Check(still_live && still_live->m_x == -1 && first.state() == 2,
        "other Space must advance after failed calls on the shared VM");
  auto resumed = second.move(entity, 6, -1, 0);
  Check(resumed && resumed->m_x == -2 && second.state() == 4,
        "failed Space must recover from its last committed state");
}

// 同一规则包既能请求地图导航，也能暂存战斗成本和效果直到分片受理动作。
void CheckCombat(const char* config_path, const char* script_path) {
  const auto package = pop::LoadRulePackage(config_path, script_path);
  auto vm = pop::CreateLuaVm();
  pop::SpaceRules rules(vm.get(), 101, package);
  const pop::EntityBinding entity{
      .m_entity = 501, .m_generation = 1, .m_sessionEpoch = 1};

  const auto navigation = rules.move(entity, 1, 0, -1);
  Check(navigation && navigation->m_destination &&
            navigation->m_destination->m_x == 10 &&
            navigation->m_destination->m_z == 5,
        "script did not request the configured navigation destination");

  const auto failed = rules.cast(entity, 2, 6, 100, 100);
  Check(!failed && rules.state() == 0,
        "aborted cast published a cost, effect, or staged state");
  const auto staged = rules.cast(entity, 3, 3, 100, 100);
  Check(staged && staged->m_cost == 3 && staged->m_healthDelta == -12 &&
            staged->m_nextState == 1 && rules.state() == 0,
        "cast changed authoritative state before Scene accepted it");

  rules.restoreState(staged->m_nextState);
  const auto next = rules.cast(entity, 4, 3, 100, 97);
  Check(next && next->m_nextState == 2 && rules.state() == 1,
        "next action did not use the most recently accepted script state");
}

// 给宿主注入可计数的遮挡查询和一次工作量超限的轨迹查询。
struct LimitedGeometry final : pop::RuleCombatView {
  mutable unsigned m_wallCalls = 0;  // 已越过 Lua/C++ 边界的遮挡查询次数。

  // 返回确定的空路径，便于识别调用次数上限。
  pop::RuleSweep wall(pop::Position, pop::Position) const override {
    ++m_wallCalls;
    return {true, std::nullopt};
  }

  // 模拟空间候选检查超出本次查询的预算。
  pop::RuleSweep sweep(pop::Position, pop::Position, float) const override {
    return {};
  }
};

// 几何预算耗尽时，Lua 已暂存的生命、成本和状态应随本次调用全部丢弃。
void CheckQueryBudget(const char* config_path, const char* script_path) {
  auto package = pop::LoadRulePackage(config_path, script_path);
  package.m_source = R"(
    local ctx = ...
    ctx.effect(4, -10, 0, 0)
    ctx.set_state(1)
    if ctx.tick == 1 then
      for i = 1, 5 do ctx.wall(0, 0, 0, 1, 0, 1) end
    else
      ctx.sweep(0, 0, 0, 1, 0, 1, 0.1)
    end
  )";
  auto vm = pop::CreateLuaVm();
  pop::SpaceRules rules(vm.get(), 101, package);
  const pop::EntityBinding entity{501, 1, 1};
  LimitedGeometry geometry;
  const auto too_many = rules.cast(entity, 1, 9, 100, 100, &geometry);
  Check(!too_many && geometry.m_wallCalls == 4 && rules.state() == 0,
        "script query count did not bound work and roll back effects");
  const auto incomplete = rules.cast(entity, 2, 9, 100, 100, &geometry);
  Check(!incomplete && rules.state() == 0,
        "incomplete geometry was mistaken for an unobstructed sweep");
}

}  // namespace

// 读取构建产物作为服务器会使用的资源包，任何异常都转成测试失败。
int main(int argc, char** argv) {
  try {
    if (argc != 5) {
      throw std::invalid_argument("expected movement and combat rule pairs");
    }
    CheckRules(argv[1], argv[2]);
    CheckCombat(argv[3], argv[4]);
    CheckQueryBudget(argv[3], argv[4]);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
