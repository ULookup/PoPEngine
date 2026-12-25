// 在发送前为 TCP 载荷加网络序前缀，按条数和字节限制在途与待写数据。
#include "engine/net/send_queue.h"

#include <algorithm>
#include <chrono>
#include <iterator>
#include <utility>

#include "engine/core/log.h"

namespace pop {

SendQueue::SendQueue(NetLimits limits) : m_limits(limits) {}

void SendQueue::open(std::function<void(bool)> schedule) {
  std::lock_guard lock(m_mutex);
  m_schedule = std::move(schedule);
}

SendStatus SendQueue::push(WireBytes payload, SendOptions options,
                           FullQueueAction on_full) {
  std::unique_lock lock(m_mutex);
  if (!m_schedule) {
    return SendStatus::Closed;
  }
  if (payload.empty() || payload.size() > MAX_REALTIME_FRAME_BYTES) {
    return SendStatus::TooLarge;
  }

  // 只有独立复制线程会指定截止点。输入、场景、I/O 回调和公网可靠消息
  // 仍然即时返回。等写完成再入队，避免丢掉一页后网关长时间等待回复。
  if (options.m_waitUntil != TimePoint{} && !options.m_key) {
    const auto bytes = STREAM_PREFIX_BYTES + payload.size();
    if (bytes > m_limits.m_queueBytes) return SendStatus::TooLarge;
    if (!m_available.wait_until(lock, options.m_waitUntil, [&] {
          return !m_schedule || (m_items.size() < m_limits.m_queueEntries &&
                                  bytes <= m_limits.m_queueBytes - m_bytes);
        })) return SendStatus::Full;
    if (!m_schedule) return SendStatus::Closed;
  }
  const auto extra = options.m_streamFrames ? options.m_streamFrames - 1 : 0;
  const auto replace_key = options.m_key;
  if (options.m_streamFrames && replace_key) return SendStatus::TooLarge;
  auto replace = m_items.end();
  if (replace_key) {
    auto first = std::next(m_items.begin(), m_writing);
    replace = std::find_if(first, m_items.end(), [&](const Item& item) {
      return item.m_key == replace_key;
    });
  }

  const auto size = (options.m_streamFrames ? 0 : STREAM_PREFIX_BYTES) + payload.size();
  // 预拼事件仍逐条计费，与收件通知使用同一条数和字节预留边界。
  if (options.m_streamFrames && (!m_items.empty() || extra) &&
      (m_items.size() + m_extra + extra >=
           m_limits.m_queueEntries - m_limits.m_queueEntries / 8 ||
       size + m_bytes > m_limits.m_queueBytes - m_limits.m_queueBytes / 8))
    return SendStatus::Full;
  // 位姿写项不会占用收件通知的单独计数。拥塞时仍为正式回执保留空间。
  if (options.m_received &&
      (m_items.size() + m_extra + 1 >= m_limits.m_queueEntries - m_limits.m_queueEntries / 8 ||
       m_bytes + size > m_limits.m_queueBytes - m_limits.m_queueBytes / 8 ||
       std::count_if(m_items.begin(), m_items.end(), [](const Item& item) {
         return item.m_notification;
       }) >= 4)) {
    return SendStatus::Full;
  }
  // 分片在一个模拟步结束时集中回送结果。仅拼接队尾未借出的同类帧，
  // 不等待更多回执、不越过其他消息、不改变帧边界。所有长度前缀均计费。
  constexpr std::size_t MAX_RECEIPTS = 64;
  constexpr std::size_t MAX_RECEIPT_BYTES = 4096;
  const bool receipt = options.m_workerReceipt && !replace_key;
  if (receipt && m_items.size() > m_writing &&
      size <= m_limits.m_queueBytes - m_bytes) {
    auto& tail = m_items.back();
    if (tail.m_receipts && tail.m_receipts < MAX_RECEIPTS &&
        tail.m_wire->size() + size <= MAX_RECEIPT_BYTES) {
      const auto frame = EncodeStreamFrame(payload);
      tail.m_wire->insert(tail.m_wire->end(), frame.begin(), frame.end());
      ++tail.m_receipts;
      m_bytes += size;
      return SendStatus::Queued;
    }
  }
  const auto other_bytes =
      m_bytes - (replace == m_items.end() ? 0 : replace->m_wire->size());
  if ((replace == m_items.end() && m_items.size() + m_extra + extra >= m_limits.m_queueEntries) ||
      size > m_limits.m_queueBytes - other_bytes) {
    if (!replace_key && !options.m_received && !options.m_rejectFull &&
        on_full == FullQueueAction::Close) {
      const auto oldest = m_items.empty() ? Clock::duration::zero()
                                          : Clock::now() - m_items.front().m_queued;
      LOG_ERROR(
          "event=tls_reliable_queue_full entries={} limit={} bytes={} "
          "incoming={} byte_limit={} writing={} oldest_us={}",
          m_items.size(), m_limits.m_queueEntries, m_bytes, size,
          m_limits.m_queueBytes, m_writing,
          std::chrono::duration_cast<std::chrono::microseconds>(oldest).count());
      auto schedule = std::move(m_schedule);
      m_schedule = {};
      m_available.notify_all();
      schedule(true);
    }
    return SendStatus::Full;
  }

  // 按实际长度分配，调用方预留的大容量不会进入队列预算之外。
  auto frame = std::make_shared<WireBytes>(
      options.m_streamFrames ? std::move(payload) : EncodeStreamFrame(payload));

  if (replace != m_items.end()) {
    // 新状态排到已入队的可靠事件之后。
    std::rotate(replace, std::next(replace), m_items.end());
    m_items.back().m_wire = std::move(frame);
    m_items.back().m_queued = Clock::now();
    m_bytes = other_bytes + size;
    return SendStatus::Merged;
  }

  const bool idle = m_items.empty();
  m_items.push_back({replace_key, std::move(frame), receipt ? 1u : 0u,
                     options.m_received, extra, Clock::now()});
  m_extra += extra;
  m_bytes += size;
  if (idle) {
    m_schedule(false);
  }
  return SendStatus::Queued;
}

std::shared_ptr<const WireBytes> SendQueue::beginWrite() {
  std::lock_guard lock(m_mutex);
  if (!m_schedule || m_writing || m_items.empty()) {
    return {};
  }
  // 同类帧按原顺序交给一次 TLS 异步写，不等待新消息。相邻位姿在同一
  // 写操作中仍保持独立的实体键和长度，借出后不可再替换。
  constexpr std::size_t MAX_WRITE_BYTES = 16 * 1024;
  std::size_t bytes = 0;
  for (const auto& item : m_items) {
    if (item.m_key.has_value() != m_items.front().m_key.has_value() ||
        item.m_wire->size() > MAX_WRITE_BYTES - bytes)
      break;
    bytes += item.m_wire->size();
    ++m_writing;
  }
  if (m_writing <= 1) {
    m_writing = 1;
    return m_items.front().m_wire;
  }
  auto batch = std::make_shared<WireBytes>();
  batch->reserve(bytes);
  for (std::size_t i = 0; i < m_writing; ++i) {
    const auto& frame = *m_items[i].m_wire;
    batch->insert(batch->end(), frame.begin(), frame.end());
    m_items[i].m_wire.reset();
  }
  m_items.front().m_wire = batch;
  return batch;
}

bool SendQueue::finishWrite() {
  std::lock_guard lock(m_mutex);
  if (!m_writing) {
    return false;
  }
  m_bytes -= m_items.front().m_wire->size();
  while (m_writing) {
    m_extra -= m_items.front().m_extra;
    m_items.pop_front();
    --m_writing;
  }
  m_available.notify_all();
  return !m_items.empty() && static_cast<bool>(m_schedule);
}

void SendQueue::close() {
  std::lock_guard lock(m_mutex);
  m_schedule = {};
  m_items.clear();
  m_writing = 0;
  m_extra = 0;
  m_bytes = 0;
  m_available.notify_all();
}

}  // namespace pop
