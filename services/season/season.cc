// 在 Platform 按赛季持久修订读取排名页，在 Player 主写分片幂等领取邮件附件。
#include "services/season/season.h"

#include <sw/redis++/redis++.h>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "services/assets/repository.h"

namespace pop {
namespace {
constexpr unsigned RANK_PAGE = 16;  // 与持久查询的前瞻行配合判断下一页。
constexpr unsigned MAIL_PAGE =
    4;  // 每页的正文和 JSON 转义字节受主库读取上限约束。

// 将查询拒绝和已经进入提交后的未知结果分别返回给调用方。
season::SeasonReply Reply(std::string_view status) {
  season::SeasonReply out;
  out.set_status(std::string(status));
  return out;
}

// 授权号是服务端生成并以规范小写编码的 128 位身份。
bool ValidGrant(const std::string& id) {
  return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == id.npos;
}

// 榜单页使用认证域已经部署的 Redis Cluster，键按 World 隔离。
sw::redis::RedisCluster& RankCache() {
  static auto cache = [] {
    sw::redis::ConnectionOptions opts;
    const char* host = std::getenv("POP_AUTH_REDIS_HOST");
    if (!host || !*host) throw std::runtime_error("ranking cache unavailable");
    opts.host = host;
    if (const char* port = std::getenv("POP_AUTH_REDIS_PORT")) {
      const std::string_view raw(port);
      int value = 0;
      const auto parsed =
          std::from_chars(raw.data(), raw.data() + raw.size(), value);
      if (parsed.ec != std::errc{} || parsed.ptr != raw.data() + raw.size() ||
          value < 1 || value > 65535)
        throw std::runtime_error("invalid ranking cache port");
      opts.port = value;
    }
    if (const char* user = std::getenv("POP_AUTH_REDIS_USER")) opts.user = user;
    if (const char* password = std::getenv("POP_AUTH_REDIS_PASSWORD"))
      opts.password = password;
    opts.connect_timeout = std::chrono::seconds(1);
    opts.socket_timeout = std::chrono::seconds(1);
    sw::redis::ConnectionPoolOptions pool;
    pool.size = 4;
    pool.wait_timeout = std::chrono::seconds(1);
    return std::make_unique<sw::redis::RedisCluster>(opts, pool);
  }();
  return *cache;
}

// SQL 修订是本页读取的快照位置。并发重建写入各自的修订键。
season::SeasonReply Ranking(const season::SeasonRequest& request) {
  const auto period = std::to_string(request.period_id());
  const auto offset = std::to_string(request.offset());
  const auto revision = AssetScalar(
      AssetDomain::World,
      "SELECT (SELECT revision FROM season_period WHERE period_id=?)",
      {period});
  if (revision == "null") return Reply("missing");
  const char* world = std::getenv("POP_WORLD");
  if (!world || !*world) throw std::runtime_error("missing ranking world");
  const std::string prefix =
      "pop:rank:" + std::string(world) + ":" + period + ":" + offset + ":";
  try {
    const auto cached = RankCache().get(prefix + revision);
    season::SeasonReply out;
    if (cached && out.ParseFromString(*cached) && out.status() == "ok")
      return out;
  } catch (const std::exception&) {
    // 主库持久输入或封存结果可以独立回答本次请求。
  }
  const auto view = YAML::Load(AssetScalar(
      AssetDomain::World, "CALL pop_season_ranks(?,?)", {period, offset}));
  if (view.IsNull()) return Reply("missing");
  auto out = Reply("ok");
  out.set_period_state(view["state"].as<std::string>());
  using Row = std::tuple<std::uint64_t, std::uint64_t, std::int64_t>;
  std::vector<Row> rows;
  for (const auto& r : view["rows"])
    rows.emplace_back(r[0].as<std::uint64_t>(), r[1].as<std::uint64_t>(),
                      r[2].as<std::int64_t>());
  std::ranges::sort(rows);
  if (rows.size() > RANK_PAGE) {
    out.set_next_offset(request.offset() + RANK_PAGE);
    rows.resize(RANK_PAGE);
  }
  for (auto [place, character, score] : rows) {
    auto* entry = out.add_ranks();
    entry->set_rank(place);
    entry->set_character_id(character);
    entry->set_score(score);
  }
  try {
    RankCache().set(prefix + view["revision"].as<std::string>(),
                    out.SerializeAsString(), std::chrono::minutes(5));
  } catch (const std::exception&) {
    // 调用方已经取得权威页，下一次缺页时再重建。
  }
  return out;
}

// 邮件总是以可信收件身份筛选。列表用单调邮件序号分页。
season::SeasonReply Mailbox(const season::SeasonRequest& request,
                            std::uint64_t who) {
  const auto character = std::to_string(who);
  const auto offset = std::to_string(request.offset());
  const auto period = std::to_string(request.period_id());
  std::string rows;
  auto result = Reply("ok");
  constexpr std::string_view LIST =
      "SELECT "
      "JSON_ARRAYAGG(JSON_ARRAY(mail_seq,grant_id,body,state,asset_kind,asset_"
      "id,quantity,expires_at)) "
      "FROM (SELECT * FROM season_mail WHERE character_id=? AND mail_seq>? "
      "ORDER BY mail_seq LIMIT 5) q";
  constexpr std::string_view SINGLE =
      "SELECT "
      "JSON_ARRAYAGG(JSON_ARRAY(mail_seq,grant_id,body,state,asset_kind,asset_"
      "id,quantity,expires_at)) "
      "FROM season_mail WHERE character_id=? AND grant_id=?";
  if (request.command() == season::SeasonRequest::LIST_MAIL) {
    rows = AssetScalar(AssetDomain::World, LIST, {character, offset});
  } else if (request.command() == season::SeasonRequest::QUERY_GRANT) {
    if (!ValidGrant(request.grant_id())) return Reply("rejected");
    rows = AssetScalar(AssetDomain::World, SINGLE,
                       {character, request.grant_id()});
    if (rows == "null") return Reply("missing");
  } else {
    const auto phase = AssetScalar(
        AssetDomain::World,
        "SELECT (SELECT state FROM season_period WHERE period_id=?)", {period});
    if (phase == "null") return Reply("missing");
    result.set_period_state(phase);
    if (phase != "SEALED") {
      result.set_reward_state("waiting");
      return result;
    }
    const auto grant = AssetScalar(AssetDomain::World,
                                   "SELECT (SELECT grant_id FROM season_award "
                                   "WHERE period_id=? AND character_id=?)",
                                   {period, character});
    if (grant == "null") {
      result.set_reward_state("none");
      return result;
    }
    result.set_reward_id(grant);
    result.set_reward_state("planned");
    rows = AssetScalar(AssetDomain::World, SINGLE, {character, grant});
  }
  std::map<std::uint64_t, YAML::Node> entries;
  for (const auto& row : YAML::Load(rows))
    entries.emplace(row[0].as<std::uint64_t>(), row);
  // 使用索引顺序输出，避免 JSON 聚合的实现顺序影响游标。
  if (entries.size() > MAIL_PAGE) {
    entries.erase(std::prev(entries.end()));
    result.set_next_offset(entries.rbegin()->first);
  }
  for (const auto& [seq, row] : entries) {
    auto* entry = result.add_mail();
    entry->set_grant_id(row[1].as<std::string>());
    entry->set_body(row[2].as<std::string>());
    entry->set_state(row[3].as<std::string>());
    entry->set_asset_kind(row[4].as<std::string>());
    entry->set_asset_id(row[5].as<std::uint64_t>());
    entry->set_quantity(row[6].as<std::uint64_t>());
    entry->set_expires_at(row[7].as<std::uint64_t>());
    if (request.command() == season::SeasonRequest::QUERY_SETTLEMENT)
      result.set_reward_state(entry->state());
  }
  return result;
}
}  // namespace

season::SeasonReply SeasonPlatform(const season::SeasonRequest& request,
                                   std::uint64_t who) {
  if (!who) return Reply("rejected");
  try {
    switch (request.command()) {
      case season::SeasonRequest::QUERY_RANK:
        if (!request.period_id()) return Reply("rejected");
        return Ranking(request);
      case season::SeasonRequest::QUERY_SETTLEMENT:
        if (!request.period_id()) return Reply("rejected");
        [[fallthrough]];
      case season::SeasonRequest::QUERY_GRANT:
      case season::SeasonRequest::LIST_MAIL:
        return Mailbox(request, who);
      default:
        return Reply("rejected");
    }
  } catch (const std::exception&) {
    return Reply("unknown");
  }
}

season::SeasonReply SeasonClaim(const season::SeasonRequest& request,
                                std::uint64_t account_id,
                                std::uint64_t character_id,
                                std::uint64_t session_epoch,
                                std::string_view instance,
                                std::uint64_t owner_epoch) {
  if (!account_id || !character_id || !session_epoch || !owner_epoch ||
      instance.empty() || instance.size() > 96 || !request.request_id() ||
      !ValidGrant(request.grant_id()) ||
      request.command() != season::SeasonRequest::CLAIM_MAIL)
    return Reply("rejected");
  try {
    const auto result = YAML::Load(AssetScalar(
        AssetDomain::Player, "CALL pop_season_claim(?,?,?,?,?,?,?,?)",
        {std::to_string(account_id), std::to_string(character_id),
         std::to_string(session_epoch), instance, std::to_string(owner_epoch),
         std::to_string(request.request_id()), request.grant_id(),
         NewAssetId()}));
    auto out = Reply(result["status"].as<std::string>());
    out.set_operation_id(result["op"].as<std::string>());
    out.set_balance_after(result["balance"].as<std::uint64_t>());
    return out;
  } catch (const std::exception&) {
    return Reply("unknown");
  }
}
}  // namespace pop
