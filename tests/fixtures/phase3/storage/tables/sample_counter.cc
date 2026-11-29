// 在同一行锁下检查无符号范围，推进 sample_counter 的绝对值与版本。
#include "tests/fixtures/phase3/storage/tables/sample_counter.h"

#include <cstdint>
#include <limits>

#include "tests/fixtures/phase3/storage/mysql_statement.h"

namespace pop {

std::optional<SampleEvent> IncrementSampleCounter(
    odb::mysql::transaction& transaction, const SampleCommand& command) {
  Statement(transaction,
            "INSERT INTO sample_counter(aggregate_id) VALUES(?) "
            "ON DUPLICATE KEY UPDATE aggregate_id=aggregate_id",
            {command.m_aggregateId});
  const auto current =
      Statement(transaction,
                "SELECT value,version,CAST(UNIX_TIMESTAMP(NOW(3))*1000 "
                "AS UNSIGNED) FROM sample_counter WHERE aggregate_id=? "
                "FOR UPDATE",
                {command.m_aggregateId})
          .rows<3>()
          .at(0);
  const auto [value, version, timestamp] = current;
  constexpr auto MAX_VALUE = std::numeric_limits<std::uint64_t>::max();
  if (command.m_delta > MAX_VALUE - value || version == MAX_VALUE) {
    return std::nullopt;
  }
  SampleEvent event{.m_eventId = command.m_operationId,
                    .m_operationId = command.m_operationId,
                    .m_aggregateId = command.m_aggregateId,
                    .m_version = version + 1,
                    .m_value = value + command.m_delta,
                    .m_committedAtMs = timestamp};
  Statement(transaction,
            "UPDATE sample_counter SET value=?,version=? WHERE aggregate_id=?",
            {event.m_value, event.m_version, command.m_aggregateId});
  return event;
}

}  // namespace pop
