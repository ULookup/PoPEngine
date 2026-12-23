// 使用 ODB
// 的有界分片连接池执行带参数的跨表事务过程，不在数据库事务中访问消息队列。
#include "services/assets/repository.h"

#include <openssl/rand.h>

#include <array>
#include <memory>
#include <odb/mysql/connection-factory.hxx>
#include <odb/mysql/database.hxx>
#include <stdexcept>

#include "storage/session_mysql.h"
#include "storage/world_query.h"
#include "tools/cluster/world_store.h"

namespace pop {
namespace {
// 池沿用已配置证书、主写一致性和锁等待上限的数据库连接。
class AssetConnectionPool final : public odb::mysql::connection_pool_factory {
 public:
  // 单域最多八条物理连接，数据库执行线程之外没有调用者等待此池。
  explicit AssetConnectionPool(AssetDomain domain)
      : connection_pool_factory(domain == AssetDomain::PlayerView ? 4 : 8), m_domain(domain) {}

 private:
  // 首次借用在业务线程创建连接，失效连接由 ODB 丢弃并重新建立。
  pooled_connection_ptr create() override {
    auto connection = m_domain == AssetDomain::World
                          ? OpenWorldConnection()
                          : OpenSessionMysql("POP_PLAYER_MYSQL_");
    return pooled_connection_ptr(
        new pooled_connection(*this, connection.release()));
  }
  AssetDomain m_domain;  // 只有该主写域的任务使用本池。
};
}  // namespace

std::string AssetScalar(AssetDomain domain, std::string_view sql,
                        std::initializer_list<std::string_view> params) {
  static odb::mysql::database player(
      "", "", "", "", 0, nullptr, "utf8mb4", 0,
      std::make_unique<AssetConnectionPool>(AssetDomain::Player));
  static odb::mysql::database world(
      "", "", "", "", 0, nullptr, "utf8mb4", 0,
      std::make_unique<AssetConnectionPool>(AssetDomain::World));
  // 高频视图和路由读各自借用主库连接，绝不借用提交财物和伤害的槽位。
  static odb::mysql::database views(
      "", "", "", "", 0, nullptr, "utf8mb4", 0,
      std::make_unique<AssetConnectionPool>(AssetDomain::PlayerView));
  static odb::mysql::database directory(
      "", "", "", "", 0, nullptr, "utf8mb4", 0,
      std::make_unique<AssetConnectionPool>(AssetDomain::Directory));
  static odb::mysql::database combat(
      "", "", "", "", 0, nullptr, "utf8mb4", 0,
      std::make_unique<AssetConnectionPool>(AssetDomain::Combat));
  static odb::mysql::database inbox(
      "", "", "", "", 0, nullptr, "utf8mb4", 0,
      std::make_unique<AssetConnectionPool>(AssetDomain::CombatInbox));
  auto& pool = domain == AssetDomain::CombatInbox  ? inbox
               : domain == AssetDomain::Combat     ? combat
               : domain == AssetDomain::PlayerView ? views
               : domain == AssetDomain::Directory  ? directory
               : domain == AssetDomain::World      ? world
                                                   : player;
  auto connection = pool.connection();
  try {
    return ExecuteWorldScalar(*connection->handle(), sql, params);
  } catch (...) {
    connection->mark_failed();
    throw;
  }
}

std::string NewAssetId() {
  std::array<unsigned char, 16> bytes;
  if (RAND_bytes(bytes.data(), bytes.size()) != 1) {
    throw std::runtime_error("asset identity unavailable");
  }
  constexpr char HEX[] = "0123456789abcdef";
  std::string id;
  id.reserve(32);
  for (const auto byte : bytes) {
    id.push_back(HEX[byte >> 4]);
    id.push_back(HEX[byte & 15]);
  }
  return id;
}
}  // namespace pop
