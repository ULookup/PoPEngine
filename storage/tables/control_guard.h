// control_guard 管理世界分片唯一持有者与控制任期。调用方先取得 etcd 候选资格。

#pragma once

#include <mysql.h>

#include <string_view>

#include "engine/core/types.h"

namespace pop {

// 以候选键的创建修订和实例身份申请或续订租约，返回主写事务确认的非零任期。
Id AcquireControlTerm(MYSQL& db, std::string_view holder,
                      Id candidate_revision);

}  // namespace pop
