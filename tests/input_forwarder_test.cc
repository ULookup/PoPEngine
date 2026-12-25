// 通过正式 TLS 写队列检查连续方向不被网关覆盖、动作顺序和逐号拒绝结果。
#include "engine/net/input_forwarder.h"

#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "engine/net/pending_replies.h"
#include "engine/net/send_queue.h"
#include "engine/net/stream_frame_reader.h"
#include "engine/net/wire_frame.h"

namespace pop {
namespace {

// 直接报告不符合预期的转发行为。
void Check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

// 用实际发送队列保存编码帧，测试方显式控制写入和释放，不依赖线程时序。
class CapturedLink final : public TlsClient {
 public:
  // 和网关使用相同的连接条数与字节限制。
  explicit CapturedLink(NetLimits limits) : m_queue(limits) {
    m_queue.open([](bool) {});
  }

  // 测试连接预先就绪。
  bool waitReady(TimePoint) override { return true; }

  // 观察提交顺序，或模拟传输在提交过程中异常退出。
  SendStatus send(WireBytes bytes, std::optional<Id> key) override {
    if (m_fail) throw std::runtime_error("unknown send result");
    return m_queue.push(std::move(bytes), key, FullQueueAction::Reject);
  }

  SendQueue m_queue;    // 连接的正式有界写队列。
  bool m_fail = false;  // 下一次提交是否模拟传输异常。
};

// 同一个角色连续提交完整输入，截止时刻由网关确定。
wire::RoutedInput Input(Id request, Id sequence, const std::string& state) {
  wire::RoutedInput input;
  input.set_request_id(request);
  input.set_entity_id(10);
  input.set_session_epoch(1);
  input.set_entity_generation(1);
  input.set_input_seq(sequence);
  // 转发器只传递上游采样时刻。本例的模拟钟固定在第 1 步之后 17 毫秒。
  input.set_command_tick(1);
  input.set_command_ms(17);
  input.set_state(state);
  input.set_expires_at_unix_ms(UnixMilliseconds() + INPUT_LIFETIME.count());
  return input;
}

// 一个角色的两条方向之间插入离散动作，第三条方向可能还属于后续模拟步。
void CheckOrderedForwarding() {
  NetLimits limits;
  limits.m_queueEntries = 4;
  limits.m_queueBytes = 4096;
  CapturedLink sink(limits);
  std::map<Id, wire::InputStatus> results;
  InputForwarder forwarder(
      sink, limits, [&](Id request, Id, SpaceId, wire::InputStatus status) {
        results.emplace(request, status);
      });

  auto first = Input(1, 7, "forward");
  const auto deadline = first.expires_at_unix_ms();
  forwarder.post(50, 2, "worker", std::move(first));
  Check(sink.send(EncodeFrame(wire::ROUTED_ACTION, "attack"), {}) ==
            SendStatus::Queued,
        "action was not queued");
  forwarder.post(50, 2, "worker", Input(2, 8, "stop"));
  forwarder.post(50, 2, "worker", Input(3, 9, "back"));

  // 可丢的通知不得断开拥塞连接，也不能在借出的批次中占用可靠回执位置。
  SendOptions hint;
  hint.m_received = true;
  Check(sink.m_queue.push({1}, hint) == SendStatus::Full,
        "notification used the congested reply channel");
  const auto output = sink.m_queue.beginWrite();
  Check(bool(output), "no output for the queued input and action");
  forwarder.post(50, 2, "worker", Input(4, 10, "busy"));
  Check(results.size() == 1 && results.at(4) == wire::BUSY,
        "in-flight inputs escaped the original queue limit");

  StreamFrameReader reader;
  std::vector<wire::Envelope> frames;
  reader.read(*output, [&](WireBytes bytes) {
    auto frame = DecodeFrame(bytes);
    Check(frame.has_value(), "invalid forwarded envelope");
    frames.push_back(std::move(*frame));
  });
  Check(!reader.incomplete() && frames.size() == 4 &&
            frames[1].message_type() == wire::ROUTED_ACTION &&
            frames[1].payload() == "attack",
        "action overtook an input or a direction was lost");
  const auto input_at = [&](std::size_t i) {
    wire::InputBatch batch;
    Check(frames[i].message_type() == wire::INPUT_BATCH &&
              batch.ParseFromString(frames[i].payload()) &&
              batch.inputs_size() == 1 && batch.space_id() == 50 &&
              batch.space_owner_epoch() == 2 &&
              batch.worker_instance_id() == "worker",
          "wrong route or batch");
    return batch.inputs(0);
  };
  const auto sent = input_at(0);
  Check(sent.request_id() == 1 && sent.input_seq() == 7 &&
            sent.command_tick() == 1 && sent.command_ms() == 17 &&
            sent.state() == "forward" && sent.expires_at_unix_ms() == deadline &&
            input_at(2).state() == "stop" && input_at(3).state() == "back",
        "input sequence, command time, state or deadline changed");
  Check(!sink.m_queue.finishWrite(), "batch did not release all of its frames");

  auto expired = Input(5, 11, "late");
  expired.set_expires_at_unix_ms(1);
  forwarder.post(50, 2, "worker", std::move(expired));
  forwarder.post(50, 2, "worker", Input(6, 12, std::string(4096, 'x')));
  sink.m_fail = true;
  forwarder.post(50, 2, "worker", Input(7, 13, "unknown"));
  Check(results == std::map<Id, wire::InputStatus>{{4, wire::BUSY},
                                                   {5, wire::EXPIRED},
                                                   {6, wire::BUSY},
                                                   {7, wire::UNKNOWN}},
        "incorrect results for full, expired, large or uncertain inputs");
}

}  // namespace
}  // namespace pop

// 断开连接只终止旧连接接管的未决请求。重复通知不能再次完成同一请求。
namespace pop {
void CheckLostReplies() {
  NetLimits limits;
  limits.m_queueEntries = 2;
  int reports = 0;
  PendingReplies pending(limits, *+[](const ReplyRoute& route, Id) {
    route.m_send({}, {});
  });
  const auto send = [&](WireBytes, SendOptions) {
    ++reports;
    return SendStatus::Queued;
  };
  const auto old = pending.reserve(7, 50, send);
  const auto unsent = pending.reserve(8, 50, send);
  pending.submitted(old);
  pending.disconnected();
  pending.disconnected();
  const auto next = pending.reserve(9, 50, send);
  Check(next && reports == 1 && !pending.take(old, 50, 7) &&
            pending.take(unsent, 50, 8) && pending.take(next, 50, 9),
        "disconnect lost the wrong requests");
}
}  // namespace pop

// 将输入转发断言交给 CTest。
int main() {
  try {
    pop::CheckOrderedForwarding();
    pop::CheckLostReplies();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
