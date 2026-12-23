// Platform 的交易协调器和角色事务执行器各自持有 AMQP 信道。
// 同桶买卖双方分别按当前归属登记，交割仍由存储过程在同一事务内完成。
#include <yaml-cpp/yaml.h>

#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "engine/core/log.h"
#include "services/assets/repository.h"
#include "services/market/market.h"
#include "storage/amqp/channel.h"

namespace pop {
namespace {
using namespace std::chrono_literals;
constexpr std::size_t MAX_BODY = 8192;  // 包括独立物品属性的消息上限。
constexpr unsigned MAX_ATTEMPTS = 8;    // 非法 Broker 消息隔离前的投递预算。
constexpr std::size_t MAX_HELD = 64;    // 等待角色事务完成的本信道投递上限。

// 从游戏部署读取分片设置，使用与角色会话目录相同的模运算。
unsigned Number(const char* key, unsigned fallback) {
  const char* raw = std::getenv(key);
  if (!raw) return fallback;
  std::string_view value(raw);
  unsigned result = 0;
  const auto end = value.data() + value.size();
  const auto parsed = std::from_chars(value.data(), end, result);
  if (parsed.ec != std::errc{} || parsed.ptr != end)
    throw std::invalid_argument("invalid market shard");
  return result;
}

// 单个 World 内市场的队列与资产事件订阅相互独立。
class Worker final : public MarketWorker {
 public:
  // 参数在启动前完成校验，固定实例仅用于兼容按 Worker 限定归属的执行器。
  Worker(std::string uri, std::string world, std::string instance,
         unsigned shard, unsigned shards, AssetDomain domain)
      : m_uri(std::move(uri)),
        m_exchange("pop.market." + world),
        m_instance(std::move(instance)),
        m_shard(shard),
        m_shards(shards),
        m_domain(domain),
        m_thread([this](std::stop_token token) { run(token); }) {}

 private:
  // 原请求和回执各自按角色桶发送，便于回读对应源分片。
  std::string route(AssetDomain source, unsigned shard) const {
    return source == AssetDomain::World ? "actor." + std::to_string(shard)
                                        : "reply";
  }

  // 无消费者时也预建持久队列，使消息可在目标实例恢复后交付。
  void declare(const std::string& name) {
    if (m_declared.contains(name)) return;
    m_channel->declare(m_exchange, m_exchange + "." + name, name, MAX_ATTEMPTS);
    m_declared.insert(name);
  }

  // 单个 Outbox 租约只在当前发布确认返回后更新，丢失确认会重发同一消息。
  bool relay() {
    const auto source = m_domain;
    const auto claim =
        YAML::Load(AssetScalar(source, "CALL pop_market_claim()", {}));
    if (!claim || claim.IsNull()) return false;
    const auto body = claim["body"].as<std::string>();
    const auto row = YAML::Load(body);
    const auto target = route(source, row["who"].as<Id>() % m_shards);
    const auto id = row["id"].as<std::string>();
    declare(target);
    const bool confirmed = m_channel->publish(m_exchange, target, id, "market",
                                              "application/json", body);
    AssetScalar(source, "CALL pop_market_confirm(?,?,?)",
                {id, claim["epoch"].as<std::string>(), confirmed ? "1" : "0"});
    return true;
  }

  // 消费前验证信封等于原主写库 Outbox。重投读取相同角色事务和交易决定。
  bool consume() {
    const auto source = m_domain == AssetDomain::Player ? AssetDomain::World
                                                        : AssetDomain::Player;
    if (source == AssetDomain::World && m_held.size() >= MAX_HELD) return false;
    const auto name = route(source, m_shard);
    declare(name);
    auto message = m_channel->get(m_exchange + "." + name);
    if (!message.m_tag) return false;
    std::string id;
    YAML::Node row;
    Id who = 0;
    try {
      row = YAML::Load(message.m_body);
      id = row["id"].as<std::string>();
      who = row["who"].as<Id>();
    } catch (const YAML::Exception&) {
      m_channel->settle(message.m_tag, false, false);
      return true;
    }
    if (id.size() > 96 || !who) {
      m_channel->settle(message.m_tag, false, false);
      return true;
    }
    if (source == AssetDomain::World) {
      if (who % m_shards != m_shard ||
          AssetScalar(AssetDomain::World,
                      "SELECT EXISTS(SELECT 1 FROM market_outbox "
                      "WHERE event_id=? AND body=CAST(? AS JSON))",
                      {id, message.m_body}) != "1") {
        m_channel->settle(message.m_tag, false, false);
        return true;
      }
      // 同桶两份决定已在同一 Market
      // 事务提交，一并暂存，防止一侧被信道配额阻塞。
      const auto seller = row["seller"].as<Id>();
      const auto buyer = row["buyer"].as<Id>();
      const auto stage = row["stage"].as<std::string>();
      if (stage != "PREPARE" && buyer &&
          seller % m_shards == buyer % m_shards) {
        const auto sibling_id = row["trade"].as<std::string>() + ":" +
                                std::to_string(who == seller ? buyer : seller) +
                                ":" + stage;
        const auto sibling = AssetScalar(
            AssetDomain::World,
            "SELECT CAST(body AS CHAR) FROM market_outbox WHERE event_id=?",
            {sibling_id});
        AssetScalar(AssetDomain::Player, "CALL pop_market_stage(?)", {sibling});
      }
      if (AssetScalar(AssetDomain::Player, "CALL pop_market_stage(?)",
                      {message.m_body}) != "1") {
        m_held.emplace(message.m_tag, std::move(id));
        return true;
      }
    } else {
      if (AssetScalar(AssetDomain::World, "CALL pop_market_ack(?)",
                      {message.m_body}) != "1") {
        m_channel->settle(message.m_tag, false, false);
        return true;
      }
    }
    m_channel->settle(message.m_tag, true, false);
    return true;
  }

