// 在账号库以摘要唯一约束为登录票据提供持久的单次消费证明。
#pragma once

#include <mysql.h>

#include <array>
#include <cstdint>

namespace pop {

// 在独占、自动提交的主写连接上登记票据；过期或重复返回 false。
// 驱动失败包括提交结果未知，调用方须拒绝授予身份。
bool RecordTicketConsumption(MYSQL& db,
                             const std::array<unsigned char, 32>& digest,
                             std::uint64_t account_id,
                             std::uint64_t expires_at_unix_ms);

}  // namespace pop
