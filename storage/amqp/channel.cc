// 以同一信道上的返回帧、ACK 和截止时间界定确认结果，供角色资产和隔离样例共用。
#include "storage/amqp/channel.h"

#include <amqpcpp.h>
#include <amqpcpp/libev.h>
#include <ev.h>

#include <stdexcept>
#include <utility>

namespace pop {
namespace {
// 创建线程私有的事件循环，失败时阻止建立 AMQP 会话。
struct ev_loop* CreateLoop() {
  auto* loop = ev_loop_new(EVFLAG_AUTO);
  if (!loop) throw std::runtime_error("AMQP event loop allocation failed");
  return loop;
}

// 连接错误标记由同一事件循环读写，向同步调用方报告失败。
class BrokerHandler final : public AMQP::LibEvHandler {
 public:
  // 将 TCP 和心跳事件注册到当前线程的 libev 循环。
  explicit BrokerHandler(struct ev_loop* loop) : LibEvHandler(loop) {}
  // 连接、认证或协议握手失败后不再复用信道。
  void onError(AMQP::TcpConnection*, const char*) override { m_broken = true; }
  // TCP 丢失时未确认的发布和投递均由持久路径重试。
  void onLost(AMQP::TcpConnection*) override { m_broken = true; }

  bool m_broken = false;  // 当前会话已失败或超过等待预算。
};

}  // namespace
// 一个专用信道最多保留一个未确认发布，basic.return 与随后的 ACK
// 属于同一次发布。
class EventChannel::Session {
 public:
  // 启用确认模式，从连接、握手到信道就绪受同一等待预算限制。
  Session(const std::string& uri, std::chrono::milliseconds timeout,
          std::size_t max_body)
      : m_timeout(timeout),
        m_maxBody(max_body),
        m_loop(CreateLoop(), ev_loop_destroy),
        m_handler(m_loop.get()),
        m_connection(&m_handler, AMQP::Address(uri)),
        m_channel(&m_connection) {
    m_channel.onError([this](const char*) { m_handler.m_broken = true; });
    m_channel.recall().onBegin(
        [this](int16_t, const std::string&) { m_returned = true; });
    m_channel.confirmSelect()
        .onAck([this](uint64_t tag, bool multiple) {
          if (tag == m_publishTag || (multiple && !tag)) {
            m_confirmed = true;
            m_done = true;
          }
        })
        .onNack([this](uint64_t tag, bool multiple, bool) {
          if (tag == m_publishTag || (multiple && !tag)) m_done = true;
        })
        .onSuccess([this] { m_done = true; });
    wait();
  }

  // 到期、失联或协议错误的会话在下次调用前重新创建。
  bool broken() const { return m_handler.m_broken; }

  // 提前创建隔离队列，以便拒绝消费的消息也可由 quorum 确认后移交。
  void declare(const std::string& exchange, const std::string& queue,
               const std::string& route, uint32_t max_attempts) {
    const auto quarantine = queue + ".quarantine";
    AMQP::Table arguments;
    arguments["x-queue-type"] = "quorum";
    arguments["x-overflow"] = "reject-publish";
    arguments["x-max-length-bytes"] = int32_t{16 * 1024 * 1024};
    arguments["x-delivery-limit"] = int32_t{-1};
    m_channel.declareExchange(exchange, AMQP::topic, AMQP::durable);
    m_channel.declareQueue(quarantine, AMQP::durable, arguments);

    arguments["x-delivery-limit"] = static_cast<int32_t>(max_attempts);
    arguments["x-dead-letter-exchange"] = "";
    arguments["x-dead-letter-routing-key"] = quarantine;
    arguments["x-dead-letter-strategy"] = "at-least-once";
    m_channel.declareQueue(queue, AMQP::durable, arguments);
    m_channel.bindQueue(exchange, queue, route).onSuccess([this] {
      m_done = true;
    });
    wait();
  }

  // 等待同次 publish 的 confirm，持久行的更新由上层在返回后执行。
  bool publish(const std::string& exchange, const std::string& route,
               const std::string& id, const std::string& type,
               const std::string& content_type, const std::string& body) {
    AMQP::Envelope envelope(body.data(), body.size());
    envelope.setPersistent();
    envelope.setMessageID(id);
    envelope.setTypeName(type);
    envelope.setContentType(content_type);
    m_returned = false;
    m_confirmed = false;
    ++m_publishTag;
    if (!m_channel.publish(exchange, route, envelope, AMQP::mandatory)) {
      m_handler.m_broken = true;
    }
    wait();
    return m_confirmed && !m_returned;
  }

