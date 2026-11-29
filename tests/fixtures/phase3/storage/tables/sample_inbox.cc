// 按稳定事件号串行化 sample_inbox 的消费，并验证重投载荷与第一次一致。
#include "tests/fixtures/phase3/storage/tables/sample_inbox.h"

#include <stdexcept>

#include "tests/fixtures/phase3/storage/mysql_statement.h"

namespace pop {

bool ReserveSampleInbox(odb::mysql::transaction& transaction,
                        const SampleEvent& event) {
  Statement(transaction,
            "INSERT INTO sample_inbox(event_id,aggregate_id,version,value,"
            "committed_at_ms) VALUES(?,?,?,?,?) "
            "ON DUPLICATE KEY UPDATE event_id=event_id",
            {event.m_eventId, event.m_aggregateId, event.m_version,
             event.m_value, event.m_committedAtMs});
  const auto previous =
      Statement(transaction,
                "SELECT aggregate_id,version,value,committed_at_ms,applied "
                "FROM sample_inbox WHERE event_id=?",
                {event.m_eventId})
          .rows<5>()
          .at(0);
  if (previous[0] != event.m_aggregateId || previous[1] != event.m_version ||
      previous[2] != event.m_value || previous[3] != event.m_committedAtMs) {
    throw std::invalid_argument("conflicting event identity");
  }
  return !previous[4];
}

void MarkSampleInboxApplied(odb::mysql::transaction& transaction,
                            std::uint64_t event_id) {
  Statement(transaction, "UPDATE sample_inbox SET applied=1 WHERE event_id=?",
            {event_id});
}

}  // namespace pop
