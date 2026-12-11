// 在所属 Scene 线程的 Lua VM 中编译并执行按场隔离的规则。
// 每次调用以栈上事务收集脚本状态和命令，Scene 单独确认离散动作的受理。

#include "engine/script/space_rules.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <limits>
#include <lua.hpp>
#include <stdexcept>
#include <string>

#include "rule_config.pb.h"

namespace pop {
namespace {

// 本地样例规则只需要少量文本，先限制读取量再交给 Lua 和 Protobuf。
constexpr std::size_t MAX_SCRIPT_BYTES = 64 * 1024;
// 限制含游戏动作表的配置制品大小，启动验证后只保留不可变查询参数。
constexpr std::size_t MAX_CONFIG_BYTES = 64 * 1024;
// 每次执行限制累计增长字节。单次释放不能让忙循环反复申请无限预算。
constexpr std::size_t CALL_ALLOCATION_BYTES = 256 * 1024;
// 编译只在安装时执行，分配预算容纳源文本和字节码。
constexpr std::size_t LOAD_ALLOCATION_BYTES = 2 * 1024 * 1024;
// 本阶段一次受控回调的 Lua 虚拟机指令上限。
constexpr int MAX_INSTRUCTIONS = 20000;
// 每次动作回调可发起的地图遮挡与轨迹查询总数，具体候选另由 Scene 限额。
constexpr unsigned MAX_COMBAT_QUERIES = 4;

// 读取固定上限以内的本地制品；大文件在分配其内容前被拒绝。
std::string ReadResource(const std::filesystem::path& path, std::size_t limit) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  const auto length = input.tellg();
  if (length <= 0 || length > static_cast<std::streamoff>(limit)) {
    throw std::runtime_error("invalid rule resource: " + path.string());
  }
  input.seekg(0);
  std::string bytes(static_cast<std::size_t>(length), '\0');
  if (!input.read(bytes.data(), length)) {
    throw std::runtime_error("cannot read rule resource: " + path.string());
  }
  return bytes;
}

// 查询参数必须适合地图使用的浮点米制单位。
bool NonnegativeMeters(float meters) {
  return std::isfinite(meters) && meters >= 0;
}

// 将资源中显式声明的查询类型映射到 Scene 可执行的查询。
RuleQuery QueryType(rules::ActionQuery type) {
  switch (type) {
    case rules::SELF:
      return RuleQuery::Self;
    case rules::INSTANT:
      return RuleQuery::Instant;
    case rules::AREA:
      return RuleQuery::Area;
    case rules::PROJECTILE:
      return RuleQuery::Projectile;
    default:
      throw std::invalid_argument("unknown action query type");
  }
}

// 检查内存装配和文件装配共用的配置边界。仅含移动配置时没有战斗初值。
void ValidatePackage(const RulePackage& package) {
  if (!package.m_rulesetId || !package.m_configId || !package.m_resourceId ||
      !std::isfinite(package.m_stepMeters) || package.m_stepMeters <= 0 ||
      package.m_stepMeters > std::numeric_limits<float>::max() ||
      package.m_source.empty() || package.m_source.size() > MAX_SCRIPT_BYTES) {
    throw std::invalid_argument("invalid movement rule package");
  }
  const auto& combat = package.m_combat;
  if (combat.m_health == 0 && package.m_actions.empty() &&
      combat.m_resource == 0 && combat.m_bodyRadiusMeters == 0 &&
      !combat.m_blocking) {
    return;
  }
  if (combat.m_health <= 0 || combat.m_resource < 0 ||
      !std::isfinite(combat.m_bodyRadiusMeters) ||
      combat.m_bodyRadiusMeters <= 0) {
    throw std::invalid_argument("invalid combat defaults");
  }
  for (const auto& rule : package.m_actions) {
    if (!rule.m_actionId || !NonnegativeMeters(rule.m_rangeMeters) ||
        !NonnegativeMeters(rule.m_radiusMeters) ||
        !NonnegativeMeters(rule.m_projectileStepMeters)) {
      throw std::invalid_argument("invalid action query parameters");
    }
    switch (rule.m_query) {
      case RuleQuery::Self:
        break;
      case RuleQuery::Instant:
        if (rule.m_rangeMeters <= 0) {
          throw std::invalid_argument("instant action requires range");
        }
        break;
      case RuleQuery::Area:
        if (rule.m_radiusMeters <= 0) {
          throw std::invalid_argument("area action requires radius");
        }
        break;
      case RuleQuery::Projectile:
        if (rule.m_rangeMeters <= 0 || rule.m_projectileStepMeters <= 0) {
          throw std::invalid_argument("projectile requires range and step");
        }
        break;
      default:
        throw std::invalid_argument("unsupported action query type");
    }
  }
}

// 让配置文件和内存装配接受任意声明顺序，以同一份有界数组支持二分查找。
void SortActions(std::vector<ActionRule>& actions) {
  std::ranges::sort(actions, {}, &ActionRule::m_actionId);
  if (std::ranges::adjacent_find(actions, {}, &ActionRule::m_actionId) !=
      actions.end()) {
    throw std::invalid_argument("duplicate action id in rule package");
  }
}

// 在 Lua 的保护调用期间临时代理原分配器，退出时恢复同 VM 原有设置。
struct AllocationBudget {
  lua_Alloc m_allocate;     // 分片创建 VM 时安装的分配器。
  void* m_context;          // 原分配器私有上下文。
  std::size_t m_remaining;  // 本次保护调用尚可增长的字节数。
};

// 只对分配成功的增量计费；Lua 在 ptr 为空时用旧大小表示对象类型。
void* Allocate(void* data, void* ptr, std::size_t old_size,
               std::size_t new_size) {
  auto& budget = *static_cast<AllocationBudget*>(data);
  if (!ptr) {
    old_size = 0;
  }
  const std::size_t growth = new_size > old_size ? new_size - old_size : 0;
  if (growth > budget.m_remaining) {
    return nullptr;
  }
  void* result = budget.m_allocate(budget.m_context, ptr, old_size, new_size);
  if (result) {
    budget.m_remaining -= growth;
  }
  return result;
}

// 规则脚本没有安装调试库和捕获异常接口，超额后直接退出保护调用。
void StopAtLimit(lua_State* vm, lua_Debug*) {
  luaL_error(vm, "space rule instruction budget exhausted");
}

// 统一将 Lua 的错误（包括内存不足）限制在一层 pcall 内，恢复分片的钩子和栈。
// entry 接收 data 指针且不返回 Lua 值。编译失败时可将原因返回给启动方。
bool RunProtected(lua_State* vm, lua_CFunction entry, void* data,
                  std::size_t byte_limit, std::string* failure = nullptr) {
  AllocationBudget budget{};
  budget.m_allocate = lua_getallocf(vm, &budget.m_context);
  budget.m_remaining = byte_limit;
  const auto old_hook = lua_gethook(vm);
  const int old_mask = lua_gethookmask(vm);
  const int old_count = lua_gethookcount(vm);
  const int top = lua_gettop(vm);

  lua_pushcfunction(vm, entry);
  lua_pushlightuserdata(vm, data);
  lua_setallocf(vm, Allocate, &budget);
  lua_sethook(vm, StopAtLimit, LUA_MASKCOUNT, MAX_INSTRUCTIONS);
  const int status = lua_pcall(vm, 1, 0, 0);
  lua_sethook(vm, old_hook, old_mask, old_count);
  lua_setallocf(vm, budget.m_allocate, budget.m_context);

  if (status != LUA_OK && failure) {
    const char* message = lua_tostring(vm, -1);
    *failure = message ? message : "rule load failed";
  }
  lua_settop(vm, top);
  return status == LUA_OK;
}

// 在保护区域内编译一份 Space 的脚本，并保存 VM 注册表引用。
struct ChunkLoad {
  const std::string& m_source;  // 调用方保持文本直到编译结束。
  int m_reference = LUA_NOREF;  // 保护调用成功后由 SpaceRules 接管。
};

// 清除文本主函数的环境上值，切断脚本临时表到上一次调用上下文的引用。
void ClearEnvironment(lua_State* vm) {
  lua_pushnil(vm);
  if (!lua_setupvalue(vm, -2, 1)) {
    lua_pop(vm, 1);
  }
}

// 将脚本视作每次重新进入的主函数，其唯一外部上值 _ENV 初始为空。
int Compile(lua_State* vm) {
  auto& load = *static_cast<ChunkLoad*>(lua_touserdata(vm, 1));
  if (luaL_loadbufferx(vm, load.m_source.data(), load.m_source.size(),
                       "space_rule", "t") != LUA_OK) {
    return lua_error(vm);
  }
  ClearEnvironment(vm);
  load.m_reference = luaL_ref(vm, LUA_REGISTRYINDEX);
  return 0;
}

// 一个实体规则调用的只读输入和暂存输出；Lua 栈上借用的指针只在 pcall 内有效。
struct Invocation {
  int m_reference;           // 当前 Space 的已编译闭包。
  SpaceId m_space;           // 调用所属 Space。
  Id m_ruleset;              // 规则版本。
  Id m_config;               // 配置版本。
  Id m_resource;             // 地图版本。
  EntityBinding m_entity;    // 能接收位移的唯一实体与会话代次。
  Tick m_tick;               // 权威分片的当前步号。
  double m_stepMeters;       // 本次固定的最大位移，单位米。
  double m_inputX;           // X 轴输入分量，范围 [-1, 1]。
  double m_inputZ;           // Z 轴输入分量，范围 [-1, 1]。
  std::int64_t m_state;      // 进入时复制的脚本状态，可在本次调用中替换。
  RuleMove m_move{};         // 留待 C++ 校验的位移命令。
  bool m_hasMove = false;    // 同次移动回调最多接受一个位移或导航目标。
  Id m_actionId = 0;         // 离散动作号，0 对应连续移动调用。
  int m_health = 0;          // 受理时施法者的权威生命值。
  int m_resourceValue = 0;   // 受理时施法者的可用临时资源。
  RuleCast m_cast{};         // 暂存整组成本与效果，外层确认前无副作用。
  bool m_hasEffect = false;  // 每个动作恰有一组经检查的效果。
  const RuleCombatView* m_view = nullptr;  // 仅在本次战斗回调内有效。
  unsigned m_queries = 0;                  // 本次已经向 Scene 发起的几何查询数。
};

// 暂存一次位移，不在 Lua 栈内直接触碰实体权威状态。
int StageMove(lua_State* vm) {
  auto& call =
      *static_cast<Invocation*>(lua_touserdata(vm, lua_upvalueindex(1)));
  if (call.m_hasMove || lua_gettop(vm) != 2 || lua_type(vm, 1) != LUA_TNUMBER ||
      lua_type(vm, 2) != LUA_TNUMBER) {
    return luaL_error(vm, "invalid movement command");
  }
  call.m_move = {lua_tonumber(vm, 1), lua_tonumber(vm, 2)};
  call.m_hasMove = true;
  return 0;
}

// 暂存导航终点。地图边界、可达性和单步位移由 Scene 再校验。
int StageNavigation(lua_State* vm) {
  auto& call =
      *static_cast<Invocation*>(lua_touserdata(vm, lua_upvalueindex(1)));
  if (call.m_hasMove || lua_gettop(vm) != 2 || lua_type(vm, 1) != LUA_TNUMBER ||
      lua_type(vm, 2) != LUA_TNUMBER) {
    return luaL_error(vm, "invalid navigation command");
  }
  const auto x = lua_tonumber(vm, 1);
  const auto z = lua_tonumber(vm, 2);
  if (!std::isfinite(x) || !std::isfinite(z) ||
      std::abs(x) > std::numeric_limits<float>::max() ||
      std::abs(z) > std::numeric_limits<float>::max()) {
    return luaL_error(vm, "invalid navigation target");
  }
  call.m_move.m_destination = RuleDestination{x, z};
  call.m_hasMove = true;
  return 0;
}

// 暂存该动作的一组效果；参数校验失败会丢弃此前暂存的脚本状态。
int StageEffect(lua_State* vm) {
  auto& call =
      *static_cast<Invocation*>(lua_touserdata(vm, lua_upvalueindex(1)));
  if (call.m_hasEffect || lua_gettop(vm) != 4 || !lua_isinteger(vm, 1) ||
      !lua_isinteger(vm, 2) || lua_type(vm, 3) != LUA_TNUMBER ||
      !lua_isinteger(vm, 4)) {
    return luaL_error(vm, "invalid action effect");
  }
  const auto cost = lua_tointeger(vm, 1);
  const auto health_delta = lua_tointeger(vm, 2);
  const auto knockback = lua_tonumber(vm, 3);
  const auto dodge_ticks = lua_tointeger(vm, 4);
  if (cost < 0 || cost > std::numeric_limits<int>::max() ||
      health_delta < std::numeric_limits<int>::min() ||
      health_delta > std::numeric_limits<int>::max() ||
      !std::isfinite(knockback) || knockback < 0 ||
      knockback > std::numeric_limits<float>::max() || dodge_ticks < 0) {
    return luaL_error(vm, "action effect outside host range");
  }
  call.m_cast.m_cost = static_cast<int>(cost);
  call.m_cast.m_healthDelta = static_cast<int>(health_delta);
  call.m_cast.m_knockbackMeters = static_cast<float>(knockback);
  call.m_cast.m_dodgeTicks = static_cast<Tick>(dodge_ticks);
  call.m_hasEffect = true;
  return 0;
}

// 读取规则上下文传出的无损十进制身份，拒绝浮点近似值。
Id ReadIdentity(lua_State* vm, int index) {
  if (lua_type(vm, index) != LUA_TSTRING)
    luaL_argerror(vm, index, "expected decimal identity string");
  size_t length = 0;
  const char* value = lua_tolstring(vm, index, &length);
  Id id = 0;
  const auto parsed = std::from_chars(value, value + length, id);
  if (parsed.ec != std::errc{} || parsed.ptr != value + length)
    luaL_argerror(vm, index, "invalid decimal identity");
  return id;
}

// 为本次动作选一个已入场角色。实体失效或为 NPC 时返回 false，规则可另选。
int StageRecipient(lua_State* vm) {
  auto& call =
      *static_cast<Invocation*>(lua_touserdata(vm, lua_upvalueindex(1)));
  if (lua_gettop(vm) != 2 || call.m_cast.m_recipient)
    return luaL_error(vm, "invalid reward recipient selection");
  const auto entity = ReadIdentity(vm, 1);
  const auto generation = ReadIdentity(vm, 2);
  if (call.m_view)
    call.m_cast.m_recipient = call.m_view->character(entity, generation);
  lua_pushboolean(vm, call.m_cast.m_recipient != 0);
  return 1;
}

// 替换当前事务内的整型脚本状态。
int StageState(lua_State* vm) {
  auto& call =
      *static_cast<Invocation*>(lua_touserdata(vm, lua_upvalueindex(1)));
  if (lua_gettop(vm) != 1 || !lua_isinteger(vm, 1)) {
    return luaL_error(vm, "invalid rule state");
  }
  call.m_state = lua_tointeger(vm, 1);
  return 0;
}

// 显式终止样例脚本的当前调用，宿主丢弃所有暂存值。
int Abort(lua_State* vm) { return luaL_error(vm, "space rule aborted"); }

// 将完整无符号标识按十进制文本交给 Lua，保留最高位，避免浮点精度损失。
void SetId(lua_State* vm, const char* field, Id id) {
  char digits[std::numeric_limits<Id>::digits10 + 1];
  const auto result = std::to_chars(digits, digits + sizeof(digits), id);
  lua_pushlstring(vm, digits, static_cast<std::size_t>(result.ptr - digits));
  lua_setfield(vm, -2, field);
}

// 将阶段坐标复制给脚本。即使更改 Lua 表中的数字，也只会改到这份副本。
void SetPosition(lua_State* vm, const char* field, Position position) {
  lua_createtable(vm, 0, 3);
  lua_pushnumber(vm, position.m_x);
  lua_setfield(vm, -2, "x");
  lua_pushnumber(vm, position.m_y);
  lua_setfield(vm, -2, "y");
  lua_pushnumber(vm, position.m_z);
  lua_setfield(vm, -2, "z");
  lua_setfield(vm, -2, field);
}

// 读取能安全传给地图模块的有限浮点数。错误由外层 Lua 保护调用处理。
float GeometryNumber(lua_State* vm, int index) {
  const double value = lua_tonumber(vm, index);
  if (lua_type(vm, index) != LUA_TNUMBER || !std::isfinite(value) ||
      std::abs(value) > std::numeric_limits<float>::max()) {
    luaL_argerror(vm, index, "invalid map coordinate or radius");
  }
  return static_cast<float>(value);
}

// 读取受控几何调用参数。候选检查不完整时中止回调，防止把繁忙解释为未命中。
int QueryContact(lua_State* vm, bool include_actors) {
  auto& call =
      *static_cast<Invocation*>(lua_touserdata(vm, lua_upvalueindex(1)));
  if (!call.m_view || call.m_queries >= MAX_COMBAT_QUERIES ||
      lua_gettop(vm) != (include_actors ? 7 : 6)) {
    return luaL_error(vm, "invalid or exhausted combat query");
  }
  const Position from{GeometryNumber(vm, 1), GeometryNumber(vm, 2),
                      GeometryNumber(vm, 3)};
  const Position to{GeometryNumber(vm, 4), GeometryNumber(vm, 5),
                    GeometryNumber(vm, 6)};
  const float radius = include_actors ? GeometryNumber(vm, 7) : 0;
  if (radius < 0) return luaL_error(vm, "negative sweep radius");

  ++call.m_queries;
  RuleSweep result;
  try {
    result = include_actors ? call.m_view->sweep(from, to, radius)
                            : call.m_view->wall(from, to);
  } catch (const std::exception&) {
    // C++ 几何错误先退出异常上下文，再让 Lua 回滚暂存命令。
    result.m_complete = false;
  }
  if (!result.m_complete) return luaL_error(vm, "incomplete combat query");
  if (!result.m_hit) {
    lua_pushnil(vm);
    return 1;
  }
  lua_createtable(vm, 0, 3);
  const auto& hit = *result.m_hit;
  lua_pushnumber(vm, hit.m_fraction);
  lua_setfield(vm, -2, "fraction");
  SetId(vm, "entity_id", hit.m_entity);
  SetId(vm, "generation", hit.m_generation);
  return 1;
}

// 查询本次施法者所在线段上的地图遮挡。
int QueryWall(lua_State* vm) { return QueryContact(vm, false); }

// 查询线段扫过的地图与运动实体首次接触。
int QuerySweep(lua_State* vm) { return QueryContact(vm, true); }

// 向本次实体调用安装借用栈上事务的受控命令。
void SetCommand(lua_State* vm, const char* name, lua_CFunction command) {
  lua_pushvalue(vm, 1);
  lua_pushcclosure(vm, command, 1);
  lua_setfield(vm, -2, name);
}

// 将输入、固定版本和对应阶段允许使用的命令交给 Lua。
int Invoke(lua_State* vm) {
  auto& call = *static_cast<Invocation*>(lua_touserdata(vm, 1));
  lua_rawgeti(vm, LUA_REGISTRYINDEX, call.m_reference);
  lua_createtable(vm, 0, 15);
  SetId(vm, "space_id", call.m_space);
  SetId(vm, "entity_id", call.m_entity.m_entity);
  SetId(vm, "entity_generation", call.m_entity.m_generation);
  SetId(vm, "session_epoch", call.m_entity.m_sessionEpoch);
  SetId(vm, "ruleset_id", call.m_ruleset);
  SetId(vm, "config_id", call.m_config);
  SetId(vm, "resource_id", call.m_resource);
  lua_pushinteger(vm, static_cast<lua_Integer>(call.m_tick));
  lua_setfield(vm, -2, "tick");
  if (call.m_actionId) {
    lua_pushliteral(vm, "cast");
    lua_setfield(vm, -2, "mode");
    SetId(vm, "action_id", call.m_actionId);
    lua_pushinteger(vm, call.m_health);
    lua_setfield(vm, -2, "health");
    lua_pushinteger(vm, call.m_resourceValue);
    lua_setfield(vm, -2, "resource");
    if (call.m_view) {
      const auto& view = *call.m_view;
      SetPosition(vm, "source", view.m_source);
      SetId(vm, "target_id", view.m_target);
      SetId(vm, "target_generation", view.m_targetGeneration);
      if (view.m_targetPosition)
        SetPosition(vm, "target", *view.m_targetPosition);
      lua_pushnumber(vm, view.m_aimX);
      lua_setfield(vm, -2, "aim_x");
      lua_pushnumber(vm, view.m_aimZ);
      lua_setfield(vm, -2, "aim_z");
      SetCommand(vm, "wall", QueryWall);
      SetCommand(vm, "sweep", QuerySweep);
    }
    SetCommand(vm, "effect", StageEffect);
    SetCommand(vm, "reward_to", StageRecipient);
  } else {
    lua_pushliteral(vm, "move");
    lua_setfield(vm, -2, "mode");
    lua_pushnumber(vm, call.m_inputX);
    lua_setfield(vm, -2, "input_x");
    lua_pushnumber(vm, call.m_inputZ);
    lua_setfield(vm, -2, "input_z");
    lua_pushnumber(vm, call.m_stepMeters);
    lua_setfield(vm, -2, "step_meters");
    SetCommand(vm, "move", StageMove);
    SetCommand(vm, "navigate", StageNavigation);
  }
  lua_pushinteger(vm, call.m_state);
  lua_setfield(vm, -2, "state");
  SetCommand(vm, "set_state", StageState);
  lua_pushcfunction(vm, Abort);
  lua_setfield(vm, -2, "abort");
  lua_call(vm, 1, 0);
  return 0;
}

// 所有回调共享同样的指令与内存预算，返回前切断 Lua 对栈上事务的引用。
bool RunInvocation(lua_State* vm, Invocation& call) {
  const bool success = RunProtected(vm, Invoke, &call, CALL_ALLOCATION_BYTES);
  lua_rawgeti(vm, LUA_REGISTRYINDEX, call.m_reference);
  ClearEnvironment(vm);
  lua_pop(vm, 1);
  return success;
}

}  // namespace

