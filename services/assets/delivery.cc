// Platform 在专用线程投递资产事件，按角色库的当前归属推进待办。
// Outbox 获发布确认后交接，Inbox 完成后回执。
#include "services/assets/delivery.h"

#include <yaml-cpp/yaml.h>

#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

#include "engine/core/log.h"
#include "services/assets/repository.h"
#include "storage/amqp/channel.h"

namespace pop {
namespace {

using namespace std::chrono_literals;
constexpr std::size_t MAX_EVENT_BYTES =
    4096;                             // JSON 信封含固定业务值的字节上限。
constexpr unsigned MAX_ATTEMPTS = 8;  // 无效路由与投递失败的重试预算。
constexpr std::size_t MAX_HELD = 64;  // 单信道上等待角色 owner 回投的条数。

// 从部署中取得已授权的角色桶数和本实例所访问的数据库桶号。
unsigned Setting(const char* name, unsigned fallback) {
  const char* value = std::getenv(name);
  if (!value) return fallback;
  std::string_view input(value);
  unsigned result = 0;
  auto end = input.data() + input.size();
  auto parsed = std::from_chars(input.data(), end, result);
  if (parsed.ec != std::errc{} || parsed.ptr != end)
    throw std::invalid_argument(std::string("invalid ") + name);
  return result;
}

// 订阅按世界和角色桶分开；World 激活消费者可在同一桶核对原扣除事务。
struct Settings {
  std::string m_uri;       // Broker 地址，可能携带凭据。
  std::string m_exchange;  // 本 World 的持久交换机名。
  unsigned m_shard;        // 本实例连接的角色数据库桶号。
  unsigned m_shards;       // 与 Gateway 采用相同目录顺序的桶总数。
};

// 一次已确认写入的事件在目标域有独立幂等身份与有界信封。
struct Event {
  std::string m_id;     // 消息的稳定标识。
  std::string m_type;   // 生产者登记的业务事实。
  std::string m_op;     // 起源业务的持久身份。
  std::uint64_t m_who;  // 目标角色及其桶路由键。
};

// 只接受此版本注册的业务身份和显式载荷。读主库再核对整份信封。
std::optional<Event> Decode(const std::string& body) {
  if (body.empty() || body.size() > MAX_EVENT_BYTES) return std::nullopt;
  try {
    const auto event = YAML::Load(body);
    Event out{event["id"].as<std::string>(), event["type"].as<std::string>(),
              event["op"].as<std::string>(), event["who"].as<std::uint64_t>()};
    const std::string prefix =
        out.m_type == "asset_posted" ? "posted" : out.m_type;
    if (out.m_op.size() != 32 ||
        out.m_op.find_first_not_of("0123456789abcdef") != std::string::npos ||
        out.m_id != prefix + ":" + out.m_op || !out.m_who ||
        event["schema"].as<unsigned>() != 1 ||
        !event["time"].as<std::uint64_t>() ||
        !event["version"].as<std::uint64_t>())
      return std::nullopt;
    return out;
  } catch (const YAML::Exception&) {
    return std::nullopt;
  }
}

// 同一线程持有一个有界确认信道。不同实例只按 SQL 中已生效的 owner 写个人资产。
class Delivery final : public AssetDelivery {
 public:
  // 配置在启动前验证，断开的基础设施在专用线程重连。
  Delivery(Settings settings, std::string instance)
      : m_settings(std::move(settings)),
        m_instance(std::move(instance)),
        m_thread([this](std::stop_token stop) { run(stop); }) {}

 private:
  // 相同角色映射到同一角色分片；生产者只向这个队列发布一次。
  std::string route(std::string_view domain, unsigned shard) const {
    return std::string(domain) + "." + std::to_string(shard);
  }

  // 每个执行器只订阅当前数据库桶，队列名带 World 防止跨部署串流。
  std::string queue(std::string_view domain) const {
    return m_settings.m_exchange + "." + route(domain, m_settings.m_shard);
  }

