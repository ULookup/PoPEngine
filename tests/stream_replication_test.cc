// 用显式 Tick、分多页的同场实体和可控的发送背压验证观察者调度。
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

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
    pop::StreamScheduling();
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
