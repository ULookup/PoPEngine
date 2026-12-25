// GameWorker 的战斗复制线程。每个绑定只接收一份发送额度，提交后按
// 接收序号推送一页。锁内只操作额度和唤醒，编码与 mTLS 入队均在锁外。
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "engine/core/log.h"
#include "engine/net/combat_publication.h"
#include "engine/net/wire_frame.h"
#include "engine/scene/combat_feed.h"
#include "services/game_worker.h"

namespace pop {

// 每个场景监听器独享，所有活跃场景共用一条发送线程。
class CombatPush {
  struct Credit;
  using Key = std::pair<SpaceId, Id>;  // 绑定身份在每次发布时另行验证。

  // 只有已经发生事件的绑定进入 FIFO。失效额度仅留下弱引用。
  struct Ready {
    std::mutex m_mutex;                     // 保护就绪队列。
    std::condition_variable_any m_signal;   // 唤醒复制线程。
    using Lease = std::pair<TimePoint, std::weak_ptr<CombatFeed>>;
    std::map<Key, Lease> m_active;  // 只在原额度到期时检查未确认引用。
    std::deque<Key> m_queue;  // 已唤醒的绑定按先后顺序各排一次。
    std::map<Key, std::shared_ptr<Credit>> m_waiting;  // 每名在场角色一份额度。
  };

  // 一次待分配的推送。回送句柄仅弱持有发出该额度的 mTLS 连接。
  struct Credit final : CombatSignal {
    // 首次注册补读和场景发布可以并发，只有一个通知生效。
    void notify() override {
      if (auto ready = m_ready.lock()) {
        {
          std::lock_guard lock(ready->m_mutex);
          const Key key{m_space, m_binding.m_entity};
          auto it = ready->m_waiting.find(key);
          if (it == ready->m_waiting.end() || it->second.get() != this ||
              m_notified) return;
          m_notified = true;
          ready->m_queue.push_back(key);
        }
        ready->m_signal.notify_one();
      }
    }

    std::weak_ptr<Ready> m_ready;      // 监听器退出后通知自动失效。
    bool m_notified = false;     // 防止重复入队。
    std::shared_ptr<CombatFeed> m_feed;  // 授额时的绑定通道。
    EntityBinding m_binding;           // 原实体和会话代次。
    SpaceId m_space;                   // 目标场景。
    Id m_epoch;                        // 承载代次。
    Id m_ticket;                       // 内网额度号。
    Id m_after;                        // 已连续进入网关可靠队列的序号。
    TimePoint m_deadline;              // 只约束本轮推送，不影响战斗裁定。
    SendFrame m_send;                  // 原 mTLS 连接。
  };

 public:
  // 析构时先停止复制线程，最后释放订阅和唤醒对象。
  CombatPush(const GameWorker& worker, NetLimits limits)
      : m_worker(worker), m_limits(limits),
        m_thread([this](std::stop_token stop) { run(stop); }) {}

  // 只有可信内网路由能发额度。可替换尚未消费的额度，不能替换事件。
  void grant(const wire::ObserverQuery& query, const std::string& instance,
             const SendFrame& send) {
    const EntityBinding binding{query.entity_id(), query.entity_generation(),
                                query.session_epoch()};
    const auto space = query.space_id();
    const auto epoch = query.space_owner_epoch();
    auto refuse = [&](wire::StateStatus status) {
      wire::ObserverView view;
      view.set_query_id(query.query_id());
      view.set_space_id(space);
      view.set_combat_push(true);
      view.set_status(status);
      Deliver(view, send);
    };
    if (!binding.valid() || !query.query_id() || query.streaming() ||
        query.worker_instance_id() != instance || !epoch) {
      refuse(wire::STATE_REJECTED);
      return;
    }
    auto source = m_worker.combatSource(space, epoch, binding);
    if (!source.m_feed) {
      refuse(wire::STATE_STALE_ROUTE);
      return;
    }
    auto item = std::make_shared<Credit>();
    item->m_ready = m_ready;
    item->m_binding = binding;
    item->m_feed = source.m_feed;
    item->m_space = space;
    item->m_epoch = epoch;
    item->m_ticket = query.query_id();
    item->m_after = query.combat_after();
    item->m_deadline = Clock::now() + m_limits.m_timeout;
    item->m_send = send;
    {
      std::lock_guard lock(m_ready->m_mutex);
      // m_maxConnections 是网关到 Worker 的物理连接数。人数由场景内
      // 已安装的实体决定。替换旧额度时沿用队列位置，不能重复排队。
      const Key key{space, binding.m_entity};
      auto& old = m_ready->m_waiting[key];
      if (old) item->m_notified = old->m_notified;
      // 先消费上一页的水位，再让复制线程能取得新额度。发布方先解开
      // 通道锁才可能进入 notify，两个互斥锁没有相反的持有顺序。
      const bool pending = item->m_feed->grant(
          item->m_after, item->m_deadline, item);
      old = item;
      m_ready->m_active[key] = {item->m_deadline, source.m_feed};
      if (pending && !item->m_notified) {
        item->m_notified = true;
        m_ready->m_queue.push_back(key);
        m_ready->m_signal.notify_one();
      }
    }
  }

