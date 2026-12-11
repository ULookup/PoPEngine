// 声明 Scene 分片独占的规则宿主。移动和战斗读取按场绑定的规则包，
// 战斗回调只生成暂存结果，由 Scene 在接受整个动作时提交。
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "engine/core/types.h"
#include "engine/script/lua_vm.h"
#include "engine/spatial/spatial_map.h"

namespace pop {

// 动作生效时由 Scene 提供的查询。位置和轨迹均属于当前权威 Tick。
enum class RuleQuery {
  Self,        // 作用于施法者。
  Instant,     // 查询指定目标、射程与遮挡。
  Area,        // 查询效果覆盖的角色。
  Projectile,  // 沿本步弹道扫掠到首个接触点。
};

// 版本化资源中一个动作的公开查询参数，由接入游戏分配动作标识。
struct ActionRule {
  Id m_actionId;                 // 游戏定义的动作标识。
  int m_priority;                // 同 Tick 内优先级，较小值先执行。
  RuleQuery m_query;             // 生效时使用的查询类型。
  Tick m_delayTicks;             // 受理至生效间隔，单位服务器 Tick。
  float m_rangeMeters;           // 瞬发最远距离或弹体最大行程，单位米。
  float m_radiusMeters;          // 范围或弹体查询半径，单位米。
  float m_projectileStepMeters;  // 弹体每个服务器 Tick 推进的距离，单位米。
  Tick m_cooldownTicks = 0;      // 该角色再次受理此动作的最短间隔，单位 Tick。
};

// 开启本场战斗时使用的实体初值。旧移动规则的生命初值为零。
struct CombatDefaults {
  int m_health = 0;              // 新生命周期的临时生命值。
  int m_resource = 0;            // 新生命周期可用的临时动作资源。
  float m_bodyRadiusMeters = 0;  // 实体水平碰撞半径，单位米。
  bool m_blocking = false;       // 是否启用角色间的移动阻挡。
  bool m_transferHealth = false;     // 游戏是否携带生命值换图。
  bool m_transferResource = false;   // 游戏是否携带临时资源换图。
  bool m_transferCooldowns = false;  // 游戏是否携带本角色的剩余冷却。
  bool m_transferDodge = false;      // 游戏是否携带剩余闪避时间。
};

// 启动时加载的不可变资源，版本与地图和当前 Space 绑定。
struct RulePackage {
  Id m_rulesetId;                       // 当前 Lua 规则版本。
  Id m_configId;                        // 本次规则使用的不可变配置版本。
  Id m_resourceId;                      // 这份配置适用的地图资源版本。
  double m_stepMeters;                  // 一个服务器 Tick 的移动上限，单位米。
  std::string m_source;                 // 仅在分片安装时编译的 Lua 文本。
  CombatDefaults m_combat{};            // 游戏选择的初始战斗属性。
  std::vector<ActionRule> m_actions{};  // 游戏按唯一动作号配置的查询。

