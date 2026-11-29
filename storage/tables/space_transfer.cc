// 按 transfer_id 读取 space_transfer 的持久结果，主库读不依赖原协调器租约。

#include "storage/tables/space_transfer.h"

#include "storage/world_query.h"

namespace pop {

std::string ReadSpaceTransfer(MYSQL& db, std::string_view transfer_id) {
  return ExecuteWorldScalar(
      db,
      "SELECT (SELECT t.result FROM cluster_transfer t WHERE t.transfer_id=?)",
      {transfer_id});
}

}  // namespace pop
