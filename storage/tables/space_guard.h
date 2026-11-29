// space_guard 保存 Space 的生效归属、交接指针和检查点，读结果沿用集群 JSON
// 契约。

#pragma once

#include <mysql.h>

#include <string>

#include "engine/core/types.h"

namespace pop {

// 从主写入口读取一个 Space 已生效的承载代次和最近成功检查点，缺失返回 null。
std::string ReadSpaceOwner(MYSQL& db, SpaceId space_id);

// 读取游标之后至多八个 Space 的同一份归属投影，供定期保存检查点的协调器使用。
std::string ReadSpaceOwnerPage(MYSQL& db, SpaceId after_space);

}  // namespace pop
