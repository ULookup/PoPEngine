// 在账号分片按受限账号标识读取已配置的 Argon2id 校验记录。
#pragma once

#include <mysql.h>

#include <cstdint>
#include <optional>
#include <string>

namespace pop {

// 借用主写连接按主键查询，账号不存在时返回空值。
std::optional<std::string> ReadAccountPassword(MYSQL& db,
                                               std::uint64_t account_id);

}  // namespace pop
