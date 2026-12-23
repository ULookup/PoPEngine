// 为集群管理任务建立 MySQL 主写连接，在 Worker 改变状态前核对持久授权。

#include "tools/cluster/world_store.h"

#include <array>
#include <cstdlib>
#include <memory>
#include <stdexcept>

#include "storage/database_access.h"
#include "storage/world_query.h"
#include "tools/cluster/activation_guard.h"
#include "tools/cluster/store.h"

namespace pop {

std::string ClusterEnv(const char* name, const char* fallback) {
  const char* value = std::getenv(name);
  if (value && *value) return value;
  if (fallback) return fallback;
  throw std::runtime_error(std::string("missing ") + name);
}

std::unique_ptr<MYSQL, decltype(&mysql_close)> OpenWorldConnection() {
  DatabaseAccess::Require();
  std::unique_ptr<MYSQL, decltype(&mysql_close)> db(mysql_init(nullptr),
                                                    mysql_close);
  constexpr unsigned IO_TIMEOUT_SECONDS = 7;
  if (!db ||
      mysql_options(db.get(), MYSQL_OPT_CONNECT_TIMEOUT, &IO_TIMEOUT_SECONDS) ||
      mysql_options(db.get(), MYSQL_OPT_READ_TIMEOUT, &IO_TIMEOUT_SECONDS) ||
      mysql_options(db.get(), MYSQL_OPT_WRITE_TIMEOUT, &IO_TIMEOUT_SECONDS)) {
    throw std::runtime_error("MySQL initialization failed");
  }
  const auto ca = ClusterEnv("POP_DB_CA", "");
  if (!ca.empty()) {
    const auto mode = SSL_MODE_VERIFY_IDENTITY;
    if (mysql_options(db.get(), MYSQL_OPT_SSL_MODE, &mode) ||
        mysql_options(db.get(), MYSQL_OPT_SSL_CA, ca.c_str())) {
      throw std::runtime_error("invalid MySQL TLS settings");
    }
  }
  if (!mysql_real_connect(db.get(), ClusterEnv("POP_DB_HOST", "mysql").c_str(),
                          ClusterEnv("POP_DB_USER", "pop").c_str(),
                          ClusterEnv("POP_DB_PASSWORD").c_str(),
                          ClusterEnv("POP_DB_NAME", "pop_world").c_str(),
                          std::stoul(ClusterEnv("POP_DB_PORT", "3306")),
                          nullptr, CLIENT_MULTI_RESULTS)) {
    throw std::runtime_error("MySQL connect error " +
                             std::to_string(mysql_errno(db.get())));
  }
  if (mysql_query(db.get(),
                  "SET SESSION transaction_isolation='READ-COMMITTED',"
                  "innodb_lock_wait_timeout=5,lock_wait_timeout=5") ||
      (ClusterEnv("POP_DB_GROUP_REPLICATION", "0") == "1" &&
       mysql_query(db.get(),
                   "SET SESSION group_replication_consistency="
                   "'BEFORE_AND_AFTER'"))) {
    throw std::runtime_error("world consistency settings unavailable");
  }
  return db;
}

namespace {

// 只在节点的管理线程查询主写库。实例和操作身份与目录使用同一受限字符集。
void CheckWorkerCommand(std::string_view check, SpaceId space,
                        const std::string& instance, Id epoch,
                        const std::string& operation) {
  if (instance.size() != 36 ||
      instance.find_first_not_of("0123456789abcdef-") != std::string::npos) {
    throw std::runtime_error("invalid worker instance");
  }
  constexpr std::string_view OPERATION_CHARS =
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-";
  if (check != "check_activation" &&
      (operation.empty() || operation.size() > 96 ||
       operation.find_first_not_of(OPERATION_CHARS) != std::string::npos)) {
    throw std::runtime_error("invalid transfer identity");
  }
  const auto request = "{\"space\":" + std::to_string(space) +
                       ",\"epoch\":" + std::to_string(epoch) +
                       ",\"instance\":\"" + instance + "\",\"transfer_id\":\"" +
                       operation + "\"}";
  auto db = OpenWorldConnection();
  if (CallWorldProcedure(*db, check, request) != "1") {
    throw std::runtime_error("durable owner rejected " + std::string(check));
  }
}

}  // namespace

std::unique_lock<std::mutex> LockAvatarBinding(Id character) {
  static std::array<std::mutex, 128> locks;
  return std::unique_lock(locks[character % locks.size()]);
}

void CheckActivation(SpaceId space, const std::string& instance, Id epoch) {
  CheckWorkerCommand("check_activation", space, instance, epoch, "");
}

void CheckFreeze(SpaceId space, const std::string& instance, Id epoch,
                 const std::string& operation) {
  CheckWorkerCommand("check_freeze", space, instance, epoch, operation);
}

void CheckResume(SpaceId space, const std::string& instance, Id epoch,
                 const std::string& operation) {
  CheckWorkerCommand("check_resume", space, instance, epoch, operation);
}

}  // namespace pop
