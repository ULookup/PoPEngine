// 将邮件授权和角色领取事实送入分片队列。角色事务确认后才更新投递状态。
#include <yaml-cpp/yaml.h>

#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>

#include "engine/core/log.h"
#include "services/assets/repository.h"
#include "services/season/season.h"
#include "storage/amqp/channel.h"

namespace pop {
namespace {
using namespace std::chrono_literals;
constexpr unsigned RETRIES = 8;       // Broker 拒绝重试超过此数时隔离。
constexpr unsigned MAX_BYTES = 4096;  // 授权信封只携带角色、数量与身份。

// 部署路由与 Gateway 使用相同的角色编号取模规则。
unsigned ShardSetting(const char* key, unsigned fallback) {
  if (const auto* value = std::getenv(key)) {
    std::string_view text(value);
    unsigned number = 0;
    const auto parsed =
        std::from_chars(text.data(), text.data() + text.size(), number);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
      throw std::invalid_argument("invalid season bucket");
    return number;
  }
  return fallback;
}

// 单线程独占 Broker 信道，在数据库认领事务之外等待发布确认。
class MailPump final : public SeasonDelivery {
 public:
  // 启动后按角色桶消费授权或按 World 消费角色确认。
  MailPump(bool player, std::string uri, std::string world, unsigned shard,
           unsigned count)
      : m_player(player),
        m_uri(std::move(uri)),
        m_exchange("pop.mail." + world),
        m_shard(shard),
        m_count(count),
        m_thread([this](std::stop_token stop) { run(stop); }) {}

 private:
  // 本机所属领域决定 Outbox 数据库。
  AssetDomain domain() const {
    return m_player ? AssetDomain::Player : AssetDomain::World;
  }
  // 所有生产者先声明目标消费者队列，保留暂未上线角色桶的消息。
  std::string ensureRoute(const std::string& route) {
    const auto queue = m_exchange + "." + route;
    if (!m_routes.contains(route)) {
      m_channel->declare(m_exchange, queue, route, RETRIES);
      m_routes.insert(route);
    }
    return queue;
  }
  // 推进一条已提交事件。相同业务 ID 可在崩溃重启后重新投递。
  bool relay() {
    const auto next =
        YAML::Load(AssetScalar(domain(), "CALL pop_season_next()", {}));
    if (next.IsNull()) return false;
    const auto who = next["who"].as<std::uint64_t>();
    const auto id = next["id"].as<std::string>();
    const auto route = m_player ? std::string("display")
                                : "recipient." + std::to_string(who % m_count);
    auto body = next["body"].as<std::string>();
    if (m_player) {
      if (who % m_count != m_shard) {
        AssetScalar(domain(), "CALL pop_season_sent(?,?,?)",
                    {id, next["epoch"].as<std::string>(), "0"});
        LOG_ERROR("event=season_receipt_wrong_shard recipient={} shard={}", who,
                  m_shard);
        return true;
      }
      body =
          "{\"shard\":" + std::to_string(m_shard) + ",\"event\":" + body + "}";
    }
    ensureRoute(route);
    const bool ok = m_channel->publish(m_exchange, route, id,
                                       next["kind"].as<std::string>(),
                                       "application/json", body);
    AssetScalar(domain(), "CALL pop_season_sent(?,?,?)",
                {id, next["epoch"].as<std::string>(), ok ? "1" : "0"});
    return true;
  }
  // 格式无效的消息进入隔离队列，暂时数据库错误时释放信道由 Broker 重投。
  bool consume(const std::string& queue) {
    auto message = m_channel->get(queue);
    if (!message.m_tag) return false;
    bool valid = false;
    try {
      const auto envelope = YAML::Load(message.m_body);
      const auto evt = m_player ? envelope : envelope["event"];
      auto who = evt["who"].as<std::uint64_t>();
      auto id = evt["id"].as<std::string>();
      auto kind = evt["kind"].as<std::string>();
      valid = !message.m_oversize && who && id.size() == 32 &&
              id.find_first_not_of("abcdef0123456789") == id.npos &&
              (m_player
                   ? who % m_count == m_shard &&
                         (kind == "install" || kind == "revoke")
                   : kind == "ready" || kind == "revoked" || kind == "claimed");
      if (valid && m_player) {
        // 即使 Broker
        // 重投陈旧信封，接收角色域仍核对来源主库中已提交的不可变事实。
        valid =
            AssetScalar(
                AssetDomain::World,
                "SELECT EXISTS(SELECT 1 FROM season_event WHERE event_id=? AND "
                "character_id=? AND payload=CAST(? AS JSON))",
                {kind + ":" + id, std::to_string(who), message.m_body}) == "1";
      }
    } catch (const YAML::Exception&) {
      valid = false;
    }
    if (valid && m_player) {
      AssetScalar(domain(), "CALL pop_season_grant(?)", {message.m_body});
    } else if (valid) {
      // 角色回执必须同时匹配发件桶、角色和该授权签发时的私有凭据。
      valid = AssetScalar(domain(), "CALL pop_season_display(?,?)",
                          {message.m_body, std::to_string(m_count)}) == "ok";
    }
    m_channel->settle(message.m_tag, valid, false);
    return true;
  }
  // 每轮公平推进封榜、发布与消费。数据库故障保留 Outbox 与 Broker 在途记录。
  void run(std::stop_token stop) {
    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    bool warned = false;
    while (!stop.stop_requested()) {
      bool work = false;
      try {
        if (!m_channel)
          m_channel = std::make_unique<EventChannel>(m_uri, 1500ms, MAX_BYTES);
        const auto queue = ensureRoute(
            m_player ? "recipient." + std::to_string(m_shard) : "display");
        if (!m_player)
          work =
              AssetScalar(domain(), "CALL pop_season_progress()", {}) != "idle";
        work |= relay();
        work |= consume(queue);
        warned = false;
      } catch (const std::exception&) {
        if (!warned)
          LOG_INFO("event=season_delivery_wait player={} shard={}", m_player,
                   m_shard);
        warned = true;
        work = false;
        m_channel.reset();
        m_routes.clear();
      }
      if (!work)
        wake.wait_for(lock, stop, warned ? 250ms : 50ms, [] { return false; });
    }
  }
  bool m_player;                            // true 表示角色授权接收端。
  std::string m_uri;                        // 含凭据的部署地址，仅信道使用。
  std::string m_exchange;                   // 隔离当前 World 的消息交换机。
  unsigned m_shard;                         // 当前角色桶。
  unsigned m_count;                         // 角色桶总数。
  std::unique_ptr<EventChannel> m_channel;  // 当前基础设施线程独占。
  std::set<std::string> m_routes;           // 当前信道已声明的路由。
  std::jthread m_thread;                    // 先停止线程，再析构它借用的成员。
};
}  // namespace

std::unique_ptr<SeasonDelivery> StartSeasonDelivery(bool player) {
  const auto* uri = std::getenv("POP_SEASON_AMQP_URI");
  if (!uri || !*uri) return {};
  const auto* world = std::getenv("POP_WORLD");
  const auto count = ShardSetting("POP_ASSET_PLAYER_SHARDS", 1);
  const auto shard = ShardSetting("POP_ASSET_PLAYER_SHARD", 0);
  if (!world || !*world || std::string_view(world).size() > 96 ||
      std::string_view(world).find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") !=
          std::string_view::npos ||
      !count || shard >= count)
    throw std::invalid_argument("invalid season delivery configuration");
  return std::make_unique<MailPump>(player, uri, world, shard, count);
}
}  // namespace pop
