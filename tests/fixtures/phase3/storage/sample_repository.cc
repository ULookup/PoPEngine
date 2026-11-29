// 组织样例分片的显式 ODB 事务，使持久操作和 Outbox、Inbox 和投影各自原子提交。
#include "tests/fixtures/phase3/storage/sample_repository.h"

#include <mysql.h>

#include <odb/mysql/connection-factory.hxx>
#include <odb/mysql/database.hxx>
#include <odb/mysql/transaction.hxx>
#include <stdexcept>
#include <utility>

#include "tests/fixtures/phase3/storage/tables/sample_counter.h"
#include "tests/fixtures/phase3/storage/tables/sample_inbox.h"
#include "tests/fixtures/phase3/storage/tables/sample_operation.h"
#include "tests/fixtures/phase3/storage/tables/sample_outbox.h"
#include "tests/fixtures/phase3/storage/tables/sample_projection.h"

namespace pop {
namespace {

using Transaction = odb::mysql::transaction;  // 各表借用的同一主写事务。

// 连接池在物理连接创建时安装有界网络超时和 InnoDB 会话级隔离策略。
class ShardConnectionPool final : public odb::mysql::connection_pool_factory {
 public:
  // 限制同时借出的主写连接；所有超时均以秒计。
  explicit ShardConnectionPool(std::size_t connections)
      : connection_pool_factory(connections) {}

