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

}  // namespace

// 读取构建产物作为服务器会使用的资源包，任何异常都转成测试失败。
int main(int argc, char** argv) {
  try {
    if (argc != 3) {
      throw std::invalid_argument("expected config and Lua paths");
    }
    CheckRules(argv[1], argv[2]);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
