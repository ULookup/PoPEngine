// 供 Player 在账号目录中核对所选角色的所属账号。
#pragma once

#include <mysql.h>

#include <cstdint>

namespace pop {

// 通过主写连接检查不可从客户端推断的账号与角色对应关系。
bool AccountOwnsCharacter(MYSQL& db, std::uint64_t account_id,
                          std::uint64_t character_id);

}  // namespace pop
