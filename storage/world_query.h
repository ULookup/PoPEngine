// 在调用方持有的 MySQL 世界分片连接上执行单值查询或原有跨表事务过程。

#pragma once

#include <mysql.h>

#include <initializer_list>
#include <string>
#include <string_view>

namespace pop {

// 绑定字符串参数，返回唯一的 JSON 值。SQL NULL 返回文本 null。
std::string ExecuteWorldScalar(MYSQL& db, std::string_view sql,
                               std::initializer_list<std::string_view> params);

// 调用世界分片过程；过程内统一校验守卫、加锁并提交跨表写入。
std::string CallWorldProcedure(MYSQL& db, std::string_view command,
                               std::string_view request);

}  // namespace pop
