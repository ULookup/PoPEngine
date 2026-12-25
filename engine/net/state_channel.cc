// 状态 mTLS 连接按请求号回送统计和视野。战斗推送单独按绑定授予下一页额度。
#include "engine/net/state_channel.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "engine/net/combat_publication.h"
#include "engine/net/observer_replication.h"
#include "engine/net/pending_replies.h"
#include "engine/net/tls_transport.h"
#include "engine/net/wire_frame.h"
#include "services/game_worker.h"

namespace pop {
// 同一 Worker 链路的在途分页共享字节上限，单个大视图不能挤出无界缓冲。
class ObserverPageBudget {
 public:
  // 采用该部署状态连接的字节预算。
  explicit ObserverPageBudget(std::size_t capacity) : m_available(capacity) {}

  // 在复制一页之前占用内存额度，容量不足时整份视图在下一轮重新采样。
  bool reserve(std::size_t bytes) {
    std::lock_guard lock(m_mutex);
    if (bytes > m_available) return false;
    m_available -= bytes;
    return true;
  }

  // 正常完成、超时、格式错误和连接释放都归还已占用的额度。
  void release(std::size_t bytes) {
    std::lock_guard lock(m_mutex);
    m_available += bytes;
  }

 private:
  std::mutex m_mutex;       // 保护跨在途查询的预算。
  std::size_t m_available;  // 尚可由其他视图占用的字节。
};

namespace {

// 用替换键向具体连接投递普通状态。跨网关共用的内网连接按查询号隔离，
// 单个观察者的公网连接则可合并同一 Space 的旧采样。
void SendState(const SendFrame& send, const wire::PublishedState& state,
               Id replace_key) {
  send(EncodeFrame(wire::PUBLISHED_STATE, state.SerializeAsString()),
       replace_key);
}

// 每个流式查询独占一份装配缓冲。缺页、超时或身份不符时保留上次完整视图。
class ViewAssembly {
 public:
  // 绑定查询完成时的回送入口，超时与正常完成只触发其中一次。
  ViewAssembly(ObserverReply done, std::shared_ptr<ObserverPageBudget> budget)
      : m_done(std::move(done)), m_budget(std::move(budget)) {}
  // 最后一个接收或截止回调退出后归还装配缓冲。
  ~ViewAssembly() {
    if (m_budget) m_budget->release(m_reserved);
  }

  // Worker 在同一可靠流发送各页，回送线程和截止线程在此竞争完成权。
  void accept(const wire::ObserverView& page) {
    std::unique_lock lock(m_mutex);
    if (!m_done) return;
    wire::ObserverView complete;
    if (page.status() != wire::STATE_AVAILABLE) {
      complete = page;
    } else if (!valid(page)) {
      complete.set_status(wire::STATE_BUSY);
    } else if (!page.page_count()) {
      complete = page;
    } else {
      // 单页直接交付，不持有跨回调的缓冲，也不收取分页配额。
      if (page.page_count() == 1 &&
          page.poses_size() == static_cast<int>(page.total_entities())) {
        auto done = std::move(m_done);
        lock.unlock();
        done(page);
        return;
      }
      const std::size_t bytes = page.SpaceUsedLong();
      if (m_budget && !m_budget->reserve(bytes)) {
        complete.set_status(wire::STATE_BUSY);
        auto done = std::move(m_done);
        lock.unlock();
        done(complete);
        return;
      }
      m_reserved += bytes;
      if (!m_pages) {
        m_view = page;
      } else {
        m_view.mutable_poses()->MergeFrom(page.poses());
      }
      if (++m_pages < page.page_count()) return;
      if (m_view.poses_size() == static_cast<int>(page.total_entities())) {
        complete.Swap(&m_view);
      } else {
        complete.set_status(wire::STATE_BUSY);
      }
    }
    auto done = std::move(m_done);
    lock.unlock();
    done(complete);
  }

