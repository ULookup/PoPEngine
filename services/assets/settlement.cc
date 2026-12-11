// 在世界主写域序列化持久死亡与效果终态，经守卫验证后的历史供场景恢复。
#include "services/assets/settlement.h"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <stdexcept>

#include "services/assets/repository.h"

namespace pop {
namespace {
// 所有写入及读取均在正确 Space 代次的同一个数据库事务内完成。
YAML::Node WorldCall(const WorldAuthority& a, std::string_view op,
                     std::string_view id, Id entity, Id gen, Id who, Id item,
                     Id count, int health, Id after) {
  if (!a.m_space || !a.m_ownerEpoch || a.m_instance.empty() ||
      a.m_instance.size() > 96) {
    throw std::invalid_argument("invalid world authority");
  }
  const auto candidate =
      (op == "BIRTH" || op == "DEATH") ? NewAssetId() : std::string{};
  return YAML::Load(AssetScalar(
      AssetDomain::World, "CALL pop_asset_world(?,?,?,?,?,?,?,?,?,?,?,?,?)",
      {op, std::to_string(a.m_space), a.m_instance,
       std::to_string(a.m_ownerEpoch), id, std::to_string(entity),
       std::to_string(gen), std::to_string(who), std::to_string(item),
       std::to_string(count), std::to_string(health), candidate,
       std::to_string(after)}));
}

// 从同一条已提交的主写记录解析角色、业务身份和绝对结果。
SettlementResult Read(const YAML::Node& value) {
  const auto status = value["code"].as<std::string>();
  if (status == "stale") return {.m_code = AssetCode::Stale};
  if (status == "not_found") return {.m_code = AssetCode::NotFound};
  if (status == "conflict") return {.m_code = AssetCode::Conflict};
  if (status != "committed") return {.m_code = AssetCode::Rejected};
  return {AssetCode::Committed,
          value["op"].as<std::string>(),
          value["life"].as<std::string>(""),
          value["state"].as<std::string>(),
          value["entity"].as<Id>(),
          value["generation"].as<Id>(),
          value["who"].as<Id>(0),
          value["item"].as<Id>(0),
          value["quantity"].as<Id>(0),
          value["sequence"].as<Id>(0),
          value["health"].as<int>(0),
          value["prior_visit"].as<bool>(false)};
}

// 写事务或查询失去结果时调用方以同一稳定身份继续查询。
SettlementResult Single(const WorldAuthority& a, std::string_view cmd,
                        std::string_view id, Id entity, Id gen, Id who, Id item,
                        Id count, int health) {
  try {
    return Read(
        WorldCall(a, cmd, id, entity, gen, who, item, count, health, 0));
  } catch (const std::exception&) {
    return {};
  }
}

// 读取一页确定结果，保留失败以便恢复者重试原水位。
std::vector<SettlementResult> Batch(const WorldAuthority& a,
                                    std::string_view cmd, Id after) {
  auto page = WorldCall(a, cmd, "", 0, 0, 0, 0, 0, 0, after);
  if (!page.IsSequence()) throw std::runtime_error("asset owner unavailable");
  std::vector<SettlementResult> values;
  for (auto row : page) values.push_back(Read(row));
  std::ranges::sort(values, {}, &SettlementResult::m_sequence);
  return values;
}
// 已发布操作号均保存为 OpenSSL 128 位随机标识的规范编码。
bool ValidId(std::string_view id) {
  return id.size() == 32 &&
         id.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}
}  // namespace
SettlementResult RegisterAssetLife(const WorldAuthority& a, Id entity, Id gen) {
  if (!entity || !gen) return {.m_code = AssetCode::Rejected};
  return Single(a, "BIRTH", "", entity, gen, 0, 0, 0, 0);
}
SettlementResult CommitAssetDeath(const WorldAuthority& a,
                                  std::string_view life, Id entity, Id gen,
                                  Id recipient, Id item, Id quantity) {
  const bool reward = recipient ? item && quantity : !item && !quantity;
  if (!ValidId(life) || !entity || !gen || !reward)
    return {.m_code = AssetCode::Rejected};
  return Single(a, "DEATH", life, entity, gen, recipient, item, quantity, 0);
}
std::vector<SettlementResult> PendingAssetEffects(const WorldAuthority& a) {
  return Batch(a, "PENDING", 0);
}
std::vector<SettlementResult> ReadAssetDecisions(const WorldAuthority& a,
                                                 Id after) {
  return Batch(a, "REPLAY", after);
}
SettlementResult DecideAssetEffect(const WorldAuthority& a, std::string_view id,
                                   bool apply, int health) {
  if (!ValidId(id) || health < 0) return {.m_code = AssetCode::Rejected};
  return Single(a, apply ? "APPLY" : "CANCEL", id, 0, 0, 0, 0, 0, health);
}
SettlementResult QueryAssetEffect(const WorldAuthority& a,
                                  std::string_view id) {
  if (!ValidId(id)) return {.m_code = AssetCode::Rejected};
  return Single(a, "QUERY", id, 0, 0, 0, 0, 0, 0);
}
}  // namespace pop
