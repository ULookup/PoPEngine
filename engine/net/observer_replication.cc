// 在权威 AOI 采样与公网传输之间维护每连接的独立实体块和确认水位。
#include "engine/net/observer_replication.h"

#include <array>
#include <map>
#include <optional>

#include "engine/net/observer_trace.h"
#include "engine/net/wire_frame.h"

namespace pop {
namespace {

// 单块完整基线与移除走可靠流，增量在同一连接内按实体替换。
SendStatus SendBlock(const SendFrame& send, const wire::ReplicaBlock& block) {
  std::optional<Id> key;
  if (block.kind() == wire::BLOCK_DELTA) {
    key = block.entity_id();
  }
  return send(EncodeFrame(wire::REPLICA_BLOCK, block.SerializeAsString()), key);
}

}  // namespace

void ReplyReplicaStatus(const SendFrame& send, Id query, SpaceId space,
                        wire::StateStatus status, Tick tick) {
  wire::ReplicaBlock block;
  block.set_query_id(query);
  block.set_space_id(space);
  block.set_status(status);
  block.set_server_tick(tick);
  SendBlock(send, block);
}

void ObserverReplication::acceptFeedback(const ReplicationRequest& request) {
  for (const auto& ack : request.m_feedback) {
    auto it = m_slots.find(ack.entity_id());
    if (it == m_slots.end() ||
        it->second.m_visibility != ack.visibility_seq()) {
      continue;
    }
    auto& slot = it->second;
    if (ack.rebuild()) {
      // 待确认的基线会原样重发；已确认的基线则在最新快照上重建。
      if (slot.m_installed && !slot.m_removed &&
          ack.snapshot_id() == slot.m_snapshot) {
        slot.m_snapshot = 0;
        slot.m_sent = false;
        slot.m_installed = false;
      }
    } else if (slot.m_sent && ack.snapshot_id() == slot.m_snapshot) {
      if (slot.m_removed) {
        m_slots.erase(it);
      } else {
        slot.m_installed = true;
      }
    }
  }
}

void ObserverReplication::updateControl(bool visible, ControlState waiting) {
  auto state = ControlState::AwaitingBaseline;
  const auto own = m_slots.find(m_owner.m_entity);
  if (visible && own != m_slots.end() && !own->second.m_removed &&
      own->second.m_base.entity_generation() == m_owner.m_generation) {
    const auto& slot = own->second;
    if (slot.m_installed) {
      state = ControlState::Ready;
    } else if (slot.m_snapshot && waiting == ControlState::DeathBaseline &&
               slot.m_health == 0 && !slot.m_deathPending) {
      state = ControlState::DeathBaseline;
    } else if (slot.m_snapshot && waiting == ControlState::DeathPending &&
               slot.m_deathPending) {
      state = ControlState::DeathPending;
    }
  }
  m_control.store(state);
}

bool ObserverReplication::pushCombat(const wire::ObserverView& view,
                                      const SendFrame& send) {
  std::lock_guard lock(m_mutex);
  if (streamStale() || !streaming() || !m_owner.valid() || !view.combat_push() ||
      view.status() != wire::STATE_AVAILABLE || !view.combat_events_size())
    return false;
  // 已经到达的连续事件共用一次发送入口。每条仍有自己的原协议
  // 长度前缀和序号，TLS 与 QUIC 都按帧数及实际字节计费，不等凑批。
  auto* trace = ObserverTrace::Get();
  const Id received = trace ? ObserverTrace::Micros() : 0;
  constexpr std::size_t WRITE_BYTES = 16 * 1024;
  constexpr std::size_t WRITE_FRAMES = 32;
  std::array<std::size_t, WRITE_FRAMES> sizes{};
  WireBytes joined;
  int i = 0;
  while (i < view.combat_events_size() &&
         view.combat_events(i).event_seq() <= combatAfter()) ++i;
  while (i < view.combat_events_size()) {
    const auto after = combatAfter();
    const auto& first = view.combat_events(i);
    if (first.event_seq() != after + 1 || first.space_id() != view.space_id())
      return false;
    joined.clear();
    std::size_t count = 0;
    while (i + int(count) < view.combat_events_size() && count < WRITE_FRAMES) {
      const auto& event = view.combat_events(i + int(count));
      if (event.event_seq() != after + count + 1 ||
          event.space_id() != view.space_id()) return false;
      auto body = EncodeFrame(wire::COMBAT_EVENT, event.SerializeAsString());
      if (body.empty()) return false;
      if (joined.size() + STREAM_PREFIX_BYTES + body.size() > WRITE_BYTES) break;
      sizes[count++] = body.size();
      for (int shift : {24, 16, 8, 0})
        joined.push_back(static_cast<std::uint8_t>(body.size() >> shift));
      joined.insert(joined.end(), body.begin(), body.end());
    }
    SendOptions options;
    options.m_rejectFull = true;
    options.m_streamFrames = count;
    const auto status = count ? send(std::move(joined), options)
                              : SendStatus::TooLarge;
    if (status != SendStatus::Queued) {
      if (status != SendStatus::Full && status != SendStatus::TooLarge)
        return false;
      // 大帧或只剩少量空间时，仍按第一个未确认的原事件争取前进。
      auto body = EncodeFrame(wire::COMBAT_EVENT, first.SerializeAsString());
      sizes[0] = body.size();
      if (body.empty()) return false;
      options.m_streamFrames = 0;
      if (body.size() + STREAM_PREFIX_BYTES <= MAX_REALTIME_FRAME_BYTES) {
        body = EncodeStreamFrame(body);
        options.m_streamFrames = 1;
      }
      if (send(std::move(body), options) != SendStatus::Queued)
        return false;
      count = 1;
    }
    m_combatAfter.store(after + count);
    if (trace) {
      for (std::size_t k = 0; k < count; ++k)
        trace->queued(view, m_owner, view.combat_events(i + int(k)), received,
                      sizes[k]);
    }
    i += int(count);
  }
  return true;
}

void ObserverReplication::publishCombat(const wire::ObserverView& view,
                                         const SendFrame& send) {
  if (!m_owner.valid()) return;
  Id last = combatAfter();
  auto* trace = ObserverTrace::Get();
  const Id received = trace ? ObserverTrace::Micros() : 0;
  // 事件来自观察历史，不能证明它比本人的最新私有快照更新。与动作回执
  // 共用可靠流并保持顺序，但不能仅因附近有人出招就替换待发的本人快照。
  for (const auto& event : view.combat_events()) {
    if (event.event_seq() <= last) continue;
    if (event.space_id() != view.space_id() || event.event_seq() != last + 1)
      return;
    auto bytes = EncodeFrame(wire::COMBAT_EVENT, event.SerializeAsString());
    const auto size = bytes.size();
    if (bytes.empty() || send(std::move(bytes), {}) != SendStatus::Queued)
      return;
    if (trace) trace->queued(view, m_owner, event, received, size);
    last = event.event_seq();
    m_combatAfter.store(last);
  }
}

void ObserverReplication::publish(const ReplicationRequest& request,
                                  const wire::ObserverView& view,
                                  const SendFrame& send,
                                  const NetLimits* stream_limits) {
  std::lock_guard lock(m_mutex);
  if (stream_limits) {
    if (view.status() == wire::STATE_AVAILABLE && view.server_tick() &&
        view.server_tick() >= m_tick && view.poses_size() <= MAX_STREAM_ENTITIES) {
      publishStream(view, send, *stream_limits);
    }
    return;
  }
  if (m_streaming.load()) {
    ReplyReplicaStatus(send, request.m_queryId, view.space_id(),
                       wire::STATE_AVAILABLE, m_tick);
    return;
  }
  if (view.status() != wire::STATE_AVAILABLE) {
    ReplyReplicaStatus(send, request.m_queryId, view.space_id(), view.status());
    return;
  }
  if (!view.server_tick() || view.server_tick() < m_tick ||
      view.poses_size() > MAX_OBSERVER_BLOCKS) {
    ReplyReplicaStatus(send, request.m_queryId, view.space_id(),
                       wire::STATE_BUSY);
    return;
  }
  m_tick = view.server_tick();
  publishCombat(view, send);
  acceptFeedback(request);

  std::map<Id, const wire::VisiblePose*> visible;
  for (const auto& pose : view.poses()) {
    visible.emplace(pose.entity_id(), &pose);
  }
  for (const auto& [id, pose] : visible) {
    auto it = m_slots.find(id);
    if (it == m_slots.end()) {
      // 慢观察者先收齐待确认的移除，释放空间后下一次采样再创建。
      if (m_slots.size() >= MAX_OBSERVER_BLOCKS) {
        continue;
      }
      it = m_slots.try_emplace(id).first;
    }
    auto& slot = it->second;
    if (slot.m_removed ||
        slot.m_base.entity_generation() != pose->entity_generation() ||
        slot.m_base.life_id() != pose->life_id() ||
        slot.m_base.dead() != pose->dead()) {
      slot = Slot{};
      slot.m_visibility = ++m_sequence;
    }
    if (!slot.m_snapshot) {
      slot.m_base = *pose;
      *slot.m_base.mutable_publication() = view.publication();
      slot.m_snapshot = ++m_sequence;
      slot.m_baseTick = m_tick;
    }
    slot.m_fine = true;
    slot.m_health = pose->health();
    slot.m_deathPending = pose->death_pending();
  }

  updateControl(visible.contains(m_owner.m_entity), ControlState::AwaitingBaseline);
  if (m_slots.empty()) {
    ReplyReplicaStatus(send, request.m_queryId, view.space_id(),
                       wire::STATE_AVAILABLE, m_tick);
    return;
  }
  for (auto& [id, slot] : m_slots) {
    wire::ReplicaBlock block;
    block.set_query_id(request.m_queryId);
    block.set_space_id(view.space_id());
    block.set_status(wire::STATE_AVAILABLE);
    block.set_server_tick(m_tick);
    block.set_entity_id(id);
    block.set_entity_generation(slot.m_base.entity_generation());
    block.set_visibility_seq(slot.m_visibility);
    block.set_block_count(m_slots.size());
    const auto current = visible.find(id);
    if (current == visible.end()) {
      if (!slot.m_removed) {
        slot.m_removed = true;
        slot.m_sent = false;
        slot.m_installed = false;
        slot.m_snapshot = ++m_sequence;
      }
      block.set_kind(wire::BLOCK_REMOVE);
      *block.mutable_publication() = view.publication();
      block.set_snapshot_id(slot.m_snapshot);
    } else if (!slot.m_installed) {
      block.set_kind(wire::BLOCK_BASELINE);
      block.set_snapshot_id(slot.m_snapshot);
      block.set_x(slot.m_base.x());
      block.set_y(slot.m_base.y());
      block.set_z(slot.m_base.z());
    } else {
      const auto& pose = *current->second;
      block.set_kind(wire::BLOCK_DELTA);
      block.set_snapshot_id(++m_sequence);
      block.set_baseline_id(slot.m_snapshot);
      block.set_x(pose.x() - slot.m_base.x());
      block.set_y(pose.y() - slot.m_base.y());
      block.set_z(pose.z() - slot.m_base.z());
    }
    if (current != visible.end()) {
      const bool baseline = block.kind() == wire::BLOCK_BASELINE;
      const auto& pose = baseline ? slot.m_base : *current->second;
      *block.mutable_publication() =
          baseline ? pose.publication() : view.publication();
      block.set_life_id(pose.life_id());
      block.set_dead(pose.dead());
      block.set_stagger_until_ms(pose.stagger_until_ms());
      block.set_action_id(pose.action_id());
      if (pose.has_motion()) *block.mutable_motion() = pose.motion();
      block.set_pose_tick(baseline ? slot.m_baseTick : m_tick);
      block.set_health(pose.health());
      if (pose.has_foot()) *block.mutable_foot() = pose.foot();
      block.set_death_pending(pose.death_pending());
      block.set_resource(pose.resource());
      block.set_last_input_seq(pose.last_input_seq());
    }
    const auto status = SendBlock(send, block);
    if (block.kind() != wire::BLOCK_DELTA && status == SendStatus::Queued) {
      slot.m_sent = true;
    }
  }
}

}  // namespace pop