 private:
  // 每页携带连续的有序实体，缺页、重号或跨步回复整份作废。
  bool valid(const wire::ObserverView& page) const {
    if (!page.server_tick() || page.poses_size() > MAX_OBSERVER_BLOCKS ||
        page.combat_push() || page.combat_events_size())
      return false;
    if (!page.page_count()) return !m_pages && !page.page_index();
    if (page.total_entities() > MAX_STREAM_ENTITIES ||
        page.page_index() != m_pages || page.page_index() >= page.page_count() ||
        page.page_count() > std::max(1u, page.total_entities()))
      return false;
    if (m_pages &&
        (page.query_id() != m_view.query_id() ||
         page.space_id() != m_view.space_id() ||
         page.server_tick() != m_view.server_tick() ||
         !SamePublication(page.publication(), m_view.publication()) ||
         page.total_entities() != m_view.total_entities() ||
         page.page_count() != m_view.page_count() || page.threats_size()))
      return false;
    // 含动作、车辆的页可能先达到字节上限。每一未到页至少有一个实体，
    // 页数、累计条数和严格递增的实体编号共同防止缺页和拼接不同视图。
    const unsigned pending = page.page_count() - m_pages - 1;
    const unsigned count = m_view.poses_size() + page.poses_size();
    if ((!page.poses_size() && page.total_entities()) ||
        count + pending > page.total_entities() ||
        count + pending * MAX_OBSERVER_BLOCKS < page.total_entities())
      return false;
    Id previous =
        m_view.poses().empty() ? 0 : m_view.poses().rbegin()->entity_id();
    for (const auto& pose : page.poses()) {
      if (pose.entity_id() <= previous || !pose.entity_generation())
        return false;
      previous = pose.entity_id();
    }
    return true;
  }

  std::mutex m_mutex;                            // 保护装配与截止回调。
  ObserverReply m_done;                          // 最终视图回送入口。
  wire::ObserverView m_view;                     // 该 Tick 已接收的完整页。
  std::shared_ptr<ObserverPageBudget> m_budget;  // 该 Worker 内网连接的总预算。
  std::size_t m_reserved = 0;  // 已累计保留的 Protobuf 字节额度。
  unsigned m_pages = 0;        // 下一页应携带的页序。
};

// 采样通道单独核算等待数，关闭时先停网络回调，再结束计时线程。
class SnapshotChannel final : public StateChannel {
 public:
  // 视野与事件共用已认证的状态连接，查询号及在途额度分别核算。
  SnapshotChannel(const GatewayNetwork& config, NetLimits limits)
      : m_limits(limits),
        m_pageBudget(std::make_shared<ObserverPageBudget>(limits.m_queueBytes)),
        m_pending(limits, OnTimeout),
        m_views(limits, OnViewTimeout),
        m_credits(CreditLimits(limits), OnViewTimeout),
        m_client(StartTlsClient(
            config.m_scene, config.m_internalTls, limits,
            [this](WireBytes bytes, SendFrame) { receive(bytes); },
            [this] {
              // 旧队列已撤回，本回调返回前不会发布新连接。先等旧提交登记，
              // 再在锁外结束未完成的事件和视野查询，丢弃只收到部分页的视图。
              {
                std::lock_guard lock(m_submission);
              }
              m_credits.disconnected();
              m_views.disconnected();
            })),
        m_scheduler([this](std::stop_token stop) { run(stop); }) {}

  // 先禁止接收回调续发，再按成员逆序回收调度线程、TLS 和在途表。
  ~SnapshotChannel() override {
    std::lock_guard lock(m_submission);
    m_stopping = true;
  }

  // 与输入通道共用入场流程的单调时钟截止点。
  bool waitReady(TimePoint deadline) override {
    return m_client->waitReady(deadline);
  }

  // 入队前先关联发起连接，处理断线或满载时只向该观察者返回状态。
  void query(Id query_id, const SceneRoute& route, SendFrame reply) override {
    const auto space = route.m_target.m_space;
    const auto ticket = m_pending.reserve(query_id, space, reply);
    if (!ticket) {
      ReplyStateStatus(reply, query_id, space, wire::STATE_BUSY);
      return;
    }

    wire::StateQuery query;
    query.set_query_id(ticket);
    query.set_space_id(space);
    query.set_space_owner_epoch(route.m_ownerEpoch);
    query.set_worker_instance_id(route.m_worker);
    auto admission = m_client->send(
        EncodeFrame(wire::STATE_QUERY, query.SerializeAsString()), ticket);
    if (admission != SendStatus::Queued) {
      wire::PublishedState refused;
      refused.set_query_id(ticket);
      refused.set_space_id(space);
      refused.set_status(wire::STATE_BUSY);
      deliver(std::move(refused));
    }
  }