  // 生产端也为目标桶预先建立持久订阅，使尚未启动的消费者稍后可接收首笔事件。
  void ensureRoute(std::string_view domain, unsigned shard) {
    const auto key = route(domain, shard);
    if (m_routes.contains(key)) return;
    m_channel->declare(m_settings.m_exchange, m_settings.m_exchange + "." + key,
                       key, MAX_ATTEMPTS);
    m_routes.insert(key);
  }

  // 事务只认领一行，Broker 等待期间释放 MySQL 锁和连接。
  bool relay(AssetDomain source) {
    const auto claim =
        YAML::Load(AssetScalar(source, "CALL pop_asset_claim()", {}));
    if (!claim || claim.IsNull()) return false;
    const auto epoch = claim["epoch"].as<std::uint64_t>();
    const auto domain = claim["destination"].as<std::string>();
    const auto body = claim["body"].as<std::string>();
    auto event = Decode(body);
    if (!event) throw std::runtime_error("invalid committed asset envelope");
    const auto shard =
        static_cast<unsigned>(event->m_who % m_settings.m_shards);
    ensureRoute(domain, shard);
    const bool ok = m_channel->publish(m_settings.m_exchange,
                                       route(domain, shard), event->m_id,
                                       event->m_type, "application/json", body);
    AssetScalar(source, "CALL pop_asset_delivery(?,?,?)",
                {event->m_id, std::to_string(epoch), ok ? "1" : "0"});
    return true;
  }

  // 核实来源持久事实后，接收域在其本地事务内更新 Inbox 和业务记录。
  bool consume(std::string_view domain) {
    if (domain == "PLAYER" && m_held.size() >= MAX_HELD) return false;
    auto message = m_channel->get(queue(domain));
    if (!message.m_tag) return false;
    auto event = Decode(message.m_body);
    if (!event || event->m_who % m_settings.m_shards != m_settings.m_shard ||
        (domain == "WORLD" && event->m_type != "use_deducted") ||
        (domain == "PLAYER" && event->m_type != "death_reward" &&
         event->m_type != "use_cancelled" && event->m_type != "use_applied") ||
        (domain == "AUDIT" && event->m_type != "asset_posted" &&
         event->m_type != "purchased")) {
      m_channel->settle(message.m_tag, false, false);
      return true;
    }
    const auto source =
        domain == "PLAYER" ? AssetDomain::World : AssetDomain::Player;
    if (AssetScalar(source, "CALL pop_asset_verify(?)", {message.m_body}) !=
        "1") {
      m_channel->settle(message.m_tag, false, false);
      return true;
    }
    if (domain == "WORLD") {
      AssetScalar(AssetDomain::World, "CALL pop_asset_activate_event(?)",
                  {message.m_body});
    } else if (domain == "PLAYER") {
      if (AssetScalar(AssetDomain::Player, "CALL pop_asset_stage(?)",
                      {message.m_body}) != "1") {
        m_held.emplace(message.m_tag, std::move(event->m_id));
        return true;
      }
    } else {
      AssetScalar(AssetDomain::Player, "CALL pop_asset_audit(?,?)",
                  {event->m_id, event->m_op});
    }
    m_channel->settle(message.m_tag, true, false);
    return true;
  }

  // 空实例表示 Platform 按本桶生效的归属轮转。游标只控制调度顺序，
  // 事务仍锁定角色守卫并复核持有者和代次，迁移期间不在此处授予写权。
  bool applyPending() {
    if (m_instance.empty()) {
      m_lastOwner = AssetScalar(
          AssetDomain::Player,
          "SELECT COALESCE(MIN(CASE WHEN g.owner_instance_id > CAST(? AS "
          "BINARY) "
          "THEN g.owner_instance_id END), MIN(g.owner_instance_id), '') "
          "FROM asset_delivery_pending p JOIN player_owner_guard g "
          "ON g.character_id=p.character_id WHERE g.active "
          "AND g.owner_instance_id<>'' AND p.state='READY' "
          "AND p.due_at<=CURRENT_TIMESTAMP(6)",
          {m_lastOwner});
      if (m_lastOwner.empty()) return false;
    }
    const auto& owner = m_instance.empty() ? m_lastOwner : m_instance;
    return AssetScalar(AssetDomain::Player, "CALL pop_asset_apply_one(?)",
                       {owner}) == "1";
  }