  // 按片段收集不超过样例预算的载荷，拿到投递序号才返回给事务调用方。
  EventDelivery get(const std::string& queue) {
    m_delivery = {};
    m_channel.get(queue)
        .onSize([this](uint64_t bytes) {
          m_delivery.m_oversize = bytes > m_maxBody;
        })
        .onHeaders([this](const AMQP::MetaData& meta) {
          if (meta.hasHeaders() &&
              meta.headers().contains("x-delivery-count")) {
            m_delivery.m_failures = meta.headers().get("x-delivery-count");
          }
        })
        .onData([this](const char* data, size_t bytes) {
          if (!m_delivery.m_oversize) m_delivery.m_body.append(data, bytes);
        })
        .onComplete([this](uint64_t tag, bool) {
          m_delivery.m_tag = tag;
          m_done = true;
        })
        .onEmpty([this] { m_done = true; });
    wait();
    return std::move(m_delivery);
  }

  // ACK 或拒绝该投递；同步信道命令让调用方返回前 Broker 已处理此前各帧。
  void settle(uint64_t tag, bool acknowledged, bool requeue) {
    const bool queued =
        acknowledged ? m_channel.ack(tag)
                     : m_channel.reject(tag, requeue ? AMQP::requeue : 0);
    if (!queued) m_handler.m_broken = true;
    m_channel.setQos(1).onSuccess([this] { m_done = true; });
    wait();
  }

 private:
  // 按有界截止时间驱动 libev；超期时弃用整个信道，迟到确认不可关联下次发布。
  void wait() {
    ev_timer deadline;
    ev_timer_init(
        &deadline,
        [](auto*, ev_timer* timer, int) {
          static_cast<BrokerHandler*>(timer->data)->m_broken = true;
        },
        std::chrono::duration<double>(m_timeout).count(), 0);
    deadline.data = &m_handler;
    ev_now_update(m_loop.get());
    ev_timer_start(m_loop.get(), &deadline);
    while (!m_done && !broken()) ev_run(m_loop.get(), EVRUN_ONCE);
    ev_timer_stop(m_loop.get(), &deadline);
    m_done = false;
    if (broken()) throw std::runtime_error("AMQP unavailable or timed out");
  }

  std::chrono::milliseconds m_timeout;  // 一次操作的等待预算。
  std::size_t m_maxBody;                // 本订阅可接收的单条字节上限。
  bool m_done = false;                  // 当前 AMQP 命令已收到响应。
  bool m_confirmed = false;             // 当前发布已获 ACK。
  bool m_returned = false;              // 当前发布已经 basic.return 退回。
  uint64_t m_publishTag = 0;            // 确认模式下本信道已发布的数量。
  EventDelivery m_delivery;             // 当前 get 回调使用的有界接收缓冲。

  // 依赖者后构造先销毁，连接析构期间 handler 和事件循环仍然存活。
  std::unique_ptr<struct ev_loop, decltype(&ev_loop_destroy)> m_loop;
  BrokerHandler m_handler;           // 此连接的事件源。
  AMQP::TcpConnection m_connection;  // 当前线程驱动的 TCP 连接。
  AMQP::TcpChannel m_channel;        // 唯一投递及发布信道。
};

EventChannel::EventChannel(const std::string& uri,
                           std::chrono::milliseconds timeout,
                           std::size_t max_body)
    : m_session(std::make_unique<Session>(uri, timeout, max_body)) {}
EventChannel::~EventChannel() = default;
bool EventChannel::broken() const { return m_session->broken(); }
void EventChannel::declare(const std::string& exchange,
                           const std::string& queue, const std::string& route,
                           uint32_t max_attempts) {
  m_session->declare(exchange, queue, route, max_attempts);
}
bool EventChannel::publish(const std::string& exchange,
                           const std::string& route, const std::string& id,
                           const std::string& type,
                           const std::string& content_type,
                           const std::string& body) {
  return m_session->publish(exchange, route, id, type, content_type, body);
}
EventDelivery EventChannel::get(const std::string& queue) {
  return m_session->get(queue);
}
void EventChannel::settle(uint64_t tag, bool acknowledged, bool requeue) {
  m_session->settle(tag, acknowledged, requeue);
}
}  // namespace pop