  void replicate(ReplicationRequest request, const SceneRoute& route,
                 std::shared_ptr<ObserverReplication> observer,
                 SendFrame reply) override {
    const auto query_id = request.m_queryId;
    const auto after = observer->combatAfter();
    auto process = [observer = std::move(observer),
                    request = std::move(request),
                    reply](const wire::ObserverView& view) {
      if (observer->streamStale()) {
        ReplyReplicaStatus(reply, request.m_queryId, view.space_id(),
                           wire::STATE_STALE_ROUTE);
        return;
      }
      observer->publish(request, view, reply);
    };
    fetch(query_id, route, false, after, std::move(process));
  }

  // 仅绑定会话可以建订阅；弱观察者使关闭的连接及换代的路由自动释放。
  void subscribe(ReplicationRequest request, const SceneRoute& route,
                 std::shared_ptr<ObserverReplication> observer,
                 SendFrame reply) override {
    const auto query = request.m_queryId;
    const auto space = route.m_target.m_space;
    std::lock_guard lock(m_mutex);
    prune();
    if (observer->streamStale()) {
      ReplyReplicaStatus(reply, query, space, wire::STATE_STALE_ROUTE);
      return;
    }
    auto found = std::ranges::find_if(m_streams, [&](const auto& stream) {
      return stream->m_observer.lock() == observer;
    });
    if (found == m_streams.end() &&
        m_streams.size() >= m_limits.m_maxConnections) {
      ReplyReplicaStatus(reply, query, space, wire::STATE_BUSY);
      return;
    }
    observer->configureStream(request);
    ReplyReplicaStatus(reply, query, space, wire::STATE_AVAILABLE);
    if (found == m_streams.end()) {
      m_streams.push_back(
          std::make_shared<Subscription>(route, observer, reply,
                                         m_nextPhase++ % VIEW_PHASES));
      m_changed.notify_one();
    }
  }

 private:
  // 只将姿态采样分散到原有 50 ms 内，事件推送和输入收件不经过这些时隙。
  static constexpr std::size_t VIEW_PHASES = 10;

  // 每名观察者仅占一页战斗额度。此处只调整关联表，传输队列仍用原预算。
  static NetLimits CreditLimits(NetLimits limits) {
    limits.m_queueEntries = limits.m_maxConnections;
    return limits;
  }

  // 同一观察者至多各有一个在途快照查询和一个战斗额度，两者独立完成。
  struct Subscription {
    // 保留不可变路由和回送句柄，观察连接自行持有确权水位。
    Subscription(SceneRoute route, std::weak_ptr<ObserverReplication> observer,
                 SendFrame send, std::size_t phase)
        : m_route(std::move(route)),
          m_observer(std::move(observer)),
          m_send(std::move(send)),
          m_phase(phase) {}

    // 路由作废或事件缺失时通知原绑定一次。不能跨过缺口更新连续水位。
    void stale() {
      // 先使原观察对象失效，再允许订阅表移除此项，防止轮询重建旧订阅。
      if (auto observer = m_observer.lock()) observer->invalidateStream();
      if (!m_closed.exchange(true))
        ReplyReplicaStatus(m_send, 0, m_route.m_target.m_space,
                           wire::STATE_STALE_ROUTE);
    }

    SceneRoute m_route;                             // 该会话当前可信路由。
    std::weak_ptr<ObserverReplication> m_observer;  // 原观察连接的生命期。
    SendFrame m_send;                               // 对原路由的有界回送。
    const std::size_t m_phase;                     // 固定采样偏移，换人不改相位。
    std::atomic_bool m_pending{false};              // 仍有查询未完成。
    std::atomic_bool m_credited{false};             // 正在授额或消费一页事件。
    std::atomic<Id> m_ticket{0};                    // 回收订阅时取消最后一次额度。
    std::atomic_bool m_closed{false};               // Worker 已拒绝该路由。
  };

  // 持有订阅锁时清理失去观察者的项，避免旧连接占住新连接的额度。
  void prune() {
    std::erase_if(m_streams, [this](const auto& sub) {
      if (!sub->m_closed.load() && !sub->m_observer.expired()) return false;
      sub->m_closed.store(true);
      if (const auto ticket = sub->m_ticket.load())
        m_credits.take(ticket, sub->m_route.m_target.m_space);
      return true;
    });
  }

