// 在基础设施线程驱动单个 AMQP 信道；数据库事务和缓存访问均在回调结束后执行。
#include "tests/fixtures/phase3/messaging/sample_messaging.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include "sample_event.pb.h"
#include "storage/amqp/channel.h"

namespace pop {
namespace {

using namespace std::chrono_literals;

constexpr char EVENT_TYPE[] = "counter.changed";
constexpr char SOURCE_DOMAIN[] = "sample";
constexpr uint32_t SCHEMA_VERSION = 1;
constexpr size_t MAX_EVENT_BYTES = 1024;

// 将相同 Outbox 行在不同认领代次下编码为同一个业务事件。
std::string EncodeEvent(const SampleEvent& event) {
  sample::CounterEvent wire;
  wire.set_event_type(EVENT_TYPE);
  wire.set_source_domain(SOURCE_DOMAIN);
  wire.set_payload_schema_id(SCHEMA_VERSION);
  wire.set_event_id(event.m_eventId);
  wire.set_operation_id(event.m_operationId);
  wire.set_aggregate_id(event.m_aggregateId);
  wire.set_aggregate_version(event.m_version);
  wire.set_value(event.m_value);
  wire.set_committed_at_ms(event.m_committedAtMs);
  return wire.SerializeAsString();
}

// 仅接受本样例域已支持的信封和绝对计数载荷。
std::optional<SampleEvent> DecodeEvent(const EventDelivery& delivery) {
  sample::CounterEvent wire;
  if (delivery.m_oversize || !wire.ParseFromString(delivery.m_body) ||
      wire.event_type() != EVENT_TYPE ||
      wire.source_domain() != SOURCE_DOMAIN ||
      wire.payload_schema_id() != SCHEMA_VERSION || !wire.event_id() ||
      wire.event_id() != wire.operation_id() || !wire.aggregate_id() ||
      !wire.aggregate_version() || !wire.committed_at_ms() || !wire.value()) {
    return std::nullopt;
  }
  return SampleEvent{.m_eventId = wire.event_id(),
                     .m_operationId = wire.operation_id(),
                     .m_aggregateId = wire.aggregate_id(),
                     .m_version = wire.aggregate_version(),
                     .m_value = wire.value(),
                     .m_committedAtMs = wire.committed_at_ms()};
}

// 限制每次退避的等待时间，并用抖动分散多个 Relay 的恢复流量。
std::chrono::milliseconds RetryDelay(uint64_t attempt) {
  const int ceiling = 25 << std::min<uint64_t>(attempt, 5);
  thread_local std::mt19937 random(std::random_device{}());
  return std::chrono::milliseconds(
      std::uniform_int_distribution<int>(ceiling / 2, ceiling)(random));
}

}  // namespace

SampleMessaging::SampleMessaging(BrokerSettings settings)
    : m_settings(std::move(settings)) {
  if (m_settings.m_uri.empty() || m_settings.m_exchange.empty() ||
      m_settings.m_exchange.size() > 255 || m_settings.m_queue.empty() ||
      m_settings.m_queue.size() > 244 || m_settings.m_routingKey.empty() ||
      m_settings.m_routingKey.size() > 255 || m_settings.m_timeout <= 0ms ||
      m_settings.m_timeout > 60s || !m_settings.m_maxAttempts ||
      m_settings.m_maxAttempts > std::numeric_limits<int32_t>::max()) {
    throw std::invalid_argument("invalid AMQP sample settings");
  }
}

SampleMessaging::~SampleMessaging() = default;

EventChannel& SampleMessaging::session() {
  if (m_inProjection) throw std::logic_error("AMQP projection reentered");
  if (!m_session || m_session->broken()) {
    m_session = std::make_unique<EventChannel>(
        m_settings.m_uri, m_settings.m_timeout, MAX_EVENT_BYTES);
  }
  return *m_session;
}

void SampleMessaging::declareTopology() {
  session().declare(m_settings.m_exchange, m_settings.m_queue,
                    m_settings.m_routingKey, m_settings.m_maxAttempts);
}

bool SampleMessaging::publish(const SampleEvent& event) {
  try {
    return session().publish(m_settings.m_exchange, m_settings.m_routingKey,
                             std::to_string(event.m_eventId), EVENT_TYPE,
                             "application/x-protobuf", EncodeEvent(event));
  } catch (const std::runtime_error&) {
    return false;
  }
}

RelayResult SampleMessaging::relayOne(SampleRepository& repository) {
  if (m_inProjection) throw std::logic_error("AMQP projection reentered");
  const auto claim = repository.claimOutbox(3 * m_settings.m_timeout + 1s);
  if (!claim) return RelayResult::Idle;

  if (publish(claim->m_event)) {
    return repository.markPublished(*claim) ? RelayResult::Published
                                            : RelayResult::Stale;
  }

  const bool quarantine = claim->m_attempt >= m_settings.m_maxAttempts;
  if (!repository.deferOutbox(*claim, RetryDelay(claim->m_attempt),
                              quarantine)) {
    return RelayResult::Stale;
  }
  return quarantine ? RelayResult::Quarantined : RelayResult::Deferred;
}

ConsumeResult SampleMessaging::consumeOne(
    SampleRepository& repository,
    const std::function<void(const SampleEvent&)>& project) {
  return consume(repository, project, false);
}

ConsumeResult SampleMessaging::replayOne(
    SampleRepository& repository,
    const std::function<void(const SampleEvent&)>& project) {
  return consume(repository, project, true);
}

ConsumeResult SampleMessaging::consume(
    SampleRepository& repository,
    const std::function<void(const SampleEvent&)>& project, bool replay) {
  auto& broker = session();
  const auto delivery = broker.get(replay ? m_settings.m_queue + ".quarantine"
                                          : m_settings.m_queue);
  if (!delivery.m_tag) return ConsumeResult::Empty;

  auto event = DecodeEvent(delivery);
  if (!event) {
    broker.settle(delivery.m_tag, false, replay);
    return ConsumeResult::Quarantined;
  }

  bool applied = false;
  try {
    applied = repository.applyInbox(*event);
    if (project) {
      m_inProjection = true;
      project(*event);
      m_inProjection = false;
    }
  } catch (...) {
    m_inProjection = false;
    const bool terminal =
        replay || delivery.m_failures >= m_settings.m_maxAttempts - 1;
    if (!terminal) std::this_thread::sleep_for(RetryDelay(delivery.m_failures));
    broker.settle(delivery.m_tag, false, replay || !terminal);
    return terminal ? ConsumeResult::Quarantined : ConsumeResult::Deferred;
  }

  broker.settle(delivery.m_tag, true, false);
  return applied ? ConsumeResult::Applied : ConsumeResult::Duplicate;
}

}  // namespace pop
