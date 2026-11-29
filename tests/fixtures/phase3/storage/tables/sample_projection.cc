// 读写 sample_projection 的消费次数及基于版本的样例绝对值。
#include "tests/fixtures/phase3/storage/tables/sample_projection.h"

#include "tests/fixtures/phase3/storage/mysql_statement.h"

namespace pop {

void ApplySampleProjection(odb::mysql::transaction& transaction,
                           const SampleEvent& event) {
  Statement(transaction,
            "INSERT INTO sample_projection(aggregate_id) VALUES(?) "
            "ON DUPLICATE KEY UPDATE aggregate_id=aggregate_id",
            {event.m_aggregateId});
  // 绝对值允许乱序；先比较旧版本更新值，再发布版本和实际消费次数。
  Statement(
      transaction,
      "UPDATE sample_projection SET value=IF(version<?,?,value),"
      "version=GREATEST(version,?),applications=applications+1 "
      "WHERE aggregate_id=?",
      {event.m_version, event.m_value, event.m_version, event.m_aggregateId});
}

std::uint64_t ReadProjectionApplications(odb::mysql::transaction& transaction,
                                         std::uint64_t aggregate_id) {
  auto rows = Statement(transaction,
                        "SELECT applications FROM sample_projection "
                        "WHERE aggregate_id=?",
                        {aggregate_id})
                  .rows<1>();
  return rows.empty() ? 0 : rows.front()[0];
}

}  // namespace pop