  // 只组装已认证的内网路由，姿态查询和事件额度共用同一份实体及会话代次。
  static wire::ObserverQuery Query(const SceneRoute& route, Id ticket) {
    const auto& binding = route.m_target.m_binding;
    wire::ObserverQuery query;
    query.set_query_id(ticket);
    query.set_space_id(route.m_target.m_space);
    query.set_worker_instance_id(route.m_worker);
    query.set_space_owner_epoch(route.m_ownerEpoch);
    query.set_entity_id(binding.m_entity);
    query.set_entity_generation(binding.m_generation);
    query.set_session_epoch(binding.m_sessionEpoch);
    return query;
  }

  // 整页在发送前核对连续性。公网发送受阻时，下一轮只从已成功入队处续取。
  static bool PushPage(const std::shared_ptr<Subscription>& sub, Id after,
                       const wire::ObserverView& view) {
    if (sub->m_closed.load()) return false;
    auto observer = sub->m_observer.lock();
    if (!observer) return false;
    if (view.status() == wire::STATE_STALE_ROUTE) sub->stale();
    if (view.status() != wire::STATE_AVAILABLE || !view.combat_events_size() ||
        view.poses_size() || view.threats_size() || view.page_index() ||
        view.page_count() > 1)
      return false;
    for (const auto& event : view.combat_events()) {
      if (event.space_id() != view.space_id() || !event.event_seq() ||
          event.publication().owner_epoch() != sub->m_route.m_ownerEpoch ||
          !event.publication().revision() ||
          event.publication().through_event() < event.event_seq() ||
          event.event_seq() != ++after) {
        sub->stale();
        return false;
      }
    }
    return observer->pushCombat(view, sub->m_send);
  }

  // 首次和失败后的额度由调度器轮转发起。收到连续页后在同一 TLS 接收回调
  // 中直接续发，此时尚不能重连。send 只做有界入队，不等待网络写入。
  std::size_t credit(const std::shared_ptr<Subscription>& sub,
                     std::size_t remaining) {
    auto observer = sub->m_observer.lock();
    if (!observer) return 0;
    std::lock_guard lock(m_submission);
    if (m_stopping || sub->m_closed.load() || sub->m_credited.exchange(true))
      return 0;
    const auto& route = sub->m_route;
    const auto space = route.m_target.m_space;
    const auto after = observer->combatAfter();
    auto complete = [this, weak = std::weak_ptr(sub), after](const auto& page) {
      auto active = weak.lock();
      if (!active) return;
      bool sent = false;
      try {
        sent = PushPage(active, after, page);
      } catch (...) {
        // 收包异常将由 TLS 关闭连接。此项已经出表，须在这里恢复重订资格。
        active->m_credited.store(false);
        throw;
      }
      active->m_credited.store(false);
      if (sent) credit(active, m_limits.m_queueBytes);
    };
    const auto ticket = m_credits.reserve(after, space, {}, std::move(complete));
    if (!ticket) {
      sub->m_credited.store(false);
      return 0;
    }
    sub->m_ticket.store(ticket);
    auto query = Query(route, ticket);
    query.set_combat_credit(true);
    query.set_combat_after(after);
    auto frame = EncodeFrame(wire::OBSERVER_QUERY, query.SerializeAsString());
    const auto size = frame.size() + STREAM_PREFIX_BYTES;
    if (!sub->m_closed.load() && size <= remaining &&
        m_client->send(std::move(frame)) == SendStatus::Queued) {
      m_credits.submitted(ticket);
      return size;
    }
    if (m_credits.take(ticket, space)) sub->m_credited.store(false);
    return 0;
  }

  // 每轮使用四分之一条数和字节，第一项可借用足够发送一帧的原连接预算。
  static constexpr std::size_t CREDIT_DIVISOR = 4;

  // 首次和失败后的额度单独轮转，不让反复收到忙状态的订阅长期挡住后续角色。
  void replenish(const std::vector<std::shared_ptr<Subscription>>& batch,
                 std::size_t& cursor, std::size_t stride, std::stop_token stop) {
    if (batch.empty()) return;
    const auto count =
        std::max<std::size_t>(1, m_limits.m_queueEntries / CREDIT_DIVISOR);
    auto bytes = m_limits.m_queueBytes / CREDIT_DIVISOR;
    std::size_t sent = 0;
    cursor %= batch.size();
    for (std::size_t i = 0; i < batch.size() && !stop.stop_requested(); ++i) {
      const auto& sub = batch[cursor];
      cursor = (cursor + 1) % batch.size();
      if (sub->m_closed.load() || sub->m_credited.load()) continue;
      const auto used = credit(sub, sent ? bytes : m_limits.m_queueBytes);
      if (!used || ++sent == count || used >= bytes) break;
      bytes -= used;
    }
    // 下一轮视野列表已向前轮转 stride 项，保持授额游标指向本轮最后一项之后。
    cursor = (cursor + batch.size() - stride) % batch.size();
  }

