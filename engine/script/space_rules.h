// 声明 Scene 线程持有的场景规则宿主。每场固定一份脚本与配置，
// 只在完整规则调用成功后提交暂存的脚本状态与当前实体位移。

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "engine/core/types.h"
#include "engine/script/lua_vm.h"

namespace pop {

// 启动时加载的规则资源，所有版本号均由该 Space 的装配配置指定。
struct RulePackage {
  Id m_rulesetId;        // 当前 Lua 规则版本。
  Id m_configId;         // 本次规则使用的不可变配置版本。
  Id m_resourceId;       // 这份配置适用的地图资源版本。
  double m_stepMeters;   // 一个服务器 Tick 允许的最大移动距离，单位米。
  std::string m_source;  // 仅在分片安装时编译的 Lua 文本。
};

// 从本地只读包读取 Protobuf 配置和 Lua 文本，格式或范围错误时抛出异常。
RulePackage LoadRulePackage(const std::filesystem::path& config_path,
                            const std::filesystem::path& script_path);

// 一次规则回调提交的平面位移，坐标采用地图的右手坐标系。
struct RuleMove {
  double m_x = 0;  // X 轴增量，单位米。
  double m_z = 0;  // Z 轴增量，单位米。
};

// 同一 VM 内的一个 Space 持有独立规则引用和脚本状态，所有调用均在分片线程。
class SpaceRules {
 public:
  // 在 vm 内安装 package，绑定 space_id；VM 必须晚于本对象释放。
  SpaceRules(lua_State* vm, SpaceId space_id, const RulePackage& package);
  // 在所属分片上回收编译脚本引用。
  ~SpaceRules();
  // 每个引用只由一个 Space 释放。
  SpaceRules(const SpaceRules&) = delete;
  // 禁止覆盖另一场的活动上下文。
  SpaceRules& operator=(const SpaceRules&) = delete;

  // 接收当前分片已验证的实体绑定、模拟步与归一化方向分量。成功返回位移；
  // 输入无效、脚本异常或越过配置边界时返回空值并丢弃本次所有暂存修改。
  std::optional<RuleMove> move(EntityBinding binding, Tick tick, double input_x,
                               double input_z);

  // 在已验证的同一脚本状态 Schema 上安装快照水位。
  void restoreState(std::int64_t state) { m_state = state; }

  // 当前规则集合的不可变制品标识。
  Id rulesetId() const { return m_rulesetId; }

  // 当前规则读取的不可变配置标识。
  Id configId() const { return m_configId; }

  // 返回本场最近一次成功规则调用提交的样例整数状态。
  std::int64_t state() const { return m_state; }

 private:
  lua_State* m_vm;           // 借用分片 VM，仅在所属线程访问。
  SpaceId m_spaceId;         // 规则可见的场景身份。
  Id m_rulesetId;            // 该场安装的规则版本。
  Id m_configId;             // 每次回调固定的配置版本。
  Id m_resourceId;           // 规则与查询共享的地图版本。
  double m_stepMeters;       // 每个 Tick 的移动上限，单位米。
  int m_chunkRef;            // Lua 注册表中编译脚本的私有引用。
  std::int64_t m_state = 0;  // 当前 Space 已提交的 Schema 整数。
};

}  // namespace pop