 private:
  // 只在 ODB 需要新连接时设置选项，连接验证和归还仍由 ODB 负责。
  pooled_connection_ptr create() override {
    std::unique_ptr<MYSQL, decltype(&mysql_close)> handle(mysql_init(nullptr),
                                                          mysql_close);
    if (!handle) {
      throw std::bad_alloc();
    }
    constexpr unsigned CONNECT_TIMEOUT_SECONDS = 5;
    constexpr unsigned IO_TIMEOUT_SECONDS = 15;
    auto& config = connection_factory::database();
    if (mysql_options(handle.get(), MYSQL_OPT_CONNECT_TIMEOUT,
                      &CONNECT_TIMEOUT_SECONDS) ||
        mysql_options(handle.get(), MYSQL_OPT_READ_TIMEOUT,
                      &IO_TIMEOUT_SECONDS) ||
        mysql_options(handle.get(), MYSQL_OPT_WRITE_TIMEOUT,
                      &IO_TIMEOUT_SECONDS) ||
        mysql_options(handle.get(), MYSQL_SET_CHARSET_NAME, config.charset()) ||
        mysql_options(handle.get(), MYSQL_INIT_COMMAND,
                      "SET SESSION transaction_isolation='READ-COMMITTED',"
                      "innodb_lock_wait_timeout=10,lock_wait_timeout=10")) {
      throw std::runtime_error("invalid MySQL connection options");
    }
    // ODB 根据匹配行数判断对象是否存在，必须保留 CLIENT_FOUND_ROWS。
    if (!mysql_real_connect(handle.get(), config.host(), config.user(),
                            config.password(), config.db(), config.port(),
                            config.socket(),
                            config.client_flags() | CLIENT_FOUND_ROWS)) {
      throw std::runtime_error("MySQL connection error " +
                               std::to_string(mysql_errno(handle.get())));
    }
    return pooled_connection_ptr(
        new pooled_connection(*this, handle.release()));
  }
};

// 独立的表操作成功后提交，异常由事务析构回滚；返回值在释放连接后交付。
template <typename Function, typename... Args>
auto InTransaction(odb::mysql::database& database, Function function,
                   Args&&... args) {
  Transaction transaction(database.begin());
  auto result = function(transaction, std::forward<Args>(args)...);
  transaction.commit();
  return result;
}

}  // namespace

SampleRepository::SampleRepository(const SampleDatabaseConfig& config) {
  if (config.m_connections == 0 || config.m_user.empty() ||
      config.m_database.empty() || config.m_host.empty() ||
      config.m_port == 0 || config.m_port > 65535) {
    throw std::invalid_argument("invalid MySQL shard configuration");
  }
  auto factory = std::make_unique<ShardConnectionPool>(config.m_connections);
  m_database = std::make_unique<odb::mysql::database>(
      config.m_user, config.m_password, config.m_database, config.m_host,
      config.m_port, nullptr, "utf8mb4", 0, std::move(factory));
}

SampleRepository::~SampleRepository() = default;

SampleResult SampleRepository::apply(SampleCommand command,
                                     TimePoint deadline) {
  if (!command.m_operationId || !command.m_aggregateId || !command.m_delta ||
      Clock::now() >= deadline) {
    return {SampleStatus::Rejected, {}};
  }
  bool committing = false;
  try {
    Transaction transaction(m_database->begin());
    auto operation = ReserveSampleOperation(transaction, command);
    if (operation.m_delta != command.m_delta ||
        operation.m_aggregateId != command.m_aggregateId) {
      return {SampleStatus::Rejected, {}};
    }
    if (operation.m_version != 0) {
      return {SampleStatus::Committed, operation.event()};
    }

    auto event = IncrementSampleCounter(transaction, command);
    if (!event) {
      return {SampleStatus::Rejected, {}};
    }
    operation.complete(transaction, *event);
    EnqueueSampleOutbox(transaction, event->m_eventId);
    if (Clock::now() >= deadline) {
      return {SampleStatus::Rejected, {}};  // 提交尚未发起，析构回滚。
    }

    committing = true;
    transaction.commit();
    return {SampleStatus::Committed, *event};
  } catch (const std::exception&) {
    return {committing ? SampleStatus::Unknown : SampleStatus::Unavailable, {}};
  }
}

SampleResult SampleRepository::query(std::uint64_t operation_id) {
  if (!operation_id) {
    return {SampleStatus::Rejected, {}};
  }
  try {
    SampleOperation row{};
    const bool found =
        InTransaction(*m_database, FindSampleOperation, operation_id, row);
    return found ? SampleResult{SampleStatus::Committed, row.event()}
                 : SampleResult{SampleStatus::Missing, {}};
  } catch (const std::exception&) {
    return {SampleStatus::Unavailable, {}};
  }
}

std::optional<OutboxClaim> SampleRepository::claimOutbox(Milliseconds lease) {
  if (lease.count() <= 0) {
    throw std::invalid_argument("expected positive Outbox lease");
  }
  Transaction transaction(m_database->begin());
  const auto claimed = ClaimSampleOutbox(transaction, lease);
  if (!claimed) {
    transaction.commit();
    return std::nullopt;
  }
  SampleOperation row{};
  if (!FindSampleOperation(transaction, claimed->m_eventId, row)) {
    throw std::runtime_error("Outbox event is missing its sample operation");
  }
  transaction.commit();
  return OutboxClaim{.m_event = row.event(),
                     .m_generation = claimed->m_generation,
                     .m_attempt = claimed->m_attempt};
}

bool SampleRepository::markPublished(const OutboxClaim& claim) {
  return InTransaction(*m_database, MarkSampleOutboxPublished, claim);
}

bool SampleRepository::deferOutbox(const OutboxClaim& claim, Milliseconds delay,
                                   bool quarantine) {
  if (delay.count() < 0) {
    throw std::invalid_argument("expected nonnegative Outbox retry delay");
  }
  return InTransaction(*m_database, DeferSampleOutbox, claim, delay,
                       quarantine);
}

bool SampleRepository::replayOutbox(std::uint64_t event_id) {
  return InTransaction(*m_database, ReplaySampleOutbox, event_id);
}

bool SampleRepository::applyInbox(const SampleEvent& event) {
  if (!event.m_eventId || event.m_eventId != event.m_operationId ||
      !event.m_aggregateId || !event.m_version || !event.m_value ||
      !event.m_committedAtMs) {
    throw std::invalid_argument("invalid sample event");
  }
  Transaction transaction(m_database->begin());
  const bool pending = ReserveSampleInbox(transaction, event);
  if (pending) {
    ApplySampleProjection(transaction, event);
    MarkSampleInboxApplied(transaction, event.m_eventId);
  }
  transaction.commit();
  return pending;
}

std::uint64_t SampleRepository::projectionApplications(
    std::uint64_t aggregate_id) {
  return InTransaction(*m_database, ReadProjectionApplications, aggregate_id);
}

std::optional<SampleEvent> SampleRepository::snapshot(
    std::uint64_t aggregate_id) {
  SampleEvent event{};
  if (InTransaction(*m_database, LatestSampleEvent, aggregate_id, event)) {
    return event;
  }
  return std::nullopt;
}

std::vector<SampleEvent> SampleRepository::eventsAfter(
    std::uint64_t aggregate_id, std::uint64_t after_version,
    std::uint64_t through_version, std::size_t limit) {
  return InTransaction(*m_database, ReadSampleEvents, aggregate_id,
                       after_version, through_version, limit);
}

}  // namespace pop
