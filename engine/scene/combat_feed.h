// 按绑定交接已裁定战斗事件。场景只发布不可变批次，网络线程确认连续水位。
// 每个批次只保留该接收者的事件引用，不持有全场快照或其他人的私有投影。
#pragma once

#include <deque>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "engine/core/types.h"

namespace pop {
namespace wire {
class CombatEvent;
}

// 沿用 Worker 内网发送预算，首笔可见事件到首次订阅也受同一约束。
struct CombatFeedLimits {
  std::size_t m_entries = 0;  // 每个有效绑定待交付的批次数。
  std::size_t m_bytes = 0;    // 待交付事件计费字节。
  Milliseconds m_timeout{};   // 单次授权等待期限。
};

// 同一次场景发布中，一名观察者按提交顺序收到的全部事件。
struct CombatBatchView {
  Id m_first = 0;     // 该绑定的首个接收序号。
  Tick m_tick = 0;    // 对应发布步。
  TimePoint m_time;   // 发布点单调时刻。
  std::size_t m_bytes = 0;  // 按事件编码长度及引用开销计费。
  std::vector<std::shared_ptr<const wire::CombatEvent>> m_events;  // 私有顺序。
};

// 只唤醒等待本绑定的发送任务，不在场景线程做网络工作。
class CombatSignal {
 public:
  // 最后一份额度或通知释放后销毁。
  virtual ~CombatSignal() = default;
  // 同一额度只应用一次，重复发布不重复排队。
  virtual void notify() = 0;
};

// 绑定变更时连同对应角色一起更换。仅场景线程访问尚未发布的批次。
class CombatFeed {
 public:
  // 第一个事件令该绑定加入本次发布清单。共同内容已由场景投影并共享。
  bool append(Id sequence, std::shared_ptr<const wire::CombatEvent> event,
              std::size_t bytes) {
    const bool first = !m_staged;
    if (first) {
      m_staged = std::make_shared<CombatBatchView>();
      m_staged->m_first = sequence;
    }
    m_staged->m_bytes += bytes + sizeof(event) + 16;
    m_staged->m_events.push_back(std::move(event));
    return first;
  }

  // 已经公开读帧后，首次交付与最近 128 条查询历史分别管理。
  void publish(Tick tick, TimePoint now, const CombatFeedLimits& limits) {
    auto batch = std::move(m_staged);
    if (!batch) return;
    batch->m_tick = tick;
    batch->m_time = now;
    std::shared_ptr<CombatSignal> signal;
    {
      std::lock_guard lock(m_mutex);
      if (!m_last) m_until = now + limits.m_timeout;
      m_last = batch->m_first + batch->m_events.size() - 1;
      if (now >= m_until) {
        clear();
        return;
      }
      if (m_pending.size() >= limits.m_entries ||
          batch->m_bytes > limits.m_bytes - m_used) {
        // 只令此观察者重建，不能用新序号掩盖未交付的旧事件。
        m_gap = true;
      } else if (!m_gap) {
        m_used += batch->m_bytes;
        m_pending.push_back(std::move(batch));
      }
      signal = m_waiter.lock();
      m_waiter.reset();
    }
    if (signal) signal->notify();
  }

  // 只依据已经移交到本通道的接收序号判定就绪。不可用刚切换的读帧
  // 判断首发批次是否已经就绪，两个动作之间还存在一个很短的时间窗口。
  bool grant(Id after, TimePoint until,
             const std::shared_ptr<CombatSignal>& signal) {
    std::lock_guard lock(m_mutex);
    if (Clock::now() >= m_until) clear();
    m_until = until;
    while (!m_pending.empty()) {
      const auto& batch = *m_pending.front();
      if (batch.m_first + batch.m_events.size() - 1 > after) break;
      m_used -= batch.m_bytes;
      m_pending.pop_front();
    }
    if (after >= m_last) m_gap = false;
    m_waiter = signal;
    return after < m_last;
  }

  // 取本次已经提交的全部批次引用，不等待下一个时点。页长由复制线程限制。
  Id read(std::vector<std::shared_ptr<const CombatBatchView>>& batches) const {
    std::lock_guard lock(m_mutex);
    batches.assign(m_pending.begin(), m_pending.end());
    return m_last;
  }

  // 仅清理已失去续订的首发引用。旧额度截止不能清理新额度的数据。
  bool expire(TimePoint now) {
    std::lock_guard lock(m_mutex);
    if (now < m_until) return false;
    clear();
    return true;
  }

 private:
  // 过期订阅释放保留的首发引用。新订阅仍须核对连续性。
  void clear() {
    m_pending.clear();
    m_used = 0;
    m_gap = false;
    m_waiter.reset();
  }

  std::shared_ptr<CombatBatchView> m_staged;  // 场景独占，未提交。
  mutable std::mutex m_mutex;               // 以下为发布与发送共享状态。
  std::deque<std::shared_ptr<const CombatBatchView>> m_pending;  // 未确认批次。
  std::weak_ptr<CombatSignal> m_waiter;  // 唯一有效的等待额度。
  TimePoint m_until{};                  // 本机续订截止点。
  Id m_last = 0;                         // 已公开的最大接收序号。
  std::size_t m_used = 0;                // 当前待交付批次占用。
  bool m_gap = false;                    // 有批次未能取得首发预算。
};

}  // namespace pop
