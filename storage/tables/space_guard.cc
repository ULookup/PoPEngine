// 按主键读取 space_guard 的单场或分页结果，和写过程共用 cluster_owner 投影。

#include "storage/tables/space_guard.h"

#include "storage/world_query.h"

namespace pop {

std::string ReadSpaceOwner(MYSQL& db, SpaceId space_id) {
  return ExecuteWorldScalar(db,
                            "SELECT (SELECT o.result FROM cluster_owner o "
                            "WHERE o.space_id=CAST(? AS UNSIGNED))",
                            {std::to_string(space_id)});
}

std::string ReadSpaceOwnerPage(MYSQL& db, SpaceId after_space) {
  return ExecuteWorldScalar(db,
                            "SELECT JSON_ARRAYAGG(page.result) FROM ("
                            "SELECT o.result FROM cluster_owner o WHERE "
                            "o.space_id>CAST(? AS UNSIGNED) "
                            "ORDER BY o.space_id LIMIT 8) page",
                            {std::to_string(after_space)});
}

}  // namespace pop
