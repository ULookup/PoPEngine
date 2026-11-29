// 在主写事务中维护 sample_outbox
// 的到期时间与隔离代次，向事务调用方返回认领结果。
#include "tests/fixtures/phase3/storage/tables/sample_outbox.h"

#include "tests/fixtures/phase3/storage/mysql_statement.h"

namespace pop {

void EnqueueSampleOutbox(odb::mysql::transaction& transaction,
                         std::uint64_t event_id) {
  Statement(transaction,
            "INSERT INTO sample_outbox(event_id,available_at) "
            "VALUES(?,UTC_TIMESTAMP(3))",
            {event_id});
}

std::optional<SampleOutboxLease> ClaimSampleOutbox(
    odb::mysql::transaction& transaction, Milliseconds lease) {
  auto rows = Statement(transaction,
                        "SELECT event_id,generation,attempt FROM sample_outbox "
                        "WHERE state=0 AND available_at<=UTC_TIMESTAMP(3) "
                        "ORDER BY available_at,event_id LIMIT 1 "
                        "FOR UPDATE SKIP LOCKED",
                        {})
                  .rows<3>();
  if (rows.empty()) {
    return std::nullopt;
  }
  const auto& [id, generation, attempt] = rows.front();
  Statement(
      transaction,
      "UPDATE sample_outbox SET generation=generation+1,attempt=attempt+1,"
      "available_at=TIMESTAMPADD(MICROSECOND,?*1000,UTC_TIMESTAMP(3)) "
      "WHERE event_id=?",
      {static_cast<std::uint64_t>(lease.count()), id});
  return SampleOutboxLease{.m_eventId = id,
                           .m_generation = generation + 1,
                           .m_attempt = attempt + 1};
}

bool MarkSampleOutboxPublished(odb::mysql::transaction& transaction,
                               const OutboxClaim& claim) {
  auto affected = Statement(transaction,
                            "UPDATE sample_outbox SET state=1 WHERE event_id=? "
                            "AND generation=? AND state=0 AND "
                            "available_at>UTC_TIMESTAMP(3)",
                            {claim.m_event.m_eventId, claim.m_generation})
                      .affected();
  return affected == 1;
}

bool DeferSampleOutbox(odb::mysql::transaction& transaction,
                       const OutboxClaim& claim, Milliseconds delay,
                       bool quarantine) {
  auto affected =
      Statement(
          transaction,
          "UPDATE sample_outbox SET state=?,generation=generation+1,"
          "available_at=TIMESTAMPADD(MICROSECOND,?*1000,UTC_TIMESTAMP(3)) "
          "WHERE event_id=? AND generation=? AND state=0 AND "
          "available_at>UTC_TIMESTAMP(3)",
          {quarantine ? 2u : 0u, static_cast<std::uint64_t>(delay.count()),
           claim.m_event.m_eventId, claim.m_generation})
          .affected();
  return affected == 1;
}

bool ReplaySampleOutbox(odb::mysql::transaction& transaction,
                        std::uint64_t event_id) {
  auto affected = Statement(transaction,
                            "UPDATE sample_outbox SET state=0,attempt=0,"
                            "available_at=UTC_TIMESTAMP(3) "
                            "WHERE event_id=? AND state=2",
                            {event_id})
                      .affected();
  return affected == 1;
}

}  // namespace pop
