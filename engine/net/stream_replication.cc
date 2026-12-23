// 在 Gateway 按观察者独立调度可靠预警、生命周期和可替换位姿。采样只读权威结果。
#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <tuple>
#include <vector>

#include "engine/core/log.h"
#include "engine/net/observer_replication.h"
#include "engine/net/wire_frame.h"

namespace pop {
namespace {

constexpr Tick ORDINARY_INTERVAL = 2;  // 20 Hz 场景中的 10 Hz 普通发布机会。
constexpr Tick DISTANT_INTERVAL = 10;  // 远景每半秒获得一次粗位姿发送资格。
constexpr Tick RETRY_INTERVAL = 20;    // 未确认的可靠基线每秒可原样重发。

// 本轮候选仅引用本次快照；同档按上次实际发送时间调度，再用实体身份打破平局。
struct Candidate {
  int m_order;                     // 越小越先选取。
  Tick m_previous;                 // 最近一次入队的采样步。
  Id m_entity;                     // 本实体的可见槽。
  const wire::VisiblePose* m_now;  // 空值表示移除。
};

// 远景保留实体身份、动作和粗位置，增量以客户端实际安装的基线为参照。
float SampleCoordinate(float value, bool fine) {
  return fine ? value : std::round(value);
}

}  // namespace

void ObserverReplication::configureStream(const ReplicationRequest& request) {
  std::lock_guard lock(m_mutex);
  if (m_streaming.load() && request.m_queryId <= m_controlId) return;
  m_streaming.store(true);
  m_controlId = request.m_queryId;
  m_focus = request.m_focus;
  m_focusGeneration = request.m_focusGeneration;
  acceptFeedback(request);
  const auto own = m_slots.find(m_owner.m_entity);
  m_controlReady.store(own != m_slots.end() && own->second.m_installed &&
                       !own->second.m_removed &&
                       own->second.m_base.entity_generation() ==
                           m_owner.m_generation);
}

void ObserverReplication::publishStream(const wire::ObserverView& view,
                                        const SendFrame& send,
                                        const NetLimits& limits) {
  const Tick now = view.server_tick();
  const bool ordinary =
      !m_lastOrdinary || now - m_lastOrdinary >= ORDINARY_INTERVAL;
  if (ordinary) m_lastOrdinary = now;
  m_tick = now;

  // 生命周期和预警共享本轮有限入队额度，至少为积压状态留下下一轮机会。
  std::size_t entries = std::max<std::size_t>(1, limits.m_queueEntries / 4);
  std::size_t remaining = std::max<std::size_t>(1, limits.m_queueBytes / 4);
  std::set<WarningKey> live_warnings;
  std::set<std::pair<Id, Id>> urgent_sources;
  auto warn = [&](wire::ReplicaWarning warning) {
    if (!entries) return false;
    warning.set_space_id(view.space_id());
    warning.set_server_tick(now);
    auto bytes =
        EncodeFrame(wire::REPLICA_WARNING, warning.SerializeAsString());
    const auto size = bytes.size();
    if (size > remaining || send(std::move(bytes), {}) != SendStatus::Queued)
      return false;
    m_periodBytes += size;
    remaining -= size;
    --entries;
    return true;
  };
  std::size_t unsent = 0;
  for (const auto& notice : view.threats()) {
    const WarningKey key{notice.source_entity_id(), notice.source_generation(),
                         notice.request_id()};
    if (notice.impact_tick() >= now)
      urgent_sources.emplace(notice.source_entity_id(),
                             notice.source_generation());
    live_warnings.insert(key);
    if (!m_warnings.contains(key)) ++unsent;
  }
  const bool overflow = view.threat_overflow() || unsent > entries;
  if (overflow && !m_warnedOverflow) {
    wire::ReplicaWarning fallback;
    fallback.set_overflow(true);
    m_warnedOverflow = warn(std::move(fallback));
  } else if (!overflow) {
    m_warnedOverflow = false;
  }
  for (const auto& notice : view.threats()) {
    const WarningKey key{notice.source_entity_id(), notice.source_generation(),
                         notice.request_id()};
    if (!m_warnings.contains(key) && warn(notice)) m_warnings.insert(key);
  }
  std::erase_if(m_warnings,
                [&](const auto& key) { return !live_warnings.contains(key); });

  std::map<Id, const wire::VisiblePose*> visible;
  for (const auto& pose : view.poses())
    visible.emplace(pose.entity_id(), &pose);
  for (const auto& [id, pose] : visible) {
    if (m_slots.size() >= MAX_STREAM_ENTITIES && !m_slots.contains(id))
      continue;
    auto& slot = m_slots[id];
    if (slot.m_removed ||
        slot.m_base.entity_generation() != pose->entity_generation()) {
      slot = Slot{};
      slot.m_visibility = ++m_sequence;
      slot.m_seen = now;
    }
    const bool priority =
        id == m_owner.m_entity || pose->nearby() ||
        (id == m_focus && pose->entity_generation() == m_focusGeneration) ||
        urgent_sources.contains({id, pose->entity_generation()});
    const bool fine = priority || !pose->distant();
    const bool promoted =
        (priority && !slot.m_priority) || (fine && !slot.m_fine);
    const bool died = slot.m_health > 0 && pose->health() <= 0;
    if (!slot.m_snapshot || promoted || died ||
        slot.m_deathPending != pose->death_pending() ||
        (!slot.m_installed && slot.m_fine != fine)) {
      slot.m_base = *pose;
      slot.m_base.set_x(SampleCoordinate(pose->x(), fine));
      slot.m_base.set_y(SampleCoordinate(pose->y(), fine));
      slot.m_base.set_z(SampleCoordinate(pose->z(), fine));
      slot.m_baseTick = now;
      slot.m_snapshot = ++m_sequence;
      slot.m_installed = false;
      slot.m_sent = false;
      slot.m_lastSent = 0;
    }
    slot.m_priority = priority;
    slot.m_fine = fine;
    slot.m_health = pose->health();
    slot.m_deathPending = pose->death_pending();
  }

  const auto own = m_slots.find(m_owner.m_entity);
  m_controlReady.store(
      own != m_slots.end() && visible.contains(m_owner.m_entity) &&
      own->second.m_installed &&
      own->second.m_base.entity_generation() == m_owner.m_generation);
  std::vector<Candidate> candidates;
  for (auto& [id, slot] : m_slots) {
    auto it = visible.find(id);
    const auto* pose = it == visible.end() ? nullptr : it->second;
    if (!pose && !slot.m_removed) {
      slot.m_removed = true;
      slot.m_installed = false;
      slot.m_sent = false;
      slot.m_snapshot = ++m_sequence;
    }
    const Tick previous = slot.m_lastSent ? slot.m_lastSent : slot.m_seen;
    const auto age = now - previous;
    int order;
    if (!slot.m_installed) {
      if (slot.m_sent && age < RETRY_INTERVAL) continue;
      order = id == m_owner.m_entity || !pose || slot.m_priority ||
                      slot.m_health <= 0 || slot.m_deathPending
                  ? 0
                  : (age >= RETRY_INTERVAL ? 1 : 3);
    } else {
      const Tick interval = slot.m_fine ? ORDINARY_INTERVAL : DISTANT_INTERVAL;
      if (slot.m_priority ? !age : (!ordinary || age < interval)) continue;
      order = age >= RETRY_INTERVAL ? 1 : (slot.m_fine ? 2 : 4);
    }
    candidates.push_back({order, previous, id, pose});
  }
  std::ranges::sort(candidates, [](const auto& a, const auto& b) {
    return std::tie(a.m_order, a.m_previous, a.m_entity) <
           std::tie(b.m_order, b.m_previous, b.m_entity);
  });
  for (const auto& candidate : candidates) {
    if (!entries) break;
    auto& slot = m_slots.at(candidate.m_entity);
    wire::ReplicaBlock block;
    block.set_space_id(view.space_id());
    block.set_status(wire::STATE_AVAILABLE);
    block.set_server_tick(now);
    block.set_entity_id(candidate.m_entity);
    block.set_entity_generation(slot.m_base.entity_generation());
    block.set_visibility_seq(slot.m_visibility);
    block.set_block_count(1);  // 推流中的实体块可以独立安装，查询号固定为零。
    const auto* pose = candidate.m_now;
    if (!pose) {
      block.set_kind(wire::BLOCK_REMOVE);
      block.set_snapshot_id(slot.m_snapshot);
    } else if (!slot.m_installed) {
      pose = &slot.m_base;
      block.set_kind(wire::BLOCK_BASELINE);
      block.set_snapshot_id(slot.m_snapshot);
      block.set_x(pose->x());
      block.set_y(pose->y());
      block.set_z(pose->z());
      block.set_pose_tick(slot.m_baseTick);
    } else {
      block.set_kind(wire::BLOCK_DELTA);
      block.set_snapshot_id(++m_sequence);
      block.set_baseline_id(slot.m_snapshot);
      block.set_x(SampleCoordinate(pose->x(), slot.m_fine) - slot.m_base.x());
      block.set_y(SampleCoordinate(pose->y(), slot.m_fine) - slot.m_base.y());
      block.set_z(SampleCoordinate(pose->z(), slot.m_fine) - slot.m_base.z());
      block.set_pose_tick(now);
    }
    if (pose) {
      if (pose->has_foot()) *block.mutable_foot() = pose->foot();
      block.set_coarse(!slot.m_fine);
      block.set_health(pose->health());
      block.set_death_pending(pose->death_pending());
      block.set_action_id(pose->action_id());
      block.set_resource(pose->resource());
      block.set_last_input_seq(pose->last_input_seq());
    }
    auto bytes = EncodeFrame(wire::REPLICA_BLOCK, block.SerializeAsString());
    const auto size = bytes.size();
    if (size > remaining) continue;
    const auto key =
        slot.m_installed ? std::optional<Id>(candidate.m_entity) : std::nullopt;
    const auto status = send(std::move(bytes), key);
    if (status == SendStatus::Closed) break;
    if (status != SendStatus::Queued && status != SendStatus::Merged) continue;
    remaining -= size;
    --entries;
    m_periodBytes += size;
    slot.m_sent = true;
    slot.m_lastSent = now;
  }
  if (now - m_lastReport >= RETRY_INTERVAL) {
    const auto fine = std::ranges::count_if(m_slots, [](const auto& entry) {
      return !entry.second.m_removed && entry.second.m_fine;
    });
    LOG_INFO(
        "event=replica_window space={} observer={} tick={} visible={} "
        "fine={} warnings={} bytes={}",
        view.space_id(), m_owner.m_entity, now, visible.size(), fine,
        m_warnings.size(), m_periodBytes);
    m_periodBytes = 0;
    m_lastReport = now;
  }
}
}  // namespace pop
