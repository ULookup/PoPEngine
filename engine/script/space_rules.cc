// 在所属 Scene 线程的 Lua VM 中编译并执行按场隔离的规则。
// 回调中的脚本状态与位移先写入栈上暂存区，校验完成后再一起交给模拟逻辑。

#include "engine/script/space_rules.h"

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
// 样例 Protobuf 配置仅包含三个版本号和一个以米计的步长。
constexpr std::size_t MAX_CONFIG_BYTES = 4 * 1024;
// 每次执行限制累计增长字节。单次释放不能让忙循环反复申请无限预算。
constexpr std::size_t CALL_ALLOCATION_BYTES = 256 * 1024;
// 编译只在安装时执行，分配预算容纳源文本和字节码。
constexpr std::size_t LOAD_ALLOCATION_BYTES = 2 * 1024 * 1024;
// 本阶段一次受控回调的 Lua 虚拟机指令上限。
constexpr int MAX_INSTRUCTIONS = 20000;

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

// 检查内存装配和文件装配共用的配置边界。
void ValidatePackage(const RulePackage& package) {
  if (!package.m_rulesetId || !package.m_configId || !package.m_resourceId ||
      !std::isfinite(package.m_stepMeters) || package.m_stepMeters <= 0 ||
      package.m_stepMeters > std::numeric_limits<float>::max() ||
      package.m_source.empty() || package.m_source.size() > MAX_SCRIPT_BYTES) {
    throw std::invalid_argument("invalid movement rule package");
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
  luaL_error(vm, "movement rule instruction budget exhausted");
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
                       "space_movement", "t") != LUA_OK) {
    return lua_error(vm);
  }
  ClearEnvironment(vm);
  load.m_reference = luaL_ref(vm, LUA_REGISTRYINDEX);
  return 0;
}

// 一个实体规则调用的只读输入和暂存输出；Lua 栈上借用的指针只在 pcall 内有效。
struct Invocation {
  int m_reference;         // 当前 Space 的已编译闭包。
  SpaceId m_space;         // 调用所属 Space。
  Id m_ruleset;            // 规则版本。
  Id m_config;             // 配置版本。
  Id m_resource;           // 地图版本。
  EntityBinding m_entity;  // 能接收位移的唯一实体与会话代次。
  Tick m_tick;             // 权威分片的当前步号。
  double m_stepMeters;     // 本次固定的最大位移，单位米。
  double m_inputX;         // X 轴输入分量，范围 [-1, 1]。
  double m_inputZ;         // Z 轴输入分量，范围 [-1, 1]。
  std::int64_t m_state;    // 进入时复制的脚本状态，可在本次调用中替换。
  RuleMove m_move{};       // 留待 C++ 校验的位移命令。
  bool m_hasMove = false;  // 同一回调只接受一次位移命令。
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
int Abort(lua_State* vm) { return luaL_error(vm, "movement rule aborted"); }

// 将完整无符号标识按十进制文本交给 Lua，保留最高位，避免浮点精度损失。
void SetId(lua_State* vm, const char* field, Id id) {
  char digits[std::numeric_limits<Id>::digits10 + 1];
  const auto result = std::to_chars(digits, digits + sizeof(digits), id);
  lua_pushlstring(vm, digits, static_cast<std::size_t>(result.ptr - digits));
  lua_setfield(vm, -2, field);
}

// 将输入、固定版本和只针对当前实体的命令入口交给 Lua。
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
  lua_pushnumber(vm, call.m_inputX);
  lua_setfield(vm, -2, "input_x");
  lua_pushnumber(vm, call.m_inputZ);
  lua_setfield(vm, -2, "input_z");
  lua_pushnumber(vm, call.m_stepMeters);
  lua_setfield(vm, -2, "step_meters");
  lua_pushinteger(vm, call.m_state);
  lua_setfield(vm, -2, "state");
  lua_pushvalue(vm, 1);
  lua_pushcclosure(vm, StageMove, 1);
  lua_setfield(vm, -2, "move");
  lua_pushvalue(vm, 1);
  lua_pushcclosure(vm, StageState, 1);
  lua_setfield(vm, -2, "set_state");
  lua_pushcfunction(vm, Abort);
  lua_setfield(vm, -2, "abort");
  lua_call(vm, 1, 0);
  return 0;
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
  ValidatePackage(package);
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
      m_chunkRef(LUA_NOREF) {
  ValidatePackage(package);
  if (!vm || !space_id) {
    throw std::invalid_argument("invalid Lua space binding");
  }
  ChunkLoad load{package.m_source};
  std::string failure;
  if (!RunProtected(vm, Compile, &load, LOAD_ALLOCATION_BYTES, &failure)) {
    throw std::invalid_argument("cannot compile movement rule: " + failure);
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
  const bool success = RunProtected(m_vm, Invoke, &call, CALL_ALLOCATION_BYTES);
  // Lua 可显式写 _ENV。即使回调报错，也在暂存区离开栈前解除该引用。
  lua_rawgeti(m_vm, LUA_REGISTRYINDEX, m_chunkRef);
  ClearEnvironment(m_vm);
  lua_pop(m_vm, 1);
  if (!success) {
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

}  // namespace pop
