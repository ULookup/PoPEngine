// 编解码协议版本一的实时信封，统一两种公网传输和内网回执的字段检查。
#include "engine/net/wire_frame.h"

#include <chrono>
#include <cmath>
#include <utility>

#include "engine/core/log.h"

namespace pop {
namespace {
// 第一版实时信封的协议登记号。
constexpr unsigned PROTOCOL_ID = 1;
}  // namespace

// 将角色事务状态编码为稳定的公网完成点。
wire::AssetStatus ToAssetStatus(AssetCode code) {
  switch (code) {
    case AssetCode::Committed:
      return wire::ASSET_COMMITTED;
    case AssetCode::Rejected:
      return wire::ASSET_REJECTED;
    case AssetCode::Conflict:
      return wire::ASSET_CONFLICT;
    case AssetCode::NotFound:
      return wire::ASSET_NOT_FOUND;
    case AssetCode::Busy:
      return wire::ASSET_BUSY;
    case AssetCode::Stale:
      return wire::ASSET_STALE;
    case AssetCode::Unknown:
      return wire::ASSET_UNKNOWN;
  }
  return wire::ASSET_UNKNOWN;
}

wire::ItemProgress ToItemProgress(ItemUseProgress progress) {
  switch (progress) {
    case ItemUseProgress::None:
      return wire::ITEM_PROGRESS_NONE;
    case ItemUseProgress::Deducted:
      return wire::ITEM_DEDUCTED;
    case ItemUseProgress::ApplyCommitted:
      return wire::ITEM_APPLY_COMMITTED;
    case ItemUseProgress::Refunded:
      return wire::ITEM_REFUNDED;
  }
  return wire::ITEM_PROGRESS_NONE;
}

WireBytes EncodeFrame(wire::MessageType type, std::string payload) {
  if (payload.size() > MAX_REALTIME_FRAME_BYTES) {
    return {};
  }
  wire::Envelope envelope;
  envelope.set_protocol_id(PROTOCOL_ID);
  envelope.set_message_type(type);
  envelope.set_payload_length(payload.size());
  envelope.set_payload(std::move(payload));

  const auto size = envelope.ByteSizeLong();
  if (size > MAX_REALTIME_FRAME_BYTES) {
    return {};
  }
  WireBytes bytes(size);
  if (!envelope.SerializeToArray(bytes.data(), static_cast<int>(size))) {
    return {};
  }
  return bytes;
}

std::optional<wire::Envelope> DecodeFrame(const WireBytes& bytes) {
  wire::Envelope envelope;
  if (bytes.empty() || bytes.size() > MAX_REALTIME_FRAME_BYTES ||
      !envelope.ParseFromArray(bytes.data(), bytes.size()) ||
      envelope.protocol_id() != PROTOCOL_ID ||
      envelope.payload_length() != envelope.payload().size()) {
    return std::nullopt;
  }
  return envelope;
}

void NotifyReceived(const SendFrame& send,
                    const wire::Envelope& command) noexcept {
  try {
    wire::CommandReceived receipt;
    receipt.set_receipt_id(command.receipt_id());
    receipt.set_command_type(command.message_type());
    SendOptions options;
    options.m_received = true;
    send(EncodeFrame(wire::COMMAND_RECEIVED, receipt.SerializeAsString()),
         std::move(options));
  } catch (...) {
    // 不重放操作，也不能把收件通知的发送故障解释成游戏逻辑拒绝。
    LOG_ERROR("event=command_received_send_failed receipt_id={}",
              command.receipt_id());
  }
}

void ReplyToInput(const SendFrame& send, Id request, Id sequence, SpaceId space,
                  Tick tick, wire::InputStatus status) {
  wire::InputReceipt receipt;
  receipt.set_request_id(request);
  receipt.set_input_seq(sequence);
  receipt.set_space_id(space);
  receipt.set_server_tick(tick);
  receipt.set_status(status);
  const auto result =
      send(EncodeFrame(wire::INPUT_RECEIPT, receipt.SerializeAsString()), {});
  if (result != SendStatus::Queued) {
    LOG_INFO("event=receipt_undelivered request={} seq={} space={} tick={}",
             request, sequence, space, tick);
  } else if (request) {
    LOG_INFO(
        "event=input_receipt_queued request={} input_seq={} space={} "
        "tick={} status={}",
        request, sequence, space, tick, wire::InputStatus_Name(status));
  }
}

std::int64_t UnixMilliseconds() {
  return std::chrono::duration_cast<Milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

bool ValidAction(const wire::PlayerAction& action) {
  return action.request_id() && action.action_id() &&
         bool(action.target_entity_id()) == bool(action.target_generation()) &&
         std::isfinite(action.aim_x()) && std::isfinite(action.aim_z()) &&
         action.expires_at_unix_ms() >= 0;
}

void ReplyToAction(const SendFrame& send, Id forward, Id request, SpaceId space,
                   Tick tick, wire::InputStatus status) {
  wire::ActionReceipt receipt;
  receipt.set_forward_id(forward);
  receipt.set_request_id(request);
  receipt.set_space_id(space);
  receipt.set_server_tick(tick);
  receipt.set_status(status);
  if (send(EncodeFrame(wire::ACTION_RECEIPT, receipt.SerializeAsString()),
           {}) != SendStatus::Queued) {
    LOG_INFO("event=action_receipt_undelivered request={} space={} tick={}",
             request, space, tick);
  }
}

}  // namespace pop
