// 按集群配置连接世界分片主写入口，调用方独占句柄直到本次查询或事务完成。

#pragma once

#include <mysql.h>

#include <memory>

namespace pop {

// 创建已配置主写一致性与有界超时的连接，析构时关闭。
std::unique_ptr<MYSQL, decltype(&mysql_close)> OpenWorldConnection();

}  // namespace pop