 private:
  // 空闲额度在 Worker 等待预算过半时发空页续订。这样即使网关使用更长的
  // 等待时间，首次交付的引用仍有剩余时间等待续订，二者不共用过期时刻。
  void run(std::stop_token stop) {
    const auto period = std::max(Milliseconds(1), m_limits.m_timeout / 4);
    auto sweep = Clock::now() + period;
    std::vector<std::weak_ptr<CombatFeed>> expired;
    while (!stop.stop_requested()) {
      std::shared_ptr<Credit> item;
      {
        std::unique_lock lock(m_ready->m_mutex);
        m_ready->m_signal.wait_until(lock, stop, sweep, [&] {
          return !m_ready->m_queue.empty();
        });
        const auto now = Clock::now();
        if (now >= sweep) {
          std::erase_if(m_ready->m_active, [&](const auto& entry) {
            if (entry.second.first > now) return false;
            expired.push_back(entry.second.second);
            return true;
          });
          for (const auto& [key, pending] : m_ready->m_waiting) {
            if (!pending->m_notified &&
                pending->m_deadline <= now + m_limits.m_timeout / 2) {
              pending->m_notified = true;
              m_ready->m_queue.push_back(key);
            }
          }
          sweep = now + period;
          // 清理未确认的引用时不阻塞其他场景的发布通知。续订竞争由
          // CombatFeed 在自己的锁内以当前期限复核。
          lock.unlock();
          for (const auto& weak : expired) {
            if (auto feed = weak.lock()) feed->expire(now);
          }
          expired.clear();
          lock.lock();
        }
        if (m_ready->m_queue.empty()) continue;
        auto node = m_ready->m_waiting.extract(m_ready->m_queue.front());
        m_ready->m_queue.pop_front();
        if (node.empty()) continue;
        item = std::move(node.mapped());
      }
      if (Clock::now() >= item->m_deadline) continue;
      try {
        if (push(*item) == SendStatus::Full) {
          // 共享连接确实拥塞才稍后重试，保持原额度号和截止点。
          // 避免持锁睡眠，其他绑定先取得下一次发送机会。
          std::lock_guard lock(m_ready->m_mutex);
          const Key key{item->m_space, item->m_binding.m_entity};
          if (m_ready->m_waiting.emplace(key, item).second)
            m_ready->m_queue.push_back(key);
        }
      } catch (...) {
        LOG_ERROR("event=combat_push_failed space={} ticket={}", item->m_space,
                  item->m_ticket);
      }
    }
  }

  // 同一绑定已经提交的多个时点可以立即拼页，不额外等待、不合并事件。
  SendStatus push(const Credit& item) const {
    wire::ObserverView view;
    view.set_combat_push(true);
    view.set_space_id(item.m_space);
    view.set_query_id(item.m_ticket);
    view.set_status(wire::STATE_STALE_ROUTE);
    std::vector<std::shared_ptr<const CombatBatchView>> batches;
    const Id published = item.m_feed->read(batches);
    const auto source = m_worker.combatSource(item.m_space, item.m_epoch,
                                               item.m_binding);
    if (source.m_feed != item.m_feed) return Deliver(view, item.m_send);
    std::size_t bytes = 128;  // 信封、路由与时间戳的序列化上界。
    const auto limit = std::min(MAX_REALTIME_FRAME_BYTES + STREAM_PREFIX_BYTES,
                                m_limits.m_queueBytes);
    auto next = item.m_after + 1;
    auto append = [&](Id first, const auto& events) {
      if (next < first) return false;
      std::size_t end = 0;
      for (auto i = next - first; i < events.size() && next <= published; ++i) {
        auto* event = view.add_combat_events();
        CopyPublishedEvent(events, first, i, end, *event);
        bytes += event->ByteSizeLong() + 8;
        if (bytes > limit) {
          view.mutable_combat_events()->RemoveLast();
          return false;
        }
        ++next;
      }
      return true;
    };
    view.set_server_tick(source.m_tick);
    for (const auto& batch : batches) {
      const auto count = view.combat_events_size();
      const bool complete = append(batch->m_first, batch->m_events);
      if (view.combat_events_size() != count) {
        // 跨多个发布点时由演练按 commit_seq 回查，不能套用同一个时间戳。
        view.set_published_us(count ? 0 : Micros(batch->m_time));
      }
      if (!complete) break;
    }
    if (view.combat_events().empty() && item.m_after < published) {
      if (auto history = source.m_frame->combatHistory(item.m_binding))
        append(history->m_first, history->m_events);
    }
    const bool idle = item.m_after == published;
    if ((!view.combat_events().empty() || idle) &&
        m_worker.matchesObserver(item.m_space, item.m_epoch, item.m_binding)) {
      view.set_status(wire::STATE_AVAILABLE);
    } else {
      view.clear_combat_events();
      LOG_INFO("event=combat_push_gap space={} entity={} expected={}",
               item.m_space, item.m_binding.m_entity, next);
    }
    if (Clock::now() >= item.m_deadline) return SendStatus::Closed;
    return Deliver(view, item.m_send, item.m_deadline);
  }

  // 工作进程单调微秒，不能与其他机器时钟相减。
  static Id Micros(TimePoint instant) {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               instant.time_since_epoch()).count();
  }

  // 共享状态连接的拥塞只拒绝本次入队。原连续水位未变，可从原处续订。
  static SendStatus Deliver(wire::ObserverView& view, const SendFrame& send,
                            TimePoint deadline = {}) {
    view.set_dispatched_us(Micros(Clock::now()));
    SendOptions options;
    options.m_rejectFull = true;
    options.m_waitUntil = std::min(deadline, Clock::now() + Milliseconds(1));
    return send(EncodeFrame(wire::OBSERVER_VIEW, view.SerializeAsString()),
                options);
  }

  const GameWorker& m_worker;  // 监听器停止后才停止场景。
  NetLimits m_limits;          // 沿用状态连接预算。
  std::shared_ptr<Ready> m_ready = std::make_shared<Ready>();  // 就绪队列。
  std::jthread m_thread;       // 只负责交付，不参与场景裁定。
};

}  // namespace pop