RulePackage LoadRulePackage(const std::filesystem::path& config_path,
                            const std::filesystem::path& script_path) {
  const auto bytes = ReadResource(config_path, MAX_CONFIG_BYTES);
  rules::MovementConfig config;
  if (!config.ParseFromString(bytes)) {
    throw std::invalid_argument("invalid MovementConfig: " +
                                config_path.string());
  }
  RulePackage package{.m_rulesetId = config.ruleset_id(),
                      .m_configId = config.config_id(),
                      .m_resourceId = config.resource_id(),
                      .m_stepMeters = config.step_meters(),
                      .m_source = ReadResource(script_path, MAX_SCRIPT_BYTES)};
  if (config.has_combat()) {
    const auto& combat = config.combat();
    if (combat.health() <= 0) {
      throw std::invalid_argument("combat package requires positive health");
    }
    package.m_combat = {.m_health = combat.health(),
                        .m_resource = combat.resource(),
                        .m_bodyRadiusMeters = combat.body_radius_meters(),
                        .m_blocking = combat.blocking(),
                        .m_transferHealth = combat.transfer_health(),
                        .m_transferResource = combat.transfer_resource(),
                        .m_transferCooldowns = combat.transfer_cooldowns(),
                        .m_transferDodge = combat.transfer_dodge()};
    package.m_actions.reserve(combat.actions_size());
    for (const auto& action : combat.actions()) {
      package.m_actions.push_back(
          {.m_actionId = action.action_id(),
           .m_priority = action.priority(),
           .m_query = QueryType(action.query()),
           .m_delayTicks = action.delay_ticks(),
           .m_rangeMeters = action.range_meters(),
           .m_radiusMeters = action.radius_meters(),
           .m_projectileStepMeters = action.projectile_step_meters(),
           .m_cooldownTicks = action.cooldown_ticks()});
    }
  }
  ValidatePackage(package);
  SortActions(package.m_actions);
  return package;
}

