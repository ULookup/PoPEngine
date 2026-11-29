// 为账号和角色数据域打开有截止时间的 MySQL 主写连接。调用方持有物理连接。
#pragma once

#include <mysql.h>

#include <memory>
#include <string_view>

namespace pop {

// 从指定前缀的 HOST、PORT、USER、PASSWORD、DATABASE 读取连接配置。
// 配置 CA 时校验主机身份。仅在数据执行线程调用，失败不输出凭据。
std::unique_ptr<MYSQL, decltype(&mysql_close)> OpenSessionMysql(
    std::string_view env_prefix);

}  // namespace pop
