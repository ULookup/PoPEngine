// 实现有界 Player 分片入口，业务线程独占原请求和外部 I/O，结果交还分片发布。
#include "services/admission/player_queue.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace pop {
namespace {
// 控制每个角色分片同时等待外部 I/O 的请求数，避免随在线角色数增开线程。
constexpr std::size_t MAX_PLAYER_JOBS = 4;
}  // namespace

PlayerQueue::PlayerQueue(QueueBudget budget, std::shared_ptr<ShardWake> wake)
    : m_budget(budget), m_wake(std::move(wake)) {
  const auto width = std::min(MAX_PLAYER_JOBS, budget.m_entries);
  m_active.reserve(width);
  m_threads.reserve(width);
  for (std::size_t i = 0; i < width; ++i) {
    m_threads.emplace_back([this](std::stop_token stop) { execute(stop); });
  }
}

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
  const auto character = request.m_character;
  auto completion = run(
      character,
      [request = std::move(request), operation = std::move(operation), result] {
        *result = (*operation)(request);
      },
      bytes, deadline);
  if (completion.m_code == AdmissionCode::Ready) return std::move(*result);
  return completion;
}

AdmissionOutcome PlayerQueue::run(Id character, std::function<void()> job,
                                  std::size_t payload_bytes,
                                  TimePoint deadline) {
  const auto now = Clock::now();
  if (!job || now >= deadline) {
    return {AdmissionCode::Retry, "player_request_expired"};
  }
  if (payload_bytes > m_budget.m_bytes ||
      sizeof(Task) > m_budget.m_bytes - payload_bytes)
    return {AdmissionCode::Retry, "player_queue_busy"};
  const auto bytes = sizeof(Task) + payload_bytes;
  const auto expires = std::min(deadline, now + m_budget.m_age);
  std::future<AdmissionOutcome> done;
  {
    std::lock_guard lock(m_mutex);
    if (m_closed) return {AdmissionCode::Retry, "player_queue_busy"};
    const auto full = [&] {
      return m_count >= m_budget.m_entries || bytes > m_budget.m_bytes - m_used;
    };
    // 同一角色可能积压了大量已过期的请求。即使分片尚未回投，也可收回
    // 未移交请求的预算，让其他角色使用空闲执行器。
    if (full()) expireWaiting(Clock::now());
    if (full()) {
      return {AdmissionCode::Retry, "player_queue_busy"};
    }
    if (Clock::now() >= expires)
      return {AdmissionCode::Retry, "player_request_expired"};
    auto& task = m_incoming.emplace_back(
        Task{.m_character = character,
             .m_job = std::move(job),
             .m_expires = expires,
             .m_bytes = bytes,
             .m_reply = {}});
    done = task.m_reply.get_future();
    m_nextExpiry = std::min(m_nextExpiry, expires);
    m_used += bytes;
    ++m_count;
  }
  m_wake->notify();
  if (done.wait_until(expires) != std::future_status::ready) {
    // 无新请求或业务完成时也要唤醒分片清理过期项。已启动的任务继续等待回投。
    m_wake->notify();
    if (expires == deadline ||
        done.wait_until(deadline) != std::future_status::ready)
      return {AdmissionCode::Unknown, "query_original_admission"};
  }
  return done.get();
}

void PlayerQueue::expireWaiting(TimePoint now) {
  if (now < m_nextExpiry) return;
  m_nextExpiry = TimePoint::max();
  for (auto item = m_incoming.begin(); item != m_incoming.end();) {
    if (now >= item->m_expires) {
      item->m_result = {AdmissionCode::Retry, "player_request_expired"};
      complete(*item);
      item = m_incoming.erase(item);
    } else {
      m_nextExpiry = std::min(m_nextExpiry, item->m_expires);
      ++item;
    }
  }
}

void PlayerQueue::complete(Task& task) {
  m_used -= task.m_bytes;
  --m_count;
  task.m_reply.set_value(std::move(task.m_result));
}

void PlayerQueue::dispatch(TimePoint now) {
  std::lock_guard lock(m_mutex);
  for (auto& task : m_done) {
    complete(task);
    std::erase(m_active, task.m_character);
  }
  m_done.clear();
  if (m_closed) return;
  expireWaiting(now);

  // 只有分片能分配角色和释放其顺序。等待同一角色的请求保留原队列位置，
  // 后面的独立角色可借用空闲线程。已超时的调用方不会提前释放执行中的角色。
  std::size_t assigned = 0;
  for (auto item = m_incoming.begin(); item != m_incoming.end();) {
    if (m_active.size() == m_threads.size()) break;
    if (std::find(m_active.begin(), m_active.end(), item->m_character) !=
        m_active.end()) {
      ++item;
      continue;
    }
    m_active.push_back(item->m_character);
    auto next = std::next(item);
    m_ready.splice(m_ready.end(), m_incoming, item);
    item = next;
    ++assigned;
  }
  if (assigned == 1) m_haveWork.notify_one();
  if (assigned > 1) m_haveWork.notify_all();
}

void PlayerQueue::execute(std::stop_token stop) {
  std::list<Task> running;
  for (;;) {
    {
      std::unique_lock lock(m_mutex);
      if (!m_haveWork.wait(lock, stop,
                           [this] { return m_closed || !m_ready.empty(); }) ||
          m_closed)
        return;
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
      // 未启动的请求确定没有副作用，先通知其调用方，不让它们陪同等待慢 I/O。
      m_ready.splice(m_ready.end(), m_incoming);
      for (auto& task : m_ready) {
        task.m_result = {AdmissionCode::Retry, "player_stopping"};
        complete(task);
      }
      m_ready.clear();
    }
    m_haveWork.notify_all();
    for (auto& thread : m_threads) thread.join();

    // 在途任务仍持有结果和预算，等待全部退出后回投剩余结果。
    dispatch(Clock::now());
  });
}

}  // namespace pop
