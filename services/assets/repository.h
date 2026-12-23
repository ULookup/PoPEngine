// 为资产与结算仓储按域取得有界 ODB 主写连接；一次过程占用同一连接直到提交。
#pragma once

#include <initializer_list>
#include <string>
#include <string_view>

namespace pop {
// 选择当前进程所服务的角色或世界逻辑分片。
enum class AssetDomain {
  Player,       // 角色守卫、余额与请求结果。
  PlayerView,   // 无锁读取 Godogs 现场版本及私人状态。
  CombatInbox,  // 战斗事实接收和原号查收，发奖线程不得借用。
  Combat,       // 战斗结算独立于市场与展示读取。
  Directory,    // 查询当前角色归属，独立于快照和结算。
  World         // Space 守卫、持久出生与效果决定。
};

// 在主写连接执行一条参数化标量查询，保留传输失败供调用者区分未知结果。
std::string AssetScalar(AssetDomain domain, std::string_view sql,
                        std::initializer_list<std::string_view> params);

// 在提交前生成 128 位随机业务标识。数据库唯一键保护极小概率的碰撞。
std::string NewAssetId();
}  // namespace pop