SpaceRules::SpaceRules(lua_State* vm, SpaceId space_id,
                       const RulePackage& package)
    : m_vm(vm),
      m_spaceId(space_id),
      m_rulesetId(package.m_rulesetId),
      m_configId(package.m_configId),
      m_resourceId(package.m_resourceId),
      m_stepMeters(package.m_stepMeters),
      m_chunkRef(LUA_NOREF),
      m_combat(package.m_combat),
      m_actions(package.m_actions) {
  ValidatePackage(package);
  SortActions(m_actions);
  if (!vm || !space_id) {
    throw std::invalid_argument("invalid Lua space binding");
  }
  ChunkLoad load{package.m_source};
  std::string failure;
  if (!RunProtected(vm, Compile, &load, LOAD_ALLOCATION_BYTES, &failure)) {
    throw std::invalid_argument("cannot compile space rule: " + failure);
  }
  m_chunkRef = load.m_reference;
}

SpaceRules::~SpaceRules() { luaL_unref(m_vm, LUA_REGISTRYINDEX, m_chunkRef); }

std::optional<RuleMove> SpaceRules::move(EntityBinding binding, Tick tick,
                                         double input_x, double input_z) {
  if (!binding.valid() || tick > std::numeric_limits<lua_Integer>::max() ||
      !std::isfinite(input_x) || std::abs(input_x) > 1 ||
      !std::isfinite(input_z) || std::abs(input_z) > 1) {
    return std::nullopt;
  }
  Invocation call{.m_reference = m_chunkRef,
                  .m_space = m_spaceId,
                  .m_ruleset = m_rulesetId,
                  .m_config = m_configId,
                  .m_resource = m_resourceId,
                  .m_entity = binding,
                  .m_tick = tick,
                  .m_stepMeters = m_stepMeters,
                  .m_inputX = input_x,
                  .m_inputZ = input_z,
                  .m_state = m_state};
  if (!RunInvocation(m_vm, call)) {
    return std::nullopt;
  }

  // 归一化和 hypot 的舍入可能使合法对角移动大一个 ULP。
  const double distance = std::hypot(call.m_move.m_x, call.m_move.m_z);
  if (!std::isfinite(distance) ||
      (distance > m_stepMeters &&
       std::nextafter(distance, 0.0) > m_stepMeters)) {
    return std::nullopt;
  }
  m_state = call.m_state;
  return call.m_move;
}