  // 每名观察者最多有一份未完成的视野查询。失败后保留已安装的完整视图。
  void sample(const std::shared_ptr<Subscription>& sub) {
    if (sub->m_closed.load() || sub->m_observer.expired() ||
        sub->m_pending.exchange(true)) return;
    fetch(0, sub->m_route, true, 0,
          [sub, limits = m_limits](const auto& view) {
            if (auto observer = sub->m_observer.lock();
                observer && !sub->m_closed.load()) {
              if (view.status() == wire::STATE_AVAILABLE &&
                  view.publication().owner_epoch() == sub->m_route.m_ownerEpoch &&
                  view.publication().revision()) {
                observer->publish({}, view, sub->m_send, &limits);
              } else if (view.status() == wire::STATE_STALE_ROUTE) {
                sub->stale();
              }
            }
            sub->m_pending.store(false);
          });
  }

  // 每个 Worker 连接共享一个调度器。分散网关和场景之间的观察请求，
  // 每个观察者仍每步获得一次机会。按绝对时刻等待，不累加上一组的耗时。
  void run(std::stop_token stop) {
    std::unique_lock lock(m_mutex);
    std::size_t credit_cursor = 0;
    std::array<std::vector<std::size_t>, VIEW_PHASES> phases;
    while (!stop.stop_requested()) {
      m_changed.wait(lock, stop, [&] { return !m_streams.empty(); });
      if (stop.stop_requested()) break;
      const auto start = Clock::now();
      prune();
      auto batch = m_streams;
      std::size_t stride = 0;
      if (batch.size() > 1) {
        // 一轮能覆盖全部订阅时，移动整个列表会让首尾始终不变。
        // 当容量不足时，下一轮仍从本轮首批额度之外的观察者开始。
        stride =
            batch.size() <= m_limits.m_queueEntries ? 1 : m_limits.m_queueEntries;
        std::rotate(m_streams.begin(), m_streams.begin() + stride,
                    m_streams.end());
      }
      lock.unlock();
      replenish(batch, credit_cursor, stride, stop);
      for (auto& group : phases) group.clear();
      for (std::size_t i = 0; i < batch.size(); ++i)
        phases[batch[i]->m_phase].push_back(i);
      for (std::size_t phase = 0; phase < phases.size(); ++phase) {
        if (phases[phase].empty()) continue;
        auto due = start + TICK_STEP * int(phase) / int(VIEW_PHASES);
        if (Clock::now() < due) {
          lock.lock();
          m_changed.wait_until(lock, stop, due, [] { return false; });
          lock.unlock();
        }
        if (stop.stop_requested()) return;
        for (auto index : phases[phase]) sample(batch[index]);
      }
      lock.lock();
      m_changed.wait_until(lock, stop, start + TICK_STEP, [] { return false; });
    }
  }

  // 两种观察协议都使用原路由和截止表。推流请求可以接收多页同 Tick 数据。
  void fetch(Id query_id, const SceneRoute& route, bool streaming,
             Id after, ObserverReply process) {
    const auto space = route.m_target.m_space;
    if (streaming) {
      process = AssembleObserverPages(std::move(process), m_pageBudget);
    }
    const auto ticket = m_views.reserve(query_id, space, {}, process);
    if (!ticket) {
      wire::ObserverView busy;
      busy.set_space_id(space);
      busy.set_status(wire::STATE_BUSY);
      process(busy);
      return;
    }
    auto query = Query(route, ticket);
    query.set_streaming(streaming);
    if (!streaming) query.set_combat_after(after);
    auto frame = EncodeFrame(wire::OBSERVER_QUERY, query.SerializeAsString());
    {
      std::lock_guard lock(m_submission);
      if (!m_stopping && m_client->send(std::move(frame)) == SendStatus::Queued) {
        m_views.submitted(ticket);
        return;
      }
    }
    if (m_views.take(ticket, space)) {
      wire::ObserverView busy;
      busy.set_space_id(space);
      busy.set_status(wire::STATE_BUSY);
      process(busy);
    }
  }

