// 将账号标识作为 MySQL 预处理参数，密码校验记录只在有界缓冲区内读取。
#include "storage/tables/account.h"

#include <array>
#include <memory>
#include <stdexcept>

namespace pop {

std::optional<std::string> ReadAccountPassword(MYSQL& db,
                                               std::uint64_t account_id) {
  std::unique_ptr<MYSQL_STMT, decltype(&mysql_stmt_close)> stmt(
      mysql_stmt_init(&db), mysql_stmt_close);
  constexpr char SQL[] = "SELECT password_hash FROM account WHERE account_id=?";
  MYSQL_BIND param{};
  param.buffer_type = MYSQL_TYPE_LONGLONG;
  param.is_unsigned = true;
  param.buffer = &account_id;
  if (!stmt || mysql_stmt_prepare(stmt.get(), SQL, sizeof(SQL) - 1) ||
      mysql_stmt_bind_param(stmt.get(), &param) ||
      mysql_stmt_execute(stmt.get())) {
    throw std::runtime_error("account lookup unavailable");
  }

  std::array<char, 255> buffer{};
  unsigned long length = 0;
  MYSQL_BIND result{};
  result.buffer_type = MYSQL_TYPE_STRING;
  result.buffer = buffer.data();
  result.buffer_length = buffer.size();
  result.length = &length;
  if (mysql_stmt_bind_result(stmt.get(), &result)) {
    throw std::runtime_error("account result unavailable");
  }
  const int status = mysql_stmt_fetch(stmt.get());
  if (status == MYSQL_NO_DATA) return std::nullopt;
  if (status != 0 || length > buffer.size()) {
    throw std::runtime_error("invalid account record");
  }
  return std::string(buffer.data(), length);
}

}  // namespace pop
