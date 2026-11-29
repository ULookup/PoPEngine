// 仅在短期票据仍有效且摘要首次提交时授予消费成功，依赖主写库的提交回执。
#include "storage/tables/auth_ticket_consumption.h"

#include <mysqld_error.h>

#include <memory>
#include <stdexcept>

namespace pop {

bool RecordTicketConsumption(MYSQL& db,
                             const std::array<unsigned char, 32>& digest,
                             std::uint64_t account_id,
                             std::uint64_t expires_at_unix_ms) {
  constexpr char SQL[] =
      "INSERT INTO "
      "auth_ticket_consumption(digest,account_id,expires_at_unix_ms) "
      "SELECT ?,?,? WHERE ? > UNIX_TIMESTAMP(CURRENT_TIMESTAMP(3))*1000";
  std::unique_ptr<MYSQL_STMT, decltype(&mysql_stmt_close)> stmt(
      mysql_stmt_init(&db), mysql_stmt_close);
  std::array<MYSQL_BIND, 4> params{};
  params[0].buffer_type = MYSQL_TYPE_BLOB;
  params[0].buffer = const_cast<unsigned char*>(digest.data());
  params[0].buffer_length = digest.size();
  for (std::size_t i = 1; i < params.size(); ++i) {
    params[i].buffer_type = MYSQL_TYPE_LONGLONG;
    params[i].is_unsigned = true;
    params[i].buffer = i == 1 ? &account_id : &expires_at_unix_ms;
  }
  if (!stmt || mysql_stmt_prepare(stmt.get(), SQL, sizeof(SQL) - 1) ||
      mysql_stmt_bind_param(stmt.get(), params.data())) {
    throw std::runtime_error("ticket consumption store unavailable");
  }
  if (mysql_stmt_execute(stmt.get())) {
    if (mysql_stmt_errno(stmt.get()) == ER_DUP_ENTRY) return false;
    throw std::runtime_error("ticket consumption result unknown");
  }
  return mysql_stmt_affected_rows(stmt.get()) == 1;
}

}  // namespace pop