  // 回复类型和旧统计查询分开；超时不改变已确认的实体块。
  static void OnViewTimeout(const ReplyRoute& route, Id) {
    wire::ObserverView timeout;
    timeout.set_space_id(route.m_space);
    timeout.set_status(wire::STATE_UNKNOWN);
    route.m_observer(timeout);
  }

  // 超时返回空的未知状态，迟到的快照已失去回送资格。
  static void OnTimeout(const ReplyRoute& route, Id) {
    ReplyStateStatus(route.m_send, route.m_clientId, route.m_space,
                     wire::STATE_UNKNOWN);
  }

  // 仅在快照类型、状态和关联范围匹配的情况下消费在途查询。
  void receive(const WireBytes& bytes) {
    auto frame = DecodeFrame(bytes);
    if (frame && frame->message_type() == wire::OBSERVER_VIEW) {
      wire::ObserverView view;
      if (view.ParseFromString(frame->payload()) && view.query_id() &&
          wire::StateStatus_IsValid(view.status())) {
        if (view.combat_push()) {
          if (auto route = m_credits.take(view.query_id(), view.space_id()))
            route->m_observer(view);
          return;
        }
        const bool last =
            !view.page_count() || view.page_index() >= view.page_count() - 1;
        if (auto observer =
                m_views.take(view.query_id(), view.space_id(), {}, last)) {
          observer->m_observer(view);
        }
      }
      return;
    }
    wire::PublishedState state;
    if (frame && frame->message_type() == wire::PUBLISHED_STATE &&
        state.ParseFromString(frame->payload()) && state.query_id() &&
        wire::StateStatus_IsValid(state.status()) &&
        (state.status() != wire::STATE_AVAILABLE || state.server_tick())) {
      deliver(std::move(state));
    }
  }

  // 从内网查询号恢复原查询号；同一采样最多向原连接回送一次。
  void deliver(wire::PublishedState state) {
    if (auto observer = m_pending.take(state.query_id(), state.space_id())) {
      state.set_query_id(observer->m_clientId);
      SendState(observer->m_send, state, 0);
    }
  }

