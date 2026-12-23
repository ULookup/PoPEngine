// 初始化账号和角色分片主写连接及其 I/O、事务锁等待时限。
#include "storage/session_mysql.h"

#include <charconv>
#include <cstdlib>
#include <stdexcept>
#include <string>

#include "storage/database_access.h"

namespace pop {
namespace {

// 按数据域读取环境配置，诊断只包含缺失字段名。
std::string Setting(std::string_view prefix, const char* field,
                    const char* fallback = nullptr) {
  const auto name = std::string(prefix) + field;
  const auto* value = std::getenv(name.c_str());
  if (value && *value) return value;
  if (fallback) return fallback;
  throw std::runtime_error("missing " + name);
}

}  // namespace

std::unique_ptr<MYSQL, decltype(&mysql_close)> OpenSessionMysql(
    std::string_view env_prefix) {
  DatabaseAccess::Require();
  const auto port_text = Setting(env_prefix, "PORT", "3306");
  unsigned port = 0;
  const auto* end = port_text.data() + port_text.size();
  const auto parsed = std::from_chars(port_text.data(), end, port);
  if (parsed.ec != std::errc{} || parsed.ptr != end || !port || port > 65535) {
    throw std::invalid_argument("invalid session MySQL port");
  }

  std::unique_ptr<MYSQL, decltype(&mysql_close)> db(mysql_init(nullptr),
                                                    mysql_close);
  constexpr unsigned TIMEOUT_SECONDS = 3;
  if (!db ||
      mysql_options(db.get(), MYSQL_OPT_CONNECT_TIMEOUT, &TIMEOUT_SECONDS) ||
      mysql_options(db.get(), MYSQL_OPT_READ_TIMEOUT, &TIMEOUT_SECONDS) ||
      mysql_options(db.get(), MYSQL_OPT_WRITE_TIMEOUT, &TIMEOUT_SECONDS)) {
    throw std::runtime_error("session MySQL initialization failed");
  }
  const auto ca = Setting(env_prefix, "CA", "");
  if (!ca.empty()) {
    const auto mode = SSL_MODE_VERIFY_IDENTITY;
    if (mysql_options(db.get(), MYSQL_OPT_SSL_MODE, &mode) ||
        mysql_options(db.get(), MYSQL_OPT_SSL_CA, ca.c_str())) {
      throw std::runtime_error("session MySQL TLS configuration failed");
    }
  }
  if (!mysql_real_connect(db.get(), Setting(env_prefix, "HOST").c_str(),
                          Setting(env_prefix, "USER").c_str(),
                          Setting(env_prefix, "PASSWORD").c_str(),
                          Setting(env_prefix, "DATABASE").c_str(), port,
                          nullptr, CLIENT_MULTI_RESULTS) ||
      mysql_autocommit(db.get(), true) ||
      mysql_query(db.get(),
                  "SET SESSION transaction_isolation='READ-COMMITTED',"
                  "innodb_lock_wait_timeout=3,lock_wait_timeout=3") ||
      (Setting(env_prefix, "GROUP_REPLICATION", "0") == "1" &&
       mysql_query(db.get(),
                   "SET SESSION group_replication_consistency="
                   "'BEFORE_AND_AFTER'"))) {
    throw std::runtime_error("session MySQL connection unavailable");
  }
  return db;
}

}  // namespace pop
