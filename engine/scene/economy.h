// 定义 Scene 在 Tick 内使用的异步经济接口，后台通过值副本提交世界分片事务。
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "engine/core/types.h"

namespace pop {

// 一份游戏规则为这个 NPC 生命周期声明的奖励。
struct LifeReward {
  Id m_item = 0;       // 接入游戏的道具标识。
  Id m_quantity = 0;   // 归属角色可获得的份数。
  Id m_recipient = 0;  // 此次致死由游戏规则选定的角色，零表示只提交死亡。
};

// 世界分片已确认的出生状态。Pending 时该实体等待注册或结算。
enum class LifeState {
  Pending,  // 出生身份待注册或致死已发生、尚待提交。
  Alive,    // 已登记且无已提交死亡。
  Dead      // 世界分片已持久提交终态。
};

// 已扣道具的世界记录，生效时恢复同一生命周期的绝对状态。
struct SceneItemEffect {
  std::string m_operation;  // 角色分片的稳定业务号。
  Id m_character;           // 目标角色。
  Id m_generation;          // 激活时预期的实体生命周期。
  Id m_item;                // 游戏道具标识。
  Id m_quantity;            // 已持久扣除的数量。
  Id m_sequence;            // 已提交生效记录的序号，待决定时为零。
  int m_afterHealth;        // 已提交效果的绝对生命值。
  bool m_apply = true;      // 已提交记录是否应写入 HP，取消仅推进水位。
};

// 每个启用经济的场景有独立的异步邮箱。以下调用均不等待外部服务。
class SceneEconomy {
 public:
  // 关闭邮箱并回收其后台任务。
  virtual ~SceneEconomy() = default;
  // Scene 按活动承载代次驱动，代次变化丢弃本地旧任务结果。
  virtual void activate(Id epoch) = 0;
  // 查询或安排注册、死亡结算。killer 为零只确认出生，否则沿原生命结算。
  virtual LifeState life(Id entity, Id generation, Id killer,
                         LifeReward reward) = 0;
  // 首次装载或接管时，主写端确认该序号之后没有待重放的决定才返回真。
  virtual bool recovered(Id applied_sequence) const = 0;
  // 从已提交序号后读取下一笔已生效或待决定记录，已提交记录优先。
  virtual std::optional<SceneItemEffect> nextEffect(Id applied_sequence) = 0;
  // 在效果屏障内提交绝对结果或确定取消；直到原决定出现始终允许重试。
  virtual void decide(const SceneItemEffect& effect, bool apply,
                      int after_health) = 0;
};

// 进程启动时传入可选经济适配器工厂，只在显式启用的地图使用。
using SceneEconomyFactory =
    std::function<std::shared_ptr<SceneEconomy>(SpaceId)>;

}  // namespace pop
