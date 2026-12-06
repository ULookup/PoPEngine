// 实现有界 Player 分片入口，业务线程独占原请求和外部 I/O，结果交还分片发布。
#include "services/admission/player_queue.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace pop {

PlayerQueue::PlayerQueue(QueueBudget budget, std::shared_ptr<ShardWake> wake)
    : m_budget(budget),
      m_wake(std::move(wake)),
      m_thread([this] { execute(); }) {}

PlayerQueue::~PlayerQueue() { close(); }

AdmissionOutcome PlayerQueue::submit(
    AdmissionRequest request, std::shared_ptr<const PlayerOperation> operation,
    TimePoint deadline) {
  if (!operation || !*operation) {
    return {AdmissionCode::Retry, "player_request_expired"};
  }
  auto result = std::make_shared<AdmissionOutcome>();
  const auto bytes = sizeof(request) + request.m_connection.capacity() +
                     sizeof(AdmissionOutcome) + 192;
  auto completion =
      run([request = std::move(request), operation = std::move(operation),
           result] { *result = (*operation)(request); },
          bytes, deadline);
  if (completion.m_code == AdmissionCode::Ready) return std::move(*result);
  return completion;
}

AdmissionOutcome PlayerQueue::run(std::function<void()> job,
                                  std::size_t payload_bytes,
                                  TimePoint deadline) {
  const auto now = Clock::now();
  if (!job || now >= deadline) {
    return {AdmissionCode::Retry, "player_request_expired"};
  }
  if (payload_bytes > m_budget.m_bytes)
    return {AdmissionCode::Retry, "player_queue_busy"};
  const auto bytes = sizeof(Task) + payload_bytes;
  std::future<AdmissionOutcome> done;
  {
    std::lock_guard lock(m_mutex);
    if (m_closed || m_count >= m_budget.m_entries ||
        bytes > m_budget.m_bytes - m_used) {
      return {AdmissionCode::Retry, "player_queue_busy"};
    }
    auto& task = m_incoming.emplace_back(Task{
        std::move(job), std::min(deadline, now + m_budget.m_age), bytes, {}});
    done = task.m_reply.get_future();
    m_used += bytes;
    ++m_count;
  }
  m_wake->notify();
  if (done.wait_until(deadline) != std::future_status::ready) {
    return {AdmissionCode::Unknown, "query_original_admission"};
  }
  return done.get();
}

void PlayerQueue::complete(Task& task) {
  m_used -= task.m_bytes;
  --m_count;
  task.m_reply.set_value(std::move(task.m_result));
}

void PlayerQueue::dispatch(TimePoint now) {
  std::lock_guard lock(m_mutex);
  for (auto& task : m_done) complete(task);
  m_done.clear();
  for (auto item = m_incoming.begin(); item != m_incoming.end();) {
    auto next = std::next(item);
    if (now >= item->m_expires) {
      item->m_result = {AdmissionCode::Retry, "player_request_expired"};
      complete(*item);
      m_incoming.erase(item);
    } else {
      m_ready.splice(m_ready.end(), m_incoming, item);
    }
    item = next;
  }
  if (!m_ready.empty()) m_haveWork.notify_one();
}

void PlayerQueue::execute() {
  std::list<Task> running;
  for (;;) {
    {
      std::unique_lock lock(m_mutex);
      m_haveWork.wait(lock, [this] { return m_closed || !m_ready.empty(); });
      if (m_closed) return;
      running.splice(running.end(), m_ready, m_ready.begin());
    }
    auto& task = running.front();
    try {
      if (Clock::now() >= task.m_expires) {
        task.m_result = {AdmissionCode::Retry, "player_request_expired"};
      } else {
        task.m_job();
        task.m_result.m_code = AdmissionCode::Ready;
      }
    } catch (...) {
      task.m_result = {AdmissionCode::Unknown, "query_original_admission"};
    }
    {
      std::lock_guard lock(m_mutex);
      m_done.splice(m_done.end(), running);
    }
    m_wake->notify();
  }
}

void PlayerQueue::close() {
  std::call_once(m_stop, [this] {
    {
      std::lock_guard lock(m_mutex);
      m_closed = true;
      m_incoming.splice(m_incoming.end(), m_ready);
      for (auto& task : m_incoming) {
        task.m_result = {AdmissionCode::Retry, "player_stopping"};
        complete(task);
      }
      m_incoming.clear();
    }
    m_haveWork.notify_all();
    m_thread.join();
    dispatch(Clock::now());
  });
}

}  // namespace pop
