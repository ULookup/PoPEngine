// 联合守卫指针读取 space_release 决定，供运行中的单场切换与检查点后恢复使用。

#include "storage/tables/space_release.h"

#include "storage/world_query.h"

namespace pop {

std::string ReadActiveSpaceRelease(MYSQL& db, SpaceId space_id) {
  return ExecuteWorldScalar(
      db,
      "SELECT (SELECT r.result FROM cluster_release r JOIN space_guard s "
      "ON s.active_release=r.release_id WHERE s.space_id=CAST(? AS UNSIGNED))",
      {std::to_string(space_id)});
}

}  // namespace pop