  // 即使本轮没有可执行的角色，仍检查其他执行器已提交或隔离的待办。
  bool finish() {
    bool progress = applyPending();
    for (auto it = m_held.begin(); it != m_held.end();) {
      const auto state = AssetScalar(
          AssetDomain::Player,
          "SELECT CASE WHEN EXISTS(SELECT 1 FROM asset_inbox WHERE event_id=?) "
          "THEN 'completed' WHEN EXISTS(SELECT 1 FROM asset_delivery_pending "
          "WHERE event_id=? AND state='QUARANTINED') THEN 'quarantined' "
          "ELSE 'pending' END",
          {it->second, it->second});
      if (state != "pending") {
        m_channel->settle(it->first, state == "completed", false);
        it = m_held.erase(it);
        progress = true;
      } else {
        ++it;
      }
    }
    return progress;
  }

  // 逐条公平轮询三个订阅和两个生产域，发生故障时原事件号留在持久路径。
  void run(std::stop_token stop) {
    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    bool warned = false;
    while (!stop.stop_requested()) {
      bool progress = false;
      try {
        if (!m_channel) {
          m_channel = std::make_unique<EventChannel>(m_settings.m_uri, 1500ms,
                                                     MAX_EVENT_BYTES);
          for (auto domain : {"WORLD", "PLAYER", "AUDIT"})
            ensureRoute(domain, m_settings.m_shard);
        }
        progress = finish();
        for (auto source : {AssetDomain::Player, AssetDomain::World})
          progress |= relay(source);
        for (auto domain : {"WORLD", "PLAYER", "AUDIT"})
          progress |= consume(domain);
        warned = false;
      } catch (const std::exception&) {
        if (!warned)
          LOG_INFO("event=asset_delivery_wait shard={}", m_settings.m_shard);
        warned = true;
        m_channel.reset();
        m_routes.clear();
        m_held.clear();
        progress = false;
      }
      if (!progress)
        wake.wait_for(lock, stop, warned ? 250ms : 50ms, [] { return false; });
    }
  }

  Settings m_settings;             // 经启动校验的路由与连接配置。
  std::string m_instance;          // 非空时限定原工具登记的 Worker 身份。
  std::string m_lastOwner;  // Platform 最近调度的持有者，下一轮从其后开始。
  std::set<std::string> m_routes;  // 此信道已经确认的交换机与分片绑定。
  std::unique_ptr<EventChannel> m_channel;  // 仅基础设施线程访问。
  std::map<std::uint64_t, std::string>
      m_held;             // 当前信道等待 Inbox 完成的投递。
  std::jthread m_thread;  // 析构先停止并回收线程，再销毁它访问的连接。
};

}  // namespace

std::unique_ptr<AssetDelivery> StartAssetDelivery(const std::string& instance) {
  const auto* uri = std::getenv("POP_ASSET_AMQP_URI");
  if (!uri || !*uri) return {};
  const auto* world = std::getenv("POP_WORLD");
  const auto shards = Setting("POP_ASSET_PLAYER_SHARDS", 1);
  const auto shard = Setting("POP_ASSET_PLAYER_SHARD", 0);
  if (!world || !*world || std::string_view(world).size() > 96 ||
      std::string_view(world).find_first_not_of(
          "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") !=
          std::string_view::npos ||
      !shards || shard >= shards)
    throw std::invalid_argument("invalid asset delivery routing");
  return std::make_unique<Delivery>(
      Settings{uri, std::string("pop.assets.") + world, shard, shards},
      instance);
}
}  // namespace pop
