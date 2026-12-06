// 在独立的 mTLS 连接上交换整步统计与可信观察者的可见集合，按请求号回送。
#include "engine/net/state_channel.h"

#include <utility>

#include "engine/net/observer_replication.h"
#include "engine/net/pending_replies.h"
#include "engine/net/tls_transport.h"
#include "engine/net/wire_frame.h"
#include "services/game_worker.h"

namespace pop {
namespace {

// 用替换键向具体连接投递普通状态。跨网关共用的内网连接按查询号隔离，
// 单个观察者的公网连接则可合并同一 Space 的旧采样。
void SendState(const SendFrame& send, const wire::PublishedState& state,
               Id replace_key) {
  send(EncodeFrame(wire::PUBLISHED_STATE, state.SerializeAsString()),
       replace_key);
}

// 采样通道单独核算等待数，关闭时先停网络回调，再结束计时线程。
class SnapshotChannel final : public StateChannel {
 public:
  // 打开到已配置 Worker 的第二条长连接，仅接收此连接上的快照答复。
  SnapshotChannel(const GatewayNetwork& config, NetLimits limits)
      : m_pending(limits, OnTimeout),
        m_views(limits, OnViewTimeout),
        m_client(StartTlsClient(
            config.m_scene, config.m_internalTls, limits,
            [this](WireBytes bytes, SendFrame) { receive(bytes); })) {}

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
    const auto space = route.m_target.m_space;
    auto process = [observer = std::move(observer),
                    request = std::move(request),
                    reply](const wire::ObserverView& view) {
      observer->publish(request, view, reply);
    };
    const auto ticket =
        m_views.reserve(query_id, space, reply, std::move(process));
    if (!ticket) {
      ReplyReplicaStatus(reply, query_id, space, wire::STATE_BUSY);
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
    const auto status = m_client->send(
        EncodeFrame(wire::OBSERVER_QUERY, query.SerializeAsString()));
    if (status != SendStatus::Queued && m_views.take(ticket, space)) {
      ReplyReplicaStatus(reply, query_id, space, wire::STATE_BUSY);
    }
  }

 private:
  // 回复类型和旧统计查询分开；超时不改变已确认的实体块。
  static void OnViewTimeout(const ReplyRoute& route, Id) {
    ReplyReplicaStatus(route.m_send, route.m_clientId, route.m_space,
                       wire::STATE_UNKNOWN);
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
        if (auto observer = m_views.take(view.query_id(), view.space_id())) {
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

  PendingReplies m_pending;             // 普通状态查询独享在途容量和截止调度。
  PendingReplies m_views;               // AOI 查询独立核算容量。
  std::unique_ptr<TlsClient> m_client;  // 优先关闭网络及其回调。
};

}  // namespace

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
  } else if (auto sampled = worker.observe(query.space_id(), binding,
                                           query.space_owner_epoch())) {
    if (sampled->m_busy || sampled->m_entities.size() > MAX_OBSERVER_BLOCKS) {
      view.set_status(wire::STATE_BUSY);
    } else {
      view.set_status(wire::STATE_AVAILABLE);
      view.set_server_tick(sampled->m_tick);
      for (const auto& entity : sampled->m_entities) {
        auto* pose = view.add_poses();
        pose->set_entity_id(entity.m_entity);
        pose->set_entity_generation(entity.m_generation);
        pose->set_x(entity.m_x);
        pose->set_y(entity.m_y);
        pose->set_z(entity.m_z);
        pose->set_health(entity.m_health);
        if (entity.m_entity == binding.m_entity &&
            entity.m_generation == binding.m_generation) {
          pose->set_resource(entity.m_resource);
          pose->set_last_input_seq(entity.m_lastInputSeq);
        }
      }
    }
  } else {
    view.set_status(wire::STATE_STALE_ROUTE);
  }
  send(EncodeFrame(wire::OBSERVER_VIEW, view.SerializeAsString()), {});
}

}  // namespace pop
