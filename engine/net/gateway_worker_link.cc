// 将单个 Worker 内的权威输入回执送回原连接，复制状态使用独立连接。
#include "engine/net/gateway_worker_link.h"

#include <utility>

#include "engine/core/log.h"
#include "engine/net/wire_frame.h"

namespace pop {
namespace {

// 请求已交给内网后，回执超时只能报告结果未知。
void OnTimeout(const ReplyRoute& route, Id request) {
  ReplyToInput(route.m_send, request, route.m_clientId, route.m_space, 0,
               wire::UNKNOWN);
}

// 已投递动作超时仍可使用原动作号查询执行结果。
void OnActionTimeout(const ReplyRoute& route, Id) {
  ReplyToAction(route.m_send, 0, route.m_clientId, route.m_space, 0,
                wire::UNKNOWN);
}

}  // namespace

GatewayWorkerLink::GatewayWorkerLink(const GatewayNetwork& config,
                                     NetLimits limits)
    : m_pending(limits, OnTimeout), m_actions(limits, OnActionTimeout) {
  m_scene = StartTlsClient(
      config.m_scene, config.m_internalTls, limits,
      [this](WireBytes bytes, SendFrame) { receiveReceipt(bytes); });
  m_forwarder = std::make_unique<InputForwarder>(
      *m_scene, limits,
      [this](Id request, Id seq, SpaceId space, wire::InputStatus status) {
        finish(request, seq, space, 0, status);
      });
  m_states = StartStateChannel(config, limits);
}

void GatewayWorkerLink::action(const SceneRoute& route,
                               wire::PlayerAction action, SendFrame send) {
  const auto request = action.request_id();
  const auto& target = route.m_target;
  const Id forward = m_actions.reserve(request, target.m_space, send);
  if (!forward) {
    ReplyToAction(send, 0, request, target.m_space, 0, wire::BUSY);
    return;
  }
  wire::RoutedAction routed;
  routed.set_forward_id(forward);
  routed.set_space_id(target.m_space);
  routed.set_space_owner_epoch(route.m_ownerEpoch);
  routed.set_worker_instance_id(route.m_worker);
  routed.set_entity_id(target.m_binding.m_entity);
  routed.set_entity_generation(target.m_binding.m_generation);
  routed.set_session_epoch(target.m_binding.m_sessionEpoch);
  *routed.mutable_action() = std::move(action);

  auto frame = EncodeFrame(wire::ROUTED_ACTION, routed.SerializeAsString());
  if (m_scene->send(std::move(frame)) != SendStatus::Queued &&
      m_actions.take(forward, target.m_space, request)) {
    ReplyToAction(send, 0, request, target.m_space, 0, wire::BUSY);
  }
}

bool GatewayWorkerLink::waitReady(TimePoint deadline) {
  return m_scene->waitReady(deadline) && m_states->waitReady(deadline);
}

void GatewayWorkerLink::input(const SceneRoute& route, Id sequence,
                              std::string state, std::int64_t deadline_ms,
                              SendFrame send) {
  const auto& target = route.m_target;
  const auto request = m_pending.reserve(sequence, target.m_space, send);
  if (!request) {
    ReplyToInput(send, 0, sequence, target.m_space, 0, wire::BUSY);
    return;
  }
  wire::RoutedInput input;
  input.set_request_id(request);
  input.set_input_seq(sequence);
  input.set_entity_id(target.m_binding.m_entity);
  input.set_entity_generation(target.m_binding.m_generation);
  input.set_session_epoch(target.m_binding.m_sessionEpoch);
  input.set_expires_at_unix_ms(deadline_ms);
  input.set_state(std::move(state));
  LOG_INFO("event=gateway_input request={} space={} input_seq={}", request,
           target.m_space, sequence);
  m_forwarder->post(target.m_space, route.m_ownerEpoch, route.m_worker,
                    std::move(input));
}

void GatewayWorkerLink::finish(Id request, Id sequence, SpaceId space,
                               Tick tick, wire::InputStatus status) {
  if (auto route = m_pending.take(request, space, sequence)) {
    ReplyToInput(route->m_send, request, sequence, space, tick, status);
  }
}

void GatewayWorkerLink::receiveReceipt(const WireBytes& bytes) {
  auto frame = DecodeFrame(bytes);
  if (frame && frame->message_type() == wire::ACTION_RECEIPT) {
    wire::ActionReceipt result;
    if (result.ParseFromString(frame->payload()) &&
        wire::InputStatus_IsValid(result.status()) &&
        (result.status() != wire::APPLIED || result.server_tick())) {
      auto route = m_actions.take(result.forward_id(), result.space_id(),
                                  result.request_id());
      if (route) {
        ReplyToAction(route->m_send, 0, result.request_id(), result.space_id(),
                      result.server_tick(), result.status());
      }
    }
    return;
  }
  wire::InputReceipt receipt;
  if (frame && frame->message_type() == wire::INPUT_RECEIPT &&
      receipt.ParseFromString(frame->payload()) &&
      wire::InputStatus_IsValid(receipt.status()) &&
      (receipt.status() != wire::APPLIED || receipt.server_tick() != 0)) {
    finish(receipt.request_id(), receipt.input_seq(), receipt.space_id(),
           receipt.server_tick(), receipt.status());
  }
}

}  // namespace pop
