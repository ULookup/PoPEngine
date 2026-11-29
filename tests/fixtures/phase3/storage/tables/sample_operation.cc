// 用 ODB 读写单笔 sample_operation，以有界参数化查询读取聚合的事件历史。
#include "tests/fixtures/phase3/storage/tables/sample_operation.h"

#include <initializer_list>
#include <odb/mysql/database.hxx>
#include <odb/mysql/transaction.hxx>
#include <string_view>

#include "sample_operation-odb.hxx"
#include "tests/fixtures/phase3/storage/mysql_statement.h"

namespace pop {
namespace {

// 两种事件历史查询使用同一列序，每行对应一笔已提交操作。
std::vector<SampleEvent> ReadEvents(
    odb::mysql::transaction& transaction, std::string_view sql,
    std::initializer_list<std::uint64_t> params) {
  auto rows = Statement(transaction, sql, params).rows<5>();
  std::vector<SampleEvent> events;
  events.reserve(rows.size());
  for (const auto& [operation, aggregate, version, value, timestamp] : rows) {
    events.push_back({.m_eventId = operation,
                      .m_operationId = operation,
                      .m_aggregateId = aggregate,
                      .m_version = version,
                      .m_value = value,
                      .m_committedAtMs = timestamp});
  }
  return events;
}

}  // namespace

SampleEvent SampleOperation::event() const {
  return {.m_eventId = m_operationId,
          .m_operationId = m_operationId,
          .m_aggregateId = m_aggregateId,
          .m_version = m_version,
          .m_value = m_value,
          .m_committedAtMs = m_committedAtMs};
}

void SampleOperation::complete(odb::mysql::transaction& transaction,
                               const SampleEvent& result) {
  m_value = result.m_value;
  m_version = result.m_version;
  m_committedAtMs = result.m_committedAtMs;
  transaction.database().update(*this);
}

SampleOperation ReserveSampleOperation(odb::mysql::transaction& transaction,
                                       const SampleCommand& command) {
  Statement(transaction,
            "INSERT INTO sample_operation(operation_id,aggregate_id,delta) "
            "VALUES (?,?,?) ON DUPLICATE KEY UPDATE operation_id=operation_id",
            {command.m_operationId, command.m_aggregateId, command.m_delta});
  SampleOperation row{};
  transaction.database().load(command.m_operationId, row);
  return row;
}

bool FindSampleOperation(odb::mysql::transaction& transaction,
                         std::uint64_t operation_id,
                         SampleOperation& operation) {
  return transaction.database().find(operation_id, operation);
}

bool LatestSampleEvent(odb::mysql::transaction& transaction,
                       std::uint64_t aggregate_id, SampleEvent& event) {
  const auto events =
      ReadEvents(transaction,
                 "SELECT operation_id,aggregate_id,version,value,"
                 "committed_at_ms FROM sample_operation "
                 "WHERE aggregate_id=? ORDER BY version DESC LIMIT 1",
                 {aggregate_id});
  if (events.empty()) {
    return false;
  }
  event = events.front();
  return true;
}

std::vector<SampleEvent> ReadSampleEvents(odb::mysql::transaction& transaction,
                                          std::uint64_t aggregate_id,
                                          std::uint64_t after_version,
                                          std::uint64_t through_version,
                                          std::size_t limit) {
  return ReadEvents(transaction,
                    "SELECT operation_id,aggregate_id,version,value,"
                    "committed_at_ms FROM sample_operation "
                    "WHERE aggregate_id=? AND version>? AND version<=? "
                    "ORDER BY version LIMIT ?",
                    {aggregate_id, after_version, through_version, limit});
}

}  // namespace pop
