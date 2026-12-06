// 在单服务预算内串行提交公共业务，执行结果由调用方回送所属连接。
#include "engine/net/business_queue.h"

#include <utility>

#include "business.pb.h"

namespace pop {

PublicService ServiceFor(const business::Request& request) {
  if (request.has_market()) return PublicService::Market;
  if (request.has_season()) {
    const auto command = request.season().command();
    if (command == season::SeasonRequest::QUERY_RANK ||
        command == season::SeasonRequest::QUERY_SETTLEMENT)
      return PublicService::Leaderboard;
    return PublicService::Mail;
  }
  const auto kind = request.community().kind();
  if (kind >= community::JOIN_CHANNEL && kind <= community::RECEIVE_MESSAGES)
    return PublicService::Chat;
  if (kind >= community::ENQUEUE && kind <= community::QUERY_MATCH)
    return PublicService::Match;
  return PublicService::Social;
}

BusinessQueue::BusinessQueue(NetLimits limits)
    : m_limits(limits), m_thread([this](std::stop_token stop) { run(stop); }) {}

bool BusinessQueue::submit(std::size_t bytes, std::function<void(bool)> task) {
  std::lock_guard lock(m_mutex);
  if (m_count >= m_limits.m_queueEntries ||
      bytes > m_limits.m_queueBytes - m_bytes) {
    return false;
  }
  m_pending.push_back(
      {bytes, Clock::now() + m_limits.m_timeout, std::move(task)});
  ++m_count;
  m_bytes += bytes;
  m_wake.notify_one();
  return true;
}

void BusinessQueue::run(std::stop_token stop) {
  while (true) {
    Work work;
    {
      std::unique_lock lock(m_mutex);
      m_wake.wait(lock, stop, [this] { return !m_pending.empty(); });
      if (m_pending.empty()) return;
      work = std::move(m_pending.front());
      m_pending.pop_front();
    }
    work.m_task(!stop.stop_requested() && Clock::now() < work.m_deadline);
    std::lock_guard lock(m_mutex);
    m_bytes -= work.m_bytes;
    --m_count;
  }
}

}  // namespace pop