  // 返回随规则包进入控制邮箱的动态存储预算，单位字节。
  std::size_t dynamicBytes() const {
    return m_source.capacity() + m_actions.capacity() * sizeof(ActionRule);
  }
};

// 从本地只读包读取 Protobuf 配置和 Lua 文本，格式或范围错误时抛出异常。
RulePackage LoadRulePackage(const std::filesystem::path& config_path,
                            const std::filesystem::path& script_path);

// Lua 请求导航的目标点。寻路由地图模块在调用结束后查询。
struct RuleDestination {
  double m_x;  // 服务端地图的 X 坐标，单位米。
  double m_z;  // 服务端地图的 Z 坐标，单位米。
};

// 一次移动调用产生的方向位移或导航目标，坐标系由当前地图确定。
struct RuleMove {
  double m_x = 0;                                  // X 轴直接位移，单位米。
  double m_z = 0;                                  // Z 轴直接位移，单位米。
  std::optional<RuleDestination> m_destination{};  // 脚本指定的导航目标。
};

// 一次战斗回调计算出的整组效果，宿主校验后由 Scene 原子受理。
struct RuleCast {
  int m_cost = 0;                // 施法者消耗的临时资源。
  int m_healthDelta = 0;         // 每个合格目标的生命变化，负数为扣减。
  float m_knockbackMeters = 0;   // 沿施法者到目标方向击退的距离，单位米。
  Tick m_dodgeTicks = 0;         // 给目标授予闪避状态的持续步数。
  std::int64_t m_nextState = 0;  // 整个动作受理后才能提交的脚本状态。
  Id m_recipient = 0;            // 游戏为动作选定的持久角色，零表示不发奖励。
};

// 当前阶段内沿轨迹取得的首次接触；地图遮挡用零实体标识表示。
struct RuleContact {
  float m_fraction;  // 接触点距起点占查询线段的比例，范围 [0, 1]。
  Id m_entity;       // 接触实体标识，地图遮挡为零。
  Id m_generation;   // 接触实体生命周期代次，地图遮挡为零。
};

// 受限查询的结果。预算不足或端点无效时，宿主终止整个规则调用。
struct RuleSweep {
  bool m_complete = false;           // 已完成所有必要的候选检查。
  std::optional<RuleContact> m_hit;  // 查询完成后为空表示全程无接触。
};

// 分片借给单次规则调用的只读视图，所有坐标和轨迹锁定在当前 Space 与 Tick。
struct RuleCombatView {
  Position m_source{};                       // 攻击者移动与碰撞完成后的中心。
  Id m_target = 0;                           // 客户端请求的目标身份。
  Id m_targetGeneration = 0;                 // 客户端期望的目标生命周期代次。
  std::optional<Position> m_targetPosition;  // 身份匹配时的阶段位置。
  float m_aimX = 0;                          // 指令的水平 X 瞄准分量。
  float m_aimZ = 0;                          // 指令的水平 Z 瞄准分量。

  // 分片持有视图，规则调用结束即释放。
  virtual ~RuleCombatView() = default;
  // 仅返回可信入场的当前生命周期所绑定的持久角色。其他实体返回零。
  virtual Id character(Id /*entity*/, Id /*generation*/) const { return 0; }
  // 查询两个地图点之间的首次静态遮挡。
  virtual RuleSweep wall(Position from, Position to) const = 0;
  // 沿线段扫掠指定半径（米），对地图和本步运动实体取最早接触。
  virtual RuleSweep sweep(Position from, Position to, float radius) const = 0;
};

// 同一 VM 内的一个 Space 持有独立规则引用和脚本状态，调用均在分片线程。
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

  // 以当前实体和归一化方向分量计算移动。失败时丢弃脚本状态与移动命令。
  std::optional<RuleMove> move(EntityBinding binding, Tick tick, double input_x,
                               double input_z);

  // 查询本规则包的动作声明，未知动作返回空指针。借用期止于规则包替换。
  const ActionRule* action(Id action_id) const;

  // 根据受理时的施法者快照生成完整命令。成功也仅返回值，Scene 完成校验后
  // 才能在同一次分片调用中通过 restoreState 提交 m_nextState。
  std::optional<RuleCast> cast(EntityBinding binding, Tick tick, Id action_id,
                               int health, int resource,
                               const RuleCombatView* view = nullptr);

  // 安装已受理动作或同一状态 Schema 的检查点所携带的脚本状态。
  void restoreState(std::int64_t state) { m_state = state; }

  // 当前规则集合的不可变制品标识。
  Id rulesetId() const { return m_rulesetId; }

  // 当前规则读取的不可变配置标识。
  Id configId() const { return m_configId; }

  // 返回本场最近一次成功提交的脚本状态。
  std::int64_t state() const { return m_state; }

  // 本规则包指定的每步移动上限，单位米。
  double stepMeters() const { return m_stepMeters; }

  // 返回本规则包的新角色战斗初值和阻挡设置。
  const CombatDefaults& combatDefaults() const { return m_combat; }

 private:
  lua_State* m_vm;                    // 借用分片 VM，仅在所属线程访问。
  SpaceId m_spaceId;                  // 规则可见的场景身份。
  Id m_rulesetId;                     // 该场安装的规则版本。
  Id m_configId;                      // 每次回调固定的配置版本。
  Id m_resourceId;                    // 规则与查询共享的地图版本。
  double m_stepMeters;                // 每个 Tick 的移动上限，单位米。
  int m_chunkRef;                     // Lua 注册表中编译脚本的私有引用。
  std::int64_t m_state = 0;           // 最近一次已提交的脚本整数状态。
  CombatDefaults m_combat;            // 新生命周期读取的战斗参数。
  std::vector<ActionRule> m_actions;  // 按动作号升序排列，查询期间始终只读。
};

}  // namespace pop
