// 以服务器认证的账号和选角请求的标识共同匹配唯一目录项。
#include "storage/tables/account_character.h"

#include <array>
#include <memory>
#include <stdexcept>

namespace pop {

bool AccountOwnsCharacter(MYSQL& db, std::uint64_t account_id,
                          std::uint64_t character_id) {
  constexpr char SQL[] =
      "SELECT 1 FROM account_character WHERE account_id=? AND character_id=?";
  std::unique_ptr<MYSQL_STMT, decltype(&mysql_stmt_close)> stmt(
      mysql_stmt_init(&db), mysql_stmt_close);
  std::array<MYSQL_BIND, 2> params{};
  for (auto& param : params) {
    param.buffer_type = MYSQL_TYPE_LONGLONG;
    param.is_unsigned = true;
  }
  params[0].buffer = &account_id;
  params[1].buffer = &character_id;
  if (!stmt || mysql_stmt_prepare(stmt.get(), SQL, sizeof(SQL) - 1) ||
      mysql_stmt_bind_param(stmt.get(), params.data()) ||
      mysql_stmt_execute(stmt.get()) || mysql_stmt_store_result(stmt.get())) {
    throw std::runtime_error("account directory unavailable");
  }
  return mysql_stmt_num_rows(stmt.get()) == 1;
}

}  // namespace pop
