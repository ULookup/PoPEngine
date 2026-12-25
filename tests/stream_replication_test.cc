// 用显式 Tick、分多页的同场实体和可控的发送背压验证观察者调度。
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "engine/net/combat_publication.h"
#include "engine/net/observer_replication.h"
#include "engine/net/state_channel.h"
#include "engine/net/wire_frame.h"

namespace pop {
namespace {

// 断言给出客户端可观察的错误。
void Check(bool result, const char* message) {
  if (!result) throw std::runtime_error(message);
}

// 构造同一采样的连续页。实体 1 为本人，2 在近处，其余使用远景档。
wire::ObserverView Page(unsigned index, int first, int count) {
  wire::ObserverView page;
  page.set_query_id(71);
  page.set_space_id(101);
  page.set_server_tick(1);
  page.set_status(wire::STATE_AVAILABLE);
  page.set_page_index(index);
  page.set_page_count(2);
  page.set_total_entities(300);
  for (int i = first; i < first + count; ++i) {
    auto* pose = page.add_poses();
    pose->set_entity_id(i);
    pose->set_entity_generation(1);
    pose->set_x(i + 0.25F);
    pose->set_health(100);
    pose->set_nearby(i <= 2);
    pose->set_distant(i >= 4);
  }
  return page;
}

// 用同一只读快照推进显式步，检查本人、近景、中景及远景的实际更新间隔。
void TierIntervals() {
  auto view = Page(0, 1, 4);
  ObserverReplication observer({1, 1, 1});
  observer.configureStream({1, {}});
  ReplicationRequest confirmation{2, {}};
  std::map<Id, int> updates;
  const NetLimits limits;
  SendFrame send = [&](WireBytes bytes, std::optional<Id>) {
    auto frame = DecodeFrame(bytes);
    wire::ReplicaBlock block;
    Check(frame && block.ParseFromString(frame->payload()),
          "invalid tier sample");
    if (block.kind() == wire::BLOCK_BASELINE) {
      auto* ack = confirmation.m_feedback.Add();
      ack->set_entity_id(block.entity_id());
      ack->set_visibility_seq(block.visibility_seq());
      ack->set_snapshot_id(block.snapshot_id());
    } else {
      ++updates[block.entity_id()];
    }
    return SendStatus::Queued;
  };
  observer.publish({}, view, send, &limits);
  observer.configureStream(confirmation);
  for (Tick tick = 2; tick <= 21; ++tick) {
    view.set_server_tick(tick);
    observer.publish({}, view, send, &limits);
  }
  Check(updates[1] == 20 && updates[2] == 20 && updates[3] == 10 &&
            updates[4] == 2,
        "unexpected one-second frequency of self, near, ordinary or distant "
        "entity");
}

// 百人同在近处，每步只能发 64 条。25 步恰好轮转 16 轮，
// 本人和每名近战对象都应获得 16 次更新，不因实体号大小长期分档。
void RotateNearPoses() {
  auto view = Page(0, 1, 100);
  view.set_page_count(1);
  view.set_total_entities(100);
  for (auto& pose : *view.mutable_poses()) {
    pose.set_nearby(true);
    pose.set_distant(false);
  }
  ObserverReplication observer({100, 1, 1});
  observer.configureStream({1, {}});
  NetLimits limits;
  limits.m_queueEntries = 256;
  std::map<Id, unsigned> updates;
  for (Tick tick = 1; tick <= 25; ++tick) {
    view.set_server_tick(tick);
    ReplicationRequest confirmation{tick + 1, {}};
    std::set<Id> sent;
    SendFrame send = [&](WireBytes bytes, SendOptions) {
      const auto frame = DecodeFrame(bytes);
      wire::ReplicaBlock block;
      Check(frame && block.ParseFromString(frame->payload()),
            "invalid near pose");
      Check(sent.insert(block.entity_id()).second,
            "duplicate entity in one sample");
      ++updates[block.entity_id()];
      if (block.kind() == wire::BLOCK_BASELINE) {
        auto* ack = confirmation.m_feedback.Add();
        ack->set_entity_id(block.entity_id());
        ack->set_visibility_seq(block.visibility_seq());
        ack->set_snapshot_id(block.snapshot_id());
      }
      return SendStatus::Queued;
    };
    observer.publish({}, view, send, &limits);
    Check(sent.size() == 64, "changed the per-view entry budget");
    observer.configureStream(confirmation);
  }
  for (Id id = 1; id <= 100; ++id) {
    Check(updates[id] == 16, "unequal service for equally eligible poses");
  }
}

// 首次基线未确认时原样重发。确认后增量使用新版本，换生命须重建可靠基线。
void BaselinePublication() {
  auto view = Page(0, 1, 1);
  view.set_page_count(1);
  view.set_total_entities(1);
  view.mutable_poses(0)->set_life_id(7);
  ObserverReplication observer({1, 1, 1});
  observer.configureStream({1, {}});
  const NetLimits limits;
  wire::ReplicaBlock block;
  SendFrame send = [&](WireBytes bytes, SendOptions) {
    const auto frame = DecodeFrame(bytes);
    Check(frame && block.ParseFromString(frame->payload()),
          "invalid versioned pose");
    return SendStatus::Queued;
  };
  auto sample = [&](Tick tick, Id revision) {
    view.set_server_tick(tick);
    view.mutable_publication()->set_revision(revision);
    block.Clear();
    observer.publish({}, view, send, &limits);
  };
  sample(1, 10);
  const auto first = block.snapshot_id();
  sample(21, 40);
  Check(block.kind() == wire::BLOCK_BASELINE && block.snapshot_id() == first &&
            block.publication().revision() == 10 && block.pose_tick() == 1 &&
            block.server_tick() == 21 && block.life_id() == 7,
        "baseline retry lost its original publication");
  ReplicationRequest confirmation{2, {}};
  auto* ack = confirmation.m_feedback.Add();
  ack->set_entity_id(1);
  ack->set_visibility_seq(block.visibility_seq());
  ack->set_snapshot_id(first);
  observer.configureStream(confirmation);
  sample(22, 41);
  Check(block.kind() == wire::BLOCK_DELTA &&
            block.publication().revision() == 41 && block.life_id() == 7,
        "delta repeated the installed baseline publication");
  view.mutable_poses(0)->set_life_id(8);
  sample(23, 42);
  Check(block.kind() == wire::BLOCK_BASELINE && block.snapshot_id() != first &&
            block.publication().revision() == 42 && block.life_id() == 8,
        "new life referenced an old baseline");
  view.mutable_poses(0)->set_dead(true);
  view.mutable_poses(0)->set_health(0);
  sample(24, 43);
  Check(block.kind() == wire::BLOCK_BASELINE && block.dead() &&
            block.publication().revision() == 43,
        "death did not refresh the reliable baseline");
  view.clear_poses();
  view.set_total_entities(0);
  sample(25, 44);
  Check(block.kind() == wire::BLOCK_REMOVE &&
            block.publication().revision() == 44,
        "removal missed the current view publication");
}

// 一页中既有上一批的尾部也有下一批的开头。历史补发不得缩短原始截止号。
void PublicationBoundary() {
  std::vector<std::shared_ptr<const wire::CombatEvent>> events;
  for (Id version : {5, 5, 6, 6, 6}) {
    auto event = std::make_shared<wire::CombatEvent>();
    event->mutable_publication()->set_revision(version);
    events.push_back(std::move(event));
  }
  wire::CombatEvent out;
  std::size_t end = 0;
  CopyPublishedEvent(events, 11, 1, end, out);
  Check(out.event_seq() == 12 && out.publication().through_event() == 12,
        "mixed two batches");
  CopyPublishedEvent(events, 11, 2, end, out);
  Check(out.event_seq() == 13 && out.publication().through_event() == 15,
        "page end truncated a publication");
  end = 0;
  CopyPublishedEvent(events, 21, 3, end, out);
  Check(out.event_seq() == 24 && out.publication().through_event() == 25 &&
            !events[3]->publication().through_event(),
        "replay leaked another observer's delivery progress");
}

// 验证 300 名实体跨页安装，部分视图不能让缺页中的实体离场。
void StreamScheduling() {
  const auto first = Page(0, 1, MAX_OBSERVER_BLOCKS);
  const auto second =
      Page(1, MAX_OBSERVER_BLOCKS + 1, 300 - MAX_OBSERVER_BLOCKS);
  wire::ObserverView view;
  int completed = 0;
  auto assemble = AssembleObserverPages([&](const auto& result) {
    ++completed;
    view = result;
  });
  assemble(first);
  Check(completed == 0, "partial page was published");
  assemble(second);
  Check(completed == 1 && view.poses_size() == 300, "missing second page");
  wire::StateStatus invalid = wire::STATE_UNKNOWN;
  auto torn = AssembleObserverPages(
      [&](const auto& result) { invalid = result.status(); });
  torn(first);
  auto late = second;
  late.set_server_tick(2);
  torn(late);
  Check(invalid == wire::STATE_BUSY, "mixed two server ticks in a view");
  invalid = wire::STATE_UNKNOWN;
  auto mixed = AssembleObserverPages(
      [&](const auto& result) { invalid = result.status(); });
  mixed(first);
  late = second;
  late.mutable_publication()->set_revision(2);
  mixed(late);
  Check(invalid == wire::STATE_BUSY, "mixed publications in one tick");
  // 车辆和招式信息可能令首页先达到字节上限，完整连续的两页仍可安装。
  auto packed = AssembleObserverPages([&](const auto& result) {
    Check(result.status() == wire::STATE_AVAILABLE &&
              result.poses_size() == 300 && result.poses(128).entity_id() == 129,
          "lost a pose at the byte boundary");
    ++completed;
  });
  packed(Page(0, 1, 128));
  packed(Page(1, 129, 172));
  Check(completed == 2, "byte-limited pages did not complete");

  ObserverReplication observer({1, 1, 1});
  NetLimits limits;
  limits.m_queueEntries = 32;
  Id query = 0;
  std::map<Id, wire::ReplicaBlock> installed;
  std::vector<wire::ReplicaBlock> batch;
  int warnings = 0;
  bool reject_deltas = false;
  SendFrame send = [&](WireBytes bytes, std::optional<Id> key) {
    const auto frame = DecodeFrame(bytes);
    Check(bool(frame), "invalid realtime envelope");
    if (frame->message_type() == wire::REPLICA_WARNING) {
      Check(!key, "warning used replaceable channel");
      ++warnings;
    } else {
      wire::ReplicaBlock block;
      Check(block.ParseFromString(frame->payload()), "invalid replica state");
      Check(block.status() == wire::STATE_AVAILABLE, "unusable streamed state");
      Check(key.has_value() == (block.kind() == wire::BLOCK_DELTA),
            "lifecycle/pose sent on wrong channel");
      if (key && reject_deltas) return SendStatus::Full;
      installed[block.entity_id()] = block;
      batch.push_back(std::move(block));
    }
    return SendStatus::Queued;
  };
  Id focus = 0;
  auto control = [&] {
    ReplicationRequest request{.m_queryId = ++query,
                               .m_feedback = {},
                               .m_focus = focus,
                               .m_focusGeneration = focus ? 1u : 0u};
    for (const auto& block : batch) {
      if (block.kind() == wire::BLOCK_DELTA) continue;
      auto* ack = request.m_feedback.Add();
      ack->set_entity_id(block.entity_id());
      ack->set_snapshot_id(block.snapshot_id());
      ack->set_visibility_seq(block.visibility_seq());
    }
    observer.configureStream(request);
    batch.clear();
  };
  control();
  Tick tick = 1;
  while (installed.size() != 300 && tick < 100) {
    view.set_server_tick(tick++);
    observer.publish({}, view, send, &limits);
    Check(batch.size() <= limits.m_queueEntries / 4,
          "exceeded a single publication budget");
    control();
  }
  Check(installed.size() == 300 && observer.controlReady(),
        "far identities starved");
  Check(installed.at(300).coarse() && installed.at(300).x() == 300,
        "far baseline omitted identity or exposed fine position");
  focus = 300;
  control();
  view.set_server_tick(tick++);
  observer.publish({}, view, send, &limits);
  Check(!installed.at(300).coarse() &&
            installed.at(300).kind() == wire::BLOCK_BASELINE &&
            installed.at(300).x() == 300.25F,
        "promoted target missed reliable precise baseline");
  control();
  reject_deltas = true;
  auto* warning = view.add_threats();
  warning->set_source_entity_id(299);
  warning->set_source_generation(1);
  warning->set_request_id(42);
  warning->set_impact_tick(tick + 3);
  view.mutable_poses(298)->set_health(0);
  view.set_server_tick(tick++);
  observer.publish({}, view, send, &limits);
  Check(warnings == 1 && !installed.at(299).coarse() &&
            installed.at(299).kind() == wire::BLOCK_BASELINE &&
            installed.at(299).health() == 0,
        "slow pose queue hid death or warning");
  control();
  view.set_server_tick(tick++);
  observer.publish({}, view, send, &limits);
  Check(warnings == 1, "same threat delivered twice");
}

}  // namespace
}  // namespace pop

// 执行有界复制用例并使 CTest 能定位失败断言。
int main() {
  try {
    pop::TierIntervals();
    pop::RotateNearPoses();
    pop::BaselinePublication();
    pop::PublicationBoundary();
    pop::StreamScheduling();
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
