// 校验账号后签发短期票据；原子领取后以账号库唯一记录阻止切主重放。
#include "services/auth/auth_backend.h"

#include <sw/redis++/redis++.h>

#include <array>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <stdexcept>

#include "services/auth/credentials.h"
#include "storage/session_mysql.h"
#include "storage/tables/account.h"
#include "storage/tables/auth_ticket_consumption.h"

namespace pop {
namespace {

// 票据生命周期，以签发时采样的 UTC Unix 毫秒记录绝对截止时间。
constexpr auto TICKET_LIFETIME = std::chrono::seconds(60);
// 一个 Redis 主节点原子地返回并删除票据，丢失该结果时客户端重新认证。
constexpr char CONSUME[] =
    "local v=redis.call('GET',KEYS[1]); "
    "if v then redis.call('DEL',KEYS[1]); end; return v";

// 读取认证进程配置，错误仅报告字段名。
std::string Env(const char* name, const char* fallback = nullptr) {
  const auto* value = std::getenv(name);
  if (value && *value) return value;
  if (fallback) return fallback;
  throw std::runtime_error(std::string("missing ") + name);
}

// 将十进制数解释为完整的非零无符号数，损坏的存储记录使认证失败。
std::uint64_t Number(std::string_view text) {
  std::uint64_t value = 0;
  const auto* end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value);
  if (parsed.ec != std::errc{} || parsed.ptr != end || !value) {
    throw std::runtime_error("invalid authentication store field");
  }
  return value;
}

// 网络票据与摘要键各自按固定长度编码，二进制原文不会包含在 Redis 键内。
std::string Hex(const std::array<unsigned char, 32>& value) {
  constexpr char DIGITS[] = "0123456789abcdef";
  std::string encoded(value.size() * 2, '0');
  for (std::size_t i = 0; i < value.size(); ++i) {
    encoded[i * 2] = DIGITS[value[i] >> 4];
    encoded[i * 2 + 1] = DIGITS[value[i] & 15];
  }
  return encoded;
}

// 消费只接受签发时采用的规范十六进制表示。
std::optional<LoginTicket> Decode(std::string_view encoded) {
  LoginTicket ticket;
  constexpr std::string_view DIGITS = "0123456789abcdef";
  if (encoded.size() != ticket.size() * 2) return std::nullopt;
  for (std::size_t i = 0; i < ticket.size(); ++i) {
    const auto hi = DIGITS.find(encoded[2 * i]);
    const auto lo = DIGITS.find(encoded[2 * i + 1]);
    if (hi == DIGITS.npos || lo == DIGITS.npos) return std::nullopt;
    ticket[i] = static_cast<unsigned char>((hi << 4) | lo);
  }
  return ticket;
}

// 使用有界的连接和读写等待时间连接认证地域的 Redis Cluster 主节点。
sw::redis::ConnectionOptions RedisOptions() {
  sw::redis::ConnectionOptions options;
  options.host = Env("POP_AUTH_REDIS_HOST");
  const auto port = Number(Env("POP_AUTH_REDIS_PORT", "6379"));
  if (port > 65535) throw std::runtime_error("invalid auth Redis port");
  options.port = static_cast<int>(port);
  options.user = Env("POP_AUTH_REDIS_USER", "default");
  options.password = Env("POP_AUTH_REDIS_PASSWORD", "");
  options.connect_timeout = std::chrono::seconds(2);
  options.socket_timeout = std::chrono::seconds(2);
  return options;
}

}  // namespace

struct AuthBackend::Store {
  // 启动只读取配置，Redis 暂停期间仍可提供 Platform 的其他端点。
  Store()
      : m_prefix("pop:auth:" + Env("POP_AUTH_REGION", "default") + ":"),
        m_options(RedisOptions()) {}

  // 第一次访问在有界工作线程拉取槽位。初始化失败后后续请求可重试。
  sw::redis::RedisCluster& redis() {
    std::call_once(m_init, [this] {
      sw::redis::ConnectionPoolOptions pool;
      pool.size = 4;
      pool.wait_timeout = std::chrono::seconds(2);
      m_redis = std::make_unique<sw::redis::RedisCluster>(m_options, pool);
    });
    return *m_redis;
  }

  std::string m_prefix;                    // 当前认证地域的票据键前缀。
  sw::redis::ConnectionOptions m_options;  // 已校验的主节点连接设置。
  std::once_flag m_init;                   // 串行化第一次成功的槽位发现。
  std::unique_ptr<sw::redis::RedisCluster> m_redis;  // 可跨认证工作线程借用。
};

AuthBackend::AuthBackend() : m_store(std::make_unique<Store>()) {}
AuthBackend::~AuthBackend() = default;

std::optional<std::string> AuthBackend::issue(std::uint64_t account_id,
                                              std::string_view password) {
  if (!account_id || password.empty() || password.size() > 1024) {
    return std::nullopt;
  }
  std::optional<std::string> hash;
  {
    auto db = OpenSessionMysql("POP_AUTH_MYSQL_");
    hash = ReadAccountPassword(*db, account_id);
  }
  if (!hash || !VerifyAccountPassword(*hash, password)) return std::nullopt;

  const auto ticket = GenerateLoginTicket();
  const auto key = m_store->m_prefix + Hex(DigestLoginTicket(ticket));
  const auto expires = std::chrono::duration_cast<std::chrono::milliseconds>(
      (std::chrono::system_clock::now() + TICKET_LIFETIME).time_since_epoch());
  const auto value =
      std::to_string(account_id) + "/" + std::to_string(expires.count());
  if (!m_store->redis().set(key, value, TICKET_LIFETIME,
                            sw::redis::UpdateType::NOT_EXIST)) {
    throw std::runtime_error("ticket issue unavailable");
  }
  return Hex(ticket);
}

std::optional<std::uint64_t> AuthBackend::consume(std::string_view hex_ticket) {
  const auto ticket = Decode(hex_ticket);
  if (!ticket) return std::nullopt;
  const auto digest = DigestLoginTicket(*ticket);
  const auto key = m_store->m_prefix + Hex(digest);
  const auto value =
      m_store->redis().eval<sw::redis::OptionalString>(CONSUME, {key}, {});
  if (!value) return std::nullopt;

  const std::string_view fields(*value);
  const auto split = fields.find('/');
  if (split == fields.npos) throw std::runtime_error("invalid ticket record");
  const auto account = Number(fields.substr(0, split));
  const auto expires = Number(fields.substr(split + 1));
  auto db = OpenSessionMysql("POP_AUTH_MYSQL_");
  if (!RecordTicketConsumption(*db, digest, account, expires))
    return std::nullopt;
  return account;
}

}  // namespace pop
