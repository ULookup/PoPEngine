// 在独立的 mTLS 连接上交换整步统计与可信观察者的可见集合，按请求号回送。
#include "engine/net/state_channel.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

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
    if (!page.server_tick() || page.poses_size() > MAX_OBSERVER_BLOCKS)
      return false;
    if (!page.page_count()) return !m_pages && !page.page_index();
    if (page.total_entities() > MAX_STREAM_ENTITIES ||
        page.page_index() != m_pages ||
        page.page_count() !=
            std::max(1u, (page.total_entities() + MAX_OBSERVER_BLOCKS - 1) /
                             MAX_OBSERVER_BLOCKS) ||
        page.page_index() >= page.page_count())
      return false;
    if (m_pages &&
        (page.query_id() != m_view.query_id() ||
         page.space_id() != m_view.space_id() ||
         page.server_tick() != m_view.server_tick() ||
         page.total_entities() != m_view.total_entities() ||
         page.page_count() != m_view.page_count() || page.threats_size() ||
         page.combat_events_size()))
      return false;
    const auto remaining =
        page.total_entities() - m_pages * MAX_OBSERVER_BLOCKS;
    if (page.poses_size() !=
        static_cast<int>(std::min<unsigned>(remaining, MAX_OBSERVER_BLOCKS)))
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
  // 打开到已配置 Worker 的第二条长连接，仅接收此连接上的快照答复。
  SnapshotChannel(const GatewayNetwork& config, NetLimits limits)
      : m_limits(limits),
        m_pageBudget(std::make_shared<ObserverPageBudget>(limits.m_queueBytes)),
        m_pending(limits, OnTimeout),
        m_views(limits, OnViewTimeout),
        m_client(StartTlsClient(
            config.m_scene, config.m_internalTls, limits,
            [this](WireBytes bytes, SendFrame) { receive(bytes); })),
        m_scheduler([this](std::stop_token stop) { run(stop); }) {}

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
    std::erase_if(m_streams, [](const auto& s) {
      return s->m_closed.load() || s->m_observer.expired();
    });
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
          std::make_shared<Subscription>(route, observer, reply));
      m_changed.notify_one();
    }
  }

 private:
  // 同一观察者最多有一个在途快照查询，连接慢时跳过本轮采样。
  struct Subscription {
    // 保留不可变路由和回送句柄，观察连接自行持有确权水位。
    Subscription(SceneRoute route, std::weak_ptr<ObserverReplication> observer,
                 SendFrame send)
        : m_route(std::move(route)),
          m_observer(std::move(observer)),
          m_send(std::move(send)) {}
    SceneRoute m_route;                             // 该会话当前可信路由。
    std::weak_ptr<ObserverReplication> m_observer;  // 原观察连接的生命期。
    SendFrame m_send;                               // 对原路由的有界回送。
    std::atomic_bool m_pending{false};              // 仍有查询未完成。
    std::atomic_bool m_closed{false};               // Worker 已拒绝该路由。
  };

  // 每个 Worker 连接共享一个调度器。先轮转起点，再逐个发起有界采样。
  void run(std::stop_token stop) {
    std::unique_lock lock(m_mutex);
    while (!stop.stop_requested()) {
      m_changed.wait(lock, stop, [&] { return !m_streams.empty(); });
      if (stop.stop_requested()) break;
      const auto next = Clock::now() + TICK_STEP;
      std::erase_if(m_streams, [](const auto& s) {
        return s->m_closed.load() || s->m_observer.expired();
      });
      auto batch = m_streams;
      if (batch.size() > 1) {
        // 一轮能覆盖全部订阅时，移动整个列表会让首尾始终不变。
        // 当容量不足时，下一轮仍从本轮首批额度之外的观察者开始。
        const auto stride =
            batch.size() <= m_limits.m_queueEntries ? 1 : m_limits.m_queueEntries;
        std::rotate(m_streams.begin(), m_streams.begin() + stride,
                    m_streams.end());
      }
      lock.unlock();
      for (const auto& sub : batch) {
        if (sub->m_pending.exchange(true)) continue;
        const auto consumer = sub->m_observer.lock();
        if (!consumer) continue;
        fetch(0, sub->m_route, true, consumer->combatAfter(),
              [sub, limits = m_limits](const auto& view) {
                if (auto observer = sub->m_observer.lock()) {
                  if (view.status() == wire::STATE_AVAILABLE) {
                    observer->publish({}, view, sub->m_send, &limits);
                  } else if (view.status() == wire::STATE_STALE_ROUTE) {
                    ReplyReplicaStatus(sub->m_send, 0,
                                       sub->m_route.m_target.m_space,
                                       view.status());
                    sub->m_closed.store(true);
                  }
                }
                sub->m_pending.store(false);
              });
      }
      lock.lock();
      m_changed.wait_until(lock, stop, next, [] { return false; });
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
    const auto& binding = route.m_target.m_binding;
    wire::ObserverQuery query;
    query.set_query_id(ticket);
    query.set_space_id(space);
    query.set_worker_instance_id(route.m_worker);
    query.set_space_owner_epoch(route.m_ownerEpoch);
    query.set_entity_id(binding.m_entity);
    query.set_entity_generation(binding.m_generation);
    query.set_session_epoch(binding.m_sessionEpoch);
    query.set_streaming(streaming);
    query.set_combat_after(after);
    const auto status = m_client->send(
        EncodeFrame(wire::OBSERVER_QUERY, query.SerializeAsString()));
    if (status != SendStatus::Queued && m_views.take(ticket, space)) {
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
  std::unique_ptr<TlsClient> m_client;  // 优先关闭网络及其回调。
  std::mutex m_mutex;                   // 保护订阅清单及轮转起点。
  std::condition_variable_any m_changed;  // 空闲时等候首个订阅或停机。
  std::vector<std::shared_ptr<Subscription>> m_streams;  // 已协商的活动订阅。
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
      // 事件只随首页返回。先为这一页的已编码位姿及信封留足空间，余下
      // 的事件按序续取，不用一次查询的字节上限裁掉已判定的命中。
      auto attach_events = [&] {
        if (view.page_index() || sampled->m_combatEvents.empty()) return;
        auto bytes = view.ByteSizeLong() + 32;
        for (const auto& event : sampled->m_combatEvents) {
          if (event->event_seq() <= query.combat_after()) continue;
          bytes += event->ByteSizeLong() + 8;
          if (bytes > MAX_REALTIME_FRAME_BYTES) break;
          *view.add_combat_events() = *event;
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
      for (const auto& entity : sampled->m_entities) {
        if (view.poses_size() == MAX_OBSERVER_BLOCKS) {
          attach_events();
          if (send(EncodeFrame(wire::OBSERVER_VIEW, view.SerializeAsString()),
                   {}) != SendStatus::Queued)
            return;
          view.clear_poses();
          view.clear_threats();
          view.clear_combat_events();
          view.set_page_index(view.page_index() + 1);
        }
        auto* pose = view.add_poses();
        pose->set_entity_id(entity.m_entity);
        pose->set_entity_generation(entity.m_generation);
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
      }
      attach_events();
    }
  } else {
    view.set_status(wire::STATE_STALE_ROUTE);
  }
  send(EncodeFrame(wire::OBSERVER_VIEW, view.SerializeAsString()), {});
}

}  // namespace pop
