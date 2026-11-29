// space_transfer 保存交接两端、代次、隔离证据和恢复包，供未知结果查询与重试。

#pragma once

#include <mysql.h>

#include <string>
#include <string_view>

namespace pop {

// 用原交接号读取权威阶段、截断 Tick 与恢复包；未知号返回 JSON null。
std::string ReadSpaceTransfer(MYSQL& db, std::string_view transfer_id);

}  // namespace pop
