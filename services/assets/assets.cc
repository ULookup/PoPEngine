// 角色资产工作线程沿用客户端首次请求号并同时验证当前登录代次和 Player 写权。
#include "services/assets/assets.h"

#include <yaml-cpp/yaml.h>

#include "services/assets/repository.h"

namespace pop {
namespace {
// 只接受安装流程注册的可信实例名，防止数据库列截断造成守卫别名。
bool ValidInstance(std::string_view instance) {
  return !instance.empty() && instance.size() <= 96;
}

// 在角色主写库执行购买、物品扣除或原结果查询，四者使用同一身份检查。
AssetResult Run(std::string_view op, const AssetRequest& r,
                std::string_view instance, Id epoch, Id space, Id generation) {
  if (!r.m_account || !r.m_character || !r.m_sessionEpoch || !r.m_request ||
      !epoch || !ValidInstance(instance))
    return {.m_code = AssetCode::Rejected};
  try {
    const auto id = (op == "BUY" || op == "USE") ? NewAssetId() : std::string{};
    auto reply = YAML::Load(AssetScalar(
        AssetDomain::Player,
        "CALL pop_asset_operation(?,?,?,?,?,?,?,?,?,?,?,?)",
        {op, std::to_string(r.m_account), std::to_string(r.m_character),
         std::to_string(r.m_sessionEpoch), std::to_string(r.m_request),
         std::to_string(r.m_product), std::to_string(r.m_quantity),
         std::to_string(space), std::to_string(generation), instance,
         std::to_string(epoch), id}));
    const auto status = reply["code"].as<std::string>();
    AssetCode code = AssetCode::Unknown;
    if (status == "committed")
      code = AssetCode::Committed;
    else if (status == "rejected")
      code = AssetCode::Rejected;
    else if (status == "stale")
      code = AssetCode::Stale;
    else if (status == "conflict")
      code = AssetCode::Conflict;
    else if (status == "not_found")
      code = AssetCode::NotFound;
    const auto state = reply["progress"].as<std::string>();
    ItemUseProgress progress = ItemUseProgress::None;
    if (state == "DEDUCTED") progress = ItemUseProgress::Deducted;
    if (state == "APPLIED") progress = ItemUseProgress::ApplyCommitted;
    if (state == "REFUNDED") progress = ItemUseProgress::Refunded;
    return {code,
            reply["op"].as<std::string>(),
            reply["balance"].as<Id>(),
            reply["count"].as<Id>(),
            reply["reason"].as<std::string>(),
            progress};
  } catch (const std::exception&) {
    return {};
  }
}
}  // namespace

Id ActivateAssetOwner(Id account, Id character, Id session_epoch,
                      std::string_view instance) {
  if (!account || !character || !session_epoch || !ValidInstance(instance))
    return 0;
  return std::stoull(
      AssetScalar(AssetDomain::Player, "CALL pop_asset_owner(?,?,?,?)",
                  {std::to_string(account), std::to_string(character),
                   std::to_string(session_epoch), instance}));
}

AssetResult Purchase(const AssetRequest& request,
                     std::string_view player_instance, Id owner_epoch) {
  return Run("BUY", request, player_instance, owner_epoch, 0, 0);
}
AssetResult QueryPurchase(const AssetRequest& request,
                          std::string_view player_instance, Id owner_epoch) {
  return Run("QUERY_BUY", request, player_instance, owner_epoch, 0, 0);
}
AssetResult UseItem(const AssetRequest& request,
                    std::string_view player_instance, Id owner_epoch, Id space,
                    Id generation) {
  return Run("USE", request, player_instance, owner_epoch, space, generation);
}
AssetResult QueryItemUse(const AssetRequest& request,
                         std::string_view player_instance, Id owner_epoch) {
  return Run("QUERY_USE", request, player_instance, owner_epoch, 0, 0);
}
}  // namespace pop
