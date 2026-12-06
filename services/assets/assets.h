// 声明角色资产的持久操作，只在有界业务或数据库执行器调用。请求身份可跨连接重试。
#pragma once

#include <string>
#include <string_view>

#include "engine/core/types.h"

namespace pop {

// 角色分片返回的提交结果，未知结果通过首次请求号继续查询。
enum class AssetCode {
  Unknown,    // 连接或提交结果未知。
  Committed,  // 已保存原操作和全部资产变更。
  Rejected,   // 业务条件不满足。
  Conflict,   // 相同请求号与已登记的购买参数冲突。
  NotFound,   // 主写端在本次查询时尚无原请求。
  Busy,       // 执行器尚未受理。
  Stale       // 身份、会话或 Player 写入守卫已失效。
};

// 角色主写端已安装的消耗品进度。世界决定回投后更新，独立于首次扣除结果。
enum class ItemUseProgress {
  None,            // 没有对应已提交扣除，或本次为购买。
  Deducted,        // 已持久扣除，等待世界决定回投。
  ApplyCommitted,  // 已收到世界提交的生效决定。
  Refunded         // 已收到确定取消且已持久恢复物品。
};

// Gateway 提供可信账号和已入场角色，请求号由客户端在首次发送前持久保存。
struct AssetRequest {
  Id m_account;       // 从可信物理连接取得的账号。
  Id m_character;     // 已授权角色。
  Id m_sessionEpoch;  // 当前角色会话代次。
  Id m_request;       // 本角色稳定请求号。
  Id m_product;       // 游戏登记的商品标识，查询时忽略。
  Id m_quantity;      // 要购买的商品份数，查询时忽略。
};

// 持久结果保留本次提交时的余额和物品数量，供跨网关重连恢复。
struct AssetResult {
  AssetCode m_code = AssetCode::Unknown;  // 持久完成状态。
  std::string m_purchaseId{};  // 服务端 128 位原操作号的小写十六进制。
  Id m_balance = 0;            // 成交后此货币余额。
  Id m_count = 0;              // 成交后此物品数。
  std::string m_reason{};      // 内部业务诊断。
  ItemUseProgress m_useProgress = ItemUseProgress::None;  // 当前道具进度。
};

// 已完成入场后初始化首次持有者或读取同实例既有代次，失效返回零，读取失败抛异常。
Id ActivateAssetOwner(Id account, Id character, Id session_epoch,
                      std::string_view instance);

// 事务内复核角色会话、Player 写权、稳定请求号和游戏报价后扣款并交付。
AssetResult Purchase(const AssetRequest& request,
                     std::string_view player_instance, Id owner_epoch);

// 在当前角色主写端查询既有请求的原结果，支持新会话及新网关。
AssetResult QueryPurchase(const AssetRequest& request,
                          std::string_view player_instance, Id owner_epoch);

// 按可信入场路由扣除角色物品，m_product 在此调用中表示物品标识。
AssetResult UseItem(const AssetRequest& request,
                    std::string_view player_instance, Id owner_epoch, Id space,
                    Id generation);

// 按首次请求号查询原扣除结果；效果生效及补偿通过世界决定推进。
AssetResult QueryItemUse(const AssetRequest& request,
                         std::string_view player_instance, Id owner_epoch);

}  // namespace pop
