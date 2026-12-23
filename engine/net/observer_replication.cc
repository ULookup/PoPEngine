// 在权威 AOI 采样与公网传输之间维护每连接的独立实体块和确认水位。
#include "engine/net/observer_replication.h"

#include <map>
#include <optional>

#include "engine/core/log.h"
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

void ObserverReplication::publishCombat(const wire::ObserverView& view,
                                         const SendFrame& send) {
  if (!m_owner.valid()) return;
  Id last = combatAfter();
  // 事件来自观察历史，不能证明它比本人的最新私有快照更新。与动作回执
  // 共用可靠流并保持顺序，但不能仅因附近有人出招就替换待发的本人快照。
  for (const auto& event : view.combat_events()) {
    if (event.event_seq() <= last) continue;
    if (event.space_id() != view.space_id()) return;
    auto bytes = EncodeFrame(wire::COMBAT_EVENT, event.SerializeAsString());
    if (bytes.empty() || send(std::move(bytes), {}) != SendStatus::Queued)
      return;
    if (event.event_seq() != last + 1) {
      LOG_INFO("event=combat_history_gap space={} entity={} session={} "
               "expected={} resumed={}",
               view.space_id(), m_owner.m_entity, m_owner.m_sessionEpoch,
               last + 1, event.event_seq());
    }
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
      publishCombat(view, send);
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
        slot.m_base.entity_generation() != pose->entity_generation()) {
      slot = Slot{};
      slot.m_visibility = ++m_sequence;
    }
    if (!slot.m_snapshot) {
      slot.m_base = *pose;
      slot.m_snapshot = ++m_sequence;
      slot.m_baseTick = m_tick;
    }
    slot.m_fine = true;
    slot.m_health = pose->health();
    slot.m_deathPending = pose->death_pending();
  }

  const auto own = m_slots.find(m_owner.m_entity);
  m_controlReady =
      own != m_slots.end() && visible.contains(m_owner.m_entity) &&
      own->second.m_base.entity_generation() == m_owner.m_generation &&
      own->second.m_installed;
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
