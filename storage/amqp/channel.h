// 提供单线程拥有的 AMQP 信道，以 mandatory
// 路由、发布确认和消费回执传递有界事件字节。
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace pop {
// 一条 basic.get 投递，只在取得它的同一信道上确认或拒绝。
struct EventDelivery {
  std::string m_body;       // 未超过上限时收到的完整字节。
  uint64_t m_tag = 0;       // 信道投递标识，零表示空队列。
  uint64_t m_failures = 0;  // quorum 队列累计失败次数。
  bool m_oversize = false;  // 已排空过大的消息但未分配载荷。
};

// 基础设施线程独占一个连接和信道，同一时刻只有一个正在等待的 Broker 操作。
class EventChannel {
 public:
  // 在给定时间预算内连接 Broker，并建立发布确认模式。
  EventChannel(const std::string& uri, std::chrono::milliseconds timeout,
               std::size_t max_body);
  // 关闭信道与所属事件循环。
  ~EventChannel();
  // 超时或连接失效后调用方丢弃信道，未确认消息由原业务身份重试。
  bool broken() const;
  // 建立持久交换机、quorum 订阅和隔离队列。
  void declare(const std::string& exchange, const std::string& queue,
               const std::string& route, uint32_t max_attempts);
  // mandatory 发布，仅在同一次发布收到 ACK 且已路由时返回成功。
  bool publish(const std::string& exchange, const std::string& route,
               const std::string& id, const std::string& type,
               const std::string& content_type, const std::string& body);
  // 拉取一条有界载荷，空队列返回零标识。
  EventDelivery get(const std::string& queue);
  // 已提交后 ACK，失败时按调用方的隔离或重试决策拒绝。
  void settle(uint64_t tag, bool acknowledged, bool requeue);

 private:
  // 隐藏 libev 与 AMQP-CPP 回调状态。
  class Session;
  std::unique_ptr<Session> m_session;  // 仅当前线程借用 Broker 回调。
};
}  // namespace pop