const ActionRule* SpaceRules::action(Id action_id) const {
  const auto it = std::ranges::lower_bound(m_actions, action_id, {},
                                           &ActionRule::m_actionId);
  return it != m_actions.end() && it->m_actionId == action_id ? &*it : nullptr;
}

std::optional<RuleCast> SpaceRules::cast(EntityBinding binding, Tick tick,
                                         Id action_id, int health, int resource,
                                         const RuleCombatView* view) {
  if (!binding.valid() || tick > std::numeric_limits<lua_Integer>::max() ||
      !action(action_id) || health < 0 || resource < 0) {
    return std::nullopt;
  }
  Invocation call{.m_reference = m_chunkRef,
                  .m_space = m_spaceId,
                  .m_ruleset = m_rulesetId,
                  .m_config = m_configId,
                  .m_resource = m_resourceId,
                  .m_entity = binding,
                  .m_tick = tick,
                  .m_stepMeters = m_stepMeters,
                  .m_inputX = 0,
                  .m_inputZ = 0,
                  .m_state = m_state,
                  .m_actionId = action_id,
                  .m_health = health,
                  .m_resourceValue = resource,
                  .m_view = view};
  if (!RunInvocation(m_vm, call) || !call.m_hasEffect) {
    return std::nullopt;
  }
  call.m_cast.m_nextState = call.m_state;
  return call.m_cast;
}

}  // namespace pop