  // 同桶交割可能等待另一方登记当前代次。即使上次没有推进，也从下一个
  // 活跃持有者继续，避免反复选中已登记的一方。两份写权由原过程锁定复核。
  bool processPending() {
    if (m_instance.empty()) {
      m_lastOwner = AssetScalar(
          AssetDomain::Player,
          "SELECT COALESCE(MIN(CASE WHEN g.owner_instance_id > CAST(? AS "
          "BINARY) "
          "THEN g.owner_instance_id END), MIN(g.owner_instance_id), '') "
          "FROM market_pending p JOIN player_owner_guard g "
          "ON g.character_id=p.actor WHERE NOT p.done AND g.active "
          "AND g.owner_instance_id<>''",
          {m_lastOwner});
      if (m_lastOwner.empty()) return false;
    }
    const auto& owner = m_instance.empty() ? m_lastOwner : m_instance;
    return AssetScalar(AssetDomain::Player, "CALL pop_market_process(?,?)",
                       {owner, std::to_string(m_shards)}) == "1";
  }

  // 即使待办已被其他执行器完成，也要核对本信道尚未确认的原单。
  bool apply() {
    bool progress = processPending();
    for (auto it = m_held.begin(); it != m_held.end();) {
      if (AssetScalar(AssetDomain::Player,
                      "SELECT done FROM market_pending WHERE event_id=?",
                      {it->second}) == "1") {
        m_channel->settle(it->first, true, false);
        it = m_held.erase(it);
        progress = true;
      } else {
        ++it;
      }
    }
    return progress;
  }

  // 无任务时可中止地等待，连接异常时保留数据库决定并重新获取投递。
  void run(std::stop_token token) {
    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    bool warned = false;
    while (!token.stop_requested()) {
      bool progress = false;
      try {
        if (!m_channel)
          m_channel = std::make_unique<EventChannel>(m_uri, 1500ms, MAX_BODY);
        if (m_domain == AssetDomain::Player) progress = apply();
        progress |= relay();
        progress |= consume();
        warned = false;
      } catch (const std::exception&) {
        if (!warned) LOG_INFO("event=market_delivery_wait shard={}", m_shard);
        warned = true;
        m_channel.reset();
        m_declared.clear();
        m_held.clear();
        progress = false;
      }
      if (!progress)
        wake.wait_for(lock, token, warned ? 250ms : 50ms, [] { return false; });
    }
  }

  std::string m_uri;        // Broker 地址，凭据仅用于建立连接。
  std::string m_exchange;   // 当前 World 的可靠市场交换机。
  std::string m_instance;   // 非空时限定原工具登记的 Worker 身份。
  std::string m_lastOwner;  // Platform 上次调度的持有者，仅用于轮转。
  unsigned m_shard;         // 数据库角色桶编号。
  unsigned m_shards;        // 角色桶总数。
  AssetDomain m_domain;     // 交易域协调决定，角色域执行本桶的角色事务。
  std::set<std::string> m_declared;             // 本信道已建立的路由。
  std::map<std::uint64_t, std::string> m_held;  // 已暂存待本地事务完成的投递。
  std::unique_ptr<EventChannel> m_channel;      // 仅基础设施线程访问。
  std::jthread m_thread;                        // 析构时先关闭后台线程。
};

// 在各进程验证自己所用的执行身份和消息订阅配置。
std::unique_ptr<MarketWorker> Start(AssetDomain domain,
                                    const std::string& instance) {
  const auto* enabled = std::getenv("POP_MARKET_ENABLED");
  if (!enabled || std::string_view(enabled) != "1") return {};
  const auto* uri = std::getenv("POP_ASSET_AMQP_URI");
  const auto* world = std::getenv("POP_WORLD");
  const auto shard =
      domain == AssetDomain::Player ? Number("POP_ASSET_PLAYER_SHARD", 0) : 0;
  const auto shards = Number("POP_ASSET_PLAYER_SHARDS", 1);
  if (!uri || !*uri || !world || !*world ||
      std::string_view(world).size() > 96 ||
      std::string_view(world).find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") !=
          std::string_view::npos ||
      !shards || shard >= shards)
    throw std::invalid_argument("invalid market deployment");
  return std::make_unique<Worker>(uri, world, instance, shard, shards, domain);
}
}  // namespace

std::unique_ptr<MarketWorker> StartMarketCoordinator() {
  return Start(AssetDomain::World, "");
}

std::unique_ptr<MarketWorker> StartMarketWorker(const std::string& instance) {
  return Start(AssetDomain::Player, instance);
}
}  // namespace pop