  NetLimits m_limits;  // 单连接发送预算与订阅容量。
  std::shared_ptr<ObserverPageBudget> m_pageBudget;  // 多页组装内存总限额。
  PendingReplies m_pending;             // 普通状态查询独享在途容量和截止调度。
  PendingReplies m_views;               // AOI 查询独立核算容量。
  PendingReplies m_credits;             // 一次性战斗页额度与确认水位。
  std::mutex m_submission;               // 视野查询和战斗授额入队、登记及撤回的同步。
  bool m_stopping = false;              // 停机后接收线程不再续发。
  std::unique_ptr<TlsClient> m_client;  // 优先关闭网络及其回调。
  std::mutex m_mutex;                   // 保护订阅清单及轮转起点。
  std::condition_variable_any m_changed;  // 空闲时等候首个订阅或停机。
  std::vector<std::shared_ptr<Subscription>> m_streams;  // 已协商的活动订阅。
  std::size_t m_nextPhase = 0;  // 在订阅锁内为新观察者轮转分配采样偏移。
  std::jthread m_scheduler;  // 先回收调度线程，再释放连接与在途表。
};

}  // namespace

ObserverReply AssembleObserverPages(
    ObserverReply complete, std::shared_ptr<ObserverPageBudget> budget) {
  auto assembly =
      std::make_shared<ViewAssembly>(std::move(complete), std::move(budget));
  return [assembly](const wire::ObserverView& page) { assembly->accept(page); };
}

std::unique_ptr<StateChannel> StartStateChannel(const GatewayNetwork& config,
                                                NetLimits limits) {
  return std::make_unique<SnapshotChannel>(config, limits);
}

void ReplyStateStatus(const SendFrame& reply, Id query_id, SpaceId space,
                      wire::StateStatus status) {
  wire::PublishedState state;
  state.set_query_id(query_id);
  state.set_space_id(space);
  state.set_status(status);
  SendState(reply, state, 0);
}

void ServeStateQuery(const wire::Envelope& envelope,
                     const std::string& instance,
                     const std::optional<SceneBinding>& fixture,
                     const GameWorker& worker, const SendFrame& send) {
  wire::StateQuery query;
  const bool parsed = query.ParseFromString(envelope.payload());
  wire::PublishedState state;
  state.set_query_id(query.query_id());
  state.set_space_id(query.space_id());
  if (!parsed || !query.query_id() || !fixture ||
      query.space_id() != fixture->m_space) {
    state.set_status(wire::STATE_REJECTED);
  } else if (query.worker_instance_id() != instance ||
             !query.space_owner_epoch() ||
             query.space_owner_epoch() != worker.ownerEpoch(query.space_id())) {
    state.set_status(wire::STATE_STALE_ROUTE);
  } else if (auto snapshot =
                 worker.snapshot(query.space_id(), query.space_owner_epoch())) {
    state.set_status(wire::STATE_AVAILABLE);
    state.set_server_tick(snapshot->m_tick);
    state.set_entities(snapshot->m_entities);
    state.set_inputs(snapshot->m_inputs);
    state.set_dispatched(snapshot->m_dispatched);
    state.set_result_commits(snapshot->m_resultCommits);
  } else {
    state.set_status(wire::STATE_STALE_ROUTE);
  }
  SendState(send, state, query.query_id());
}

void ServeObserverQuery(const wire::Envelope& envelope,
                        const std::string& instance, const GameWorker& worker,
                        const SendFrame& send) {
  wire::ObserverQuery query;
  const bool parsed = query.ParseFromString(envelope.payload());
  const EntityBinding binding{.m_entity = query.entity_id(),
                              .m_generation = query.entity_generation(),
                              .m_sessionEpoch = query.session_epoch()};
  wire::ObserverView view;
  view.set_query_id(query.query_id());
  view.set_space_id(query.space_id());
  if (!parsed || !query.query_id() || !binding.valid()) {
    view.set_status(wire::STATE_REJECTED);
  } else if (query.worker_instance_id() != instance ||
             !query.space_owner_epoch() ||
             query.space_owner_epoch() != worker.ownerEpoch(query.space_id())) {
    view.set_status(wire::STATE_STALE_ROUTE);
  } else if (auto sampled = worker.observe(
                 query.space_id(), binding, query.space_owner_epoch(),
                 query.streaming() ? MAX_STREAM_ENTITIES
                                   : MAX_OBSERVER_BLOCKS)) {
    if (sampled->m_busy ||
        sampled->m_entities.size() >
            static_cast<std::size_t>(query.streaming() ? MAX_STREAM_ENTITIES
                                                       : MAX_OBSERVER_BLOCKS)) {
      view.set_status(wire::STATE_BUSY);
    } else {
      view.set_status(wire::STATE_AVAILABLE);
      view.set_server_tick(sampled->m_tick);
      auto* publication = view.mutable_publication();
      publication->set_owner_epoch(query.space_owner_epoch());
      publication->set_revision(sampled->m_stateVersion);
      publication->set_logical_ms(sampled->m_logicalMs);
      publication->set_through_event(sampled->m_throughEvent);
      // 只有单次显式采样会附带历史。持续复制的事件仅由提交后的订阅推送。
      auto attach_events = [&] {
        if (query.streaming() || !sampled->m_combatEvents) return;
        const auto& history = *sampled->m_combatEvents;
        const auto after = query.combat_after();
        const auto first = history.m_first;
        const auto skip = after < first ? 0 : after - first + 1;
        if (skip >= history.m_events.size()) return;
        auto bytes = view.ByteSizeLong() + 32;
        std::size_t end = 0;
        for (auto i = skip; i < history.m_events.size(); ++i) {
          // 接收序号属于本观察者，先写进输出副本，再计算这条记录实际占用。
          auto* event = view.add_combat_events();
          CopyPublishedEvent(history.m_events, first, i, end, *event);
          bytes += event->ByteSizeLong() + 8;
          if (bytes > MAX_REALTIME_FRAME_BYTES) {
            view.mutable_combat_events()->RemoveLast();
            break;
          }
        }
      };
      if (query.streaming()) {
        const auto total = sampled->m_entities.size();
        view.set_page_count(std::max<std::size_t>(
            1, (total + MAX_OBSERVER_BLOCKS - 1) / MAX_OBSERVER_BLOCKS));
        view.set_total_entities(total);
        view.set_threat_overflow(sampled->m_threatOverflow);
        for (const auto& notice : sampled->m_threats) {
          auto* warning = view.add_threats();
          warning->set_source_entity_id(notice.m_source);
          warning->set_source_generation(notice.m_sourceGeneration);
          warning->set_request_id(notice.m_request);
          warning->set_action_id(notice.m_actionId);
          warning->set_created_tick(notice.m_createdTick);
          warning->set_impact_tick(notice.m_impactTick);
        }
      }
      // 仍以一次采样为单位。小视野直接使用 view，不为每个实体复制页头。
      std::vector<wire::ObserverView> pages;
      auto bytes = view.ByteSizeLong();
      for (const auto& entity : sampled->m_entities) {
        auto* pose = view.add_poses();
        pose->set_entity_id(entity.m_entity);
        pose->set_entity_generation(entity.m_generation);
        pose->set_life_id(entity.m_lifeId);
        pose->set_dead(entity.m_dead);
        pose->set_stagger_until_ms(entity.m_staggerUntilMs);
        const auto& action = entity.m_motionState;
        if (action.m_rootId) {
          auto* motion = pose->mutable_motion();
          motion->set_root_id(action.m_rootId);
          motion->set_start_ms(action.m_startMs);
          motion->set_next_ms(action.m_nextMs);
          motion->set_second_ms(action.m_secondMs);
          motion->set_end_ms(action.m_endMs);
          motion->set_dir_x(action.m_dirX);
          motion->set_dir_z(action.m_dirZ);
          motion->set_aim_pitch(action.m_aimPitch);
          motion->set_combo(action.m_combo);
          motion->set_hand_kind(action.m_handKind);
          motion->set_focused(action.m_focused);
          motion->set_charging(action.m_charging);
        }
        pose->set_x(entity.m_x);
        pose->set_y(entity.m_y);
        pose->set_z(entity.m_z);
        pose->set_health(entity.m_health);
        pose->set_nearby(entity.m_near);
        pose->set_distant(entity.m_distant);
        pose->set_action_id(entity.m_actionId);
        if (FootEnabled()) {
          auto& state = entity.m_foot;
          auto* foot = pose->mutable_foot();
          foot->set_yaw(state.m_yaw);
          foot->set_pitch(state.m_pitch);
          foot->set_flags(state.m_flags);
          foot->set_control(state.m_control);
          foot->set_deadline_unix_ms(state.m_deadline);
          foot->set_target_id(state.m_target);
          foot->set_progress_ms(state.m_progress);
          foot->set_interaction(state.m_interaction);
          foot->set_map_version(state.m_mapVersion);
          foot->set_seat(state.m_seat);
          if (state.m_vehicle) *foot->mutable_vehicle() = *state.m_vehicle;
        }
        pose->set_death_pending(entity.m_deathPending);
        if (entity.m_entity == binding.m_entity &&
            entity.m_generation == binding.m_generation) {
          pose->set_resource(entity.m_resource);
          pose->set_last_input_seq(entity.m_lastInputSeq);
        }
        if (!query.streaming()) continue;
        // 每份位姿最多附加 1 字节字段号和 3 字节长度。另留 32 字节
        // 给实时信封及最终分页编号，超过时从本实体开始下一页。
        const auto cost = pose->ByteSizeLong() + 4;
        if (view.poses_size() > 1 &&
            (view.poses_size() > MAX_OBSERVER_BLOCKS ||
             bytes + cost + 32 > MAX_REALTIME_FRAME_BYTES)) {
          auto& previous = pages.emplace_back();
          previous.Swap(&view);
          view.set_query_id(query.query_id());
          view.set_space_id(query.space_id());
          view.set_status(wire::STATE_AVAILABLE);
          view.set_server_tick(sampled->m_tick);
          view.set_total_entities(previous.total_entities());
          *view.mutable_publication() = previous.publication();
          bytes = view.ByteSizeLong();
          view.mutable_poses()->AddAllocated(
              previous.mutable_poses()->ReleaseLast());
        }
        bytes += cost;
      }
      if (!pages.empty()) {
        unsigned index = 0;
        for (auto& page : pages) {
          page.set_page_count(pages.size() + 1);
          page.set_page_index(index++);
          if (send(EncodeFrame(wire::OBSERVER_VIEW, page.SerializeAsString()),
                   {}) != SendStatus::Queued)
            return;
        }
        view.set_page_count(pages.size() + 1);
        view.set_page_index(index);
      }
      attach_events();
    }
  } else {
    view.set_status(wire::STATE_STALE_ROUTE);
  }
  send(EncodeFrame(wire::OBSERVER_VIEW, view.SerializeAsString()), {});
}

}  // namespace pop
