// 借用世界分片主写连接，绑定预处理语句参数，读取有界的单行结果。

#include "storage/world_query.h"

#include <array>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <vector>

namespace pop {

std::string ExecuteWorldScalar(MYSQL& db, std::string_view sql,
                               std::initializer_list<std::string_view> params) {
  return ExecuteWorldScalar(db, sql, params, 65536);
}

std::string ExecuteWorldScalar(
    MYSQL& db, std::string_view sql,
    std::initializer_list<std::string_view> params, std::size_t max_bytes) {
  std::unique_ptr<MYSQL_STMT, decltype(&mysql_stmt_close)> stmt(
      mysql_stmt_init(&db), mysql_stmt_close);
  if (!stmt || mysql_stmt_prepare(stmt.get(), sql.data(), sql.size())) {
    throw std::runtime_error("world schema unavailable");
  }
  if (mysql_stmt_param_count(stmt.get()) != params.size()) {
    throw std::logic_error("world statement parameter count mismatch");
  }
  std::vector<MYSQL_BIND> bindings;
  bindings.reserve(params.size());
  for (auto param : params) {
    MYSQL_BIND binding{};
    binding.buffer_type = MYSQL_TYPE_STRING;
    binding.buffer = const_cast<char*>(param.data());
    binding.buffer_length = param.size();
    bindings.push_back(binding);
  }
  if (mysql_stmt_bind_param(stmt.get(), bindings.data()) ||
      mysql_stmt_execute(stmt.get())) {
    if (mysql_stmt_errno(stmt.get()) == 1644) {
      throw std::runtime_error(mysql_stmt_error(stmt.get()));
    }
    throw std::runtime_error("world command result unknown; MySQL error " +
                             std::to_string(mysql_stmt_errno(stmt.get())));
  }
  std::array<char, 65536> value{};
  unsigned long length = 0;
  bool is_null = false;
  MYSQL_BIND result{};
  result.buffer_type = MYSQL_TYPE_STRING;
  result.buffer = value.data();
  result.buffer_length = value.size();
  result.length = &length;
  result.is_null = &is_null;
  if (mysql_stmt_field_count(stmt.get()) != 1 ||
      mysql_stmt_bind_result(stmt.get(), &result)) {
    throw std::runtime_error("world result unavailable; query original ID");
  }
  const int fetched = mysql_stmt_fetch(stmt.get());
  if (length > max_bytes)
    throw std::length_error("world result exceeds configured limit");
  if (fetched == MYSQL_DATA_TRUNCATED && length > value.size()) {
    // 同一预处理语句仍持有当前结果行，无需重跑恢复事务或分页拼接不同快照。
    std::string full(length, '\0');
    result.buffer = full.data();
    result.buffer_length = length;
    if (mysql_stmt_fetch_column(stmt.get(), &result, 0, 0) || is_null ||
        length != full.size()) {
      throw std::runtime_error("world recovery result incomplete");
    }
    return full;
  }
  if (fetched || length > value.size())
    throw std::runtime_error("world result unavailable; query original ID");
  return is_null ? "null" : std::string(value.data(), length);
}

std::string CallWorldProcedure(MYSQL& db, std::string_view command,
                               std::string_view request) {
  return ExecuteWorldScalar(db, "CALL pop_cluster_command(?,?)",
                            {command, request});
}

}  // namespace pop
