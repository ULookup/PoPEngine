// 封装样例表使用的 MySQL 整数预处理语句，只借用调用方的 ODB 事务连接。
#pragma once

#include <mysql.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace odb::mysql {
class transaction;
}

namespace pop {

// 在同一事务连接上执行 SQL，并按查询声明的列数读取无符号整数行。
class Statement {
 public:
  // 在 transaction 的物理连接上准备语句并绑定本次调用的全部参数。
  Statement(odb::mysql::transaction& transaction, std::string_view sql,
            std::initializer_list<std::uint64_t> params);

  // 返回写语句的影响行数，供调用方判断带条件的写入是否生效。
  std::uint64_t affected() const;

  // 读取固定列数的无符号整数。SQL 自身限制结果行数。
  template <std::size_t Columns>
  std::vector<std::array<std::uint64_t, Columns>> rows() {
    if (mysql_stmt_field_count(m_handle.get()) != Columns) {
      throw std::logic_error("incorrect MySQL column count");
    }
    std::array<std::uint64_t, Columns> row{};
    std::array<MYSQL_BIND, Columns> bindings{};
    for (std::size_t i = 0; i < Columns; ++i) {
      bindings[i] = BindNumber(&row[i]);
    }
    check(mysql_stmt_bind_result(m_handle.get(), bindings.data()));
    std::vector<std::array<std::uint64_t, Columns>> result;
    int status;
    while ((status = mysql_stmt_fetch(m_handle.get())) != MYSQL_NO_DATA) {
      check(status);
      result.push_back(row);
    }
    return result;
  }

 private:
  // 为读写语句固定 BIGINT UNSIGNED 绑定类型，指针在执行期间保持有效。
  static MYSQL_BIND BindNumber(const std::uint64_t* value);
  // 只在异常中附驱动错误码，避免写出连接凭据与业务参数。
  void check(int result) const;

  // 析构时释放本语句，事务与连接仍由仓储持有。
  std::unique_ptr<MYSQL_STMT, decltype(&mysql_stmt_close)> m_handle;
};

}  // namespace pop
