// 在指定事务的物理连接上绑定整数参数，完成后由句柄回收驱动资源。
#include "tests/fixtures/phase3/storage/mysql_statement.h"

#include <odb/mysql/transaction.hxx>
#include <string>

namespace pop {

MYSQL_BIND Statement::BindNumber(const std::uint64_t* value) {
  MYSQL_BIND binding{};
  binding.buffer_type = MYSQL_TYPE_LONGLONG;
  binding.buffer = const_cast<std::uint64_t*>(value);
  binding.is_unsigned = true;
  return binding;
}

Statement::Statement(odb::mysql::transaction& transaction, std::string_view sql,
                     std::initializer_list<std::uint64_t> params)
    : m_handle(mysql_stmt_init(transaction.connection().handle()),
               mysql_stmt_close) {
  if (!m_handle) {
    throw std::runtime_error("mysql_stmt_init failed");
  }
  check(mysql_stmt_prepare(m_handle.get(), sql.data(), sql.size()));
  std::vector<MYSQL_BIND> bindings;
  bindings.reserve(params.size());
  for (const auto& param : params) {
    bindings.push_back(BindNumber(&param));
  }
  if (mysql_stmt_param_count(m_handle.get()) != bindings.size()) {
    throw std::logic_error("incorrect MySQL parameter count");
  }
  if (!bindings.empty()) {
    check(mysql_stmt_bind_param(m_handle.get(), bindings.data()));
  }
  check(mysql_stmt_execute(m_handle.get()));
}

std::uint64_t Statement::affected() const {
  return mysql_stmt_affected_rows(m_handle.get());
}

void Statement::check(int result) const {
  if (result != 0) {
    throw std::runtime_error("MySQL statement error " +
                             std::to_string(mysql_stmt_errno(m_handle.get())));
  }
}

}  // namespace pop
