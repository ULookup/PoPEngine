// 按接入顺序提交输入。实际写入可以合批，只有场景能判定同一步中的替换。
#include "engine/net/input_forwarder.h"

#include <utility>

#include "engine/core/log.h"
#include "engine/net/wire_frame.h"

namespace pop {

InputForwarder::InputForwarder(TlsClient& client, NetLimits limits,
                               Refusal on_refusal)
    : m_client(client),
      m_limits(limits),
      m_onRefusal(std::move(on_refusal)) {}

void InputForwarder::post(SpaceId space, Id owner_epoch,
                          const std::string& worker, wire::RoutedInput input) {
  const auto request = input.request_id();
  const auto sequence = input.input_seq();
  bool attempted = false;
  auto status = wire::BUSY;
  try {
    if (input.expires_at_unix_ms() <= UnixMilliseconds()) {
      status = wire::EXPIRED;
    } else if (m_limits.m_queueEntries &&
               input.state().size() <= MAX_CONTROL_BYTES &&
               input.SpaceUsedLong() + worker.size() <= m_limits.m_queueBytes) {
      wire::InputBatch batch;
      batch.set_space_id(space);
      batch.set_space_owner_epoch(owner_epoch);
      batch.set_worker_instance_id(worker);
      *batch.add_inputs() = std::move(input);
      auto frame = EncodeFrame(wire::INPUT_BATCH, batch.SerializeAsString());
      if (!frame.empty() &&
          frame.size() + STREAM_PREFIX_BYTES <= m_limits.m_queueBytes) {
        // 不在网关另起批次计时器。先到的方向和紧随其后的动作进同一写队列。
        attempted = true;
        if (m_client.send(std::move(frame)) == SendStatus::Queued) return;
      }
    }
  } catch (...) {
    // 传输异常时可能已经接管缓冲。明确未提交的输入才可报告为未受理。
    status = attempted ? wire::UNKNOWN : wire::BUSY;
  }
  try {
    m_onRefusal(request, sequence, space, status);
  } catch (...) {
    LOG_ERROR("event=forward_reply_failed request={} input_seq={} space={}",
              request, sequence, space);
  }
}

}  // namespace pop
