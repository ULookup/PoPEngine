// 声明世界分片的持久生命、奖励结算和效果决定。后台任务持有请求至主写端返回。
#pragma once

#include <vector>

#include "services/assets/assets.h"

namespace pop {

// 只有世界分片确认的当前承载可以登记出生、死亡及道具效果终态。
struct WorldAuthority {
  Id m_space;              // 当前地图实例标识。
  Id m_ownerEpoch;         // 可信承载代次。
  std::string m_instance;  // Worker 启动实例标识。
};

// 一条可由后台读回或重放的世界决定，生命和效果只有提交后才供 Scene 应用。
struct SettlementResult {
  AssetCode m_code = AssetCode::Unknown;  // 查询或事务完成状态。
  std::string m_operation{};              // 生命、结算或效果的稳定操作号。
  std::string m_lifeId{};                 // 死亡结果对应的持久出生实例。
  std::string
      m_state{};    // ALIVE、DEAD、PENDING、APPLY_COMMITTED、CANCEL_COMMITTED。
  Id m_entity = 0;  // 出生实体或使用道具的角色。
  Id m_generation = 0;  // 所属生命周期代次。
  Id m_character = 0;   // 领奖角色或道具持有人。
  Id m_item = 0;        // 游戏规则选定的物品。
  Id m_quantity = 0;    // 本次授予或消耗的数量。
  Id m_sequence = 0;    // 世界分片提交决定时分配的恢复水位。
  int m_health = 0;     // 应用效果后应恢复的绝对生命值。
  bool m_priorVisit = false;  // 恢复时该效果已属于角色离开的上一次入场。
};

// 为同一实体出生代次返回原 life_id，新的出生代次取得新标识。
SettlementResult RegisterAssetLife(const WorldAuthority& authority, Id entity,
                                   Id generation);

// 校验出生及世界 owner，一次事务保存死亡。受益角色为零时只登记死亡。
SettlementResult CommitAssetDeath(const WorldAuthority& authority,
                                  std::string_view life_id, Id entity,
                                  Id generation, Id recipient, Id item,
                                  Id quantity);

// 读取已扣除且尚待 Scene 决策的道具，或按恢复水位读取已提交的决定。
// 主写连接、守卫校验或读结果失败时抛异常，调用方保留原恢复进度重试。
std::vector<SettlementResult> PendingAssetEffects(
    const WorldAuthority& authority);
std::vector<SettlementResult> ReadAssetDecisions(
    const WorldAuthority& authority, Id after_sequence);

// 为耗用提交唯一的效果或取消决定。重复调用返回原决定及其恢复水位。
SettlementResult DecideAssetEffect(const WorldAuthority& authority,
                                   std::string_view operation, bool apply,
                                   int health_after);

// 查询已登记效果的持久状态；不存在时返回 NotFound。
SettlementResult QueryAssetEffect(const WorldAuthority& authority,
                                  std::string_view operation);

}  // namespace pop
