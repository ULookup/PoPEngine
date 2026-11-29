// space_release 保存幂等规则发布决定，当前生效的决定由所属 Space 守卫指向。

#pragma once

#include <mysql.h>

#include <string>

#include "engine/core/types.h"

namespace pop {

// 查询受守卫引用的决定序号、规则、配置和包名；尚无决定的 Space 返回 JSON null。
std::string ReadActiveSpaceRelease(MYSQL& db, SpaceId space_id);

}  // namespace pop
