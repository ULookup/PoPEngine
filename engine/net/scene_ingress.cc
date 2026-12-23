// 在 mTLS 入口校验本实例的输入批次，回执由投递结果或 Scene 提交点产生。
#include <algorithm>
#include <cstring>
#include <future>
#include <stdexcept>
#include <utility>

#include "engine/net/realtime.h"
#include "engine/net/state_channel.h"
#include "engine/net/tls_transport.h"
#include "engine/net/wire_frame.h"
#include "engine/scene/combat_action.h"
#include "services/game_worker.h"

namespace pop {
namespace {
// 将 Scene 终态转换成线上结果，队列覆盖与过期各自可见。
wire::InputStatus WireResult(InputResult result) {
  switch (result) {
    case InputResult::Applied:
      return wire::APPLIED;
    case InputResult::Expired:
      return wire::EXPIRED;
    case InputResult::Stale:
      return wire::STALE;
    case InputResult::Superseded:
      return wire::SUPERSEDED;
    case InputResult::Busy:
      return wire::BUSY;
    case InputResult::Invalid:
    case InputResult::Cancelled:
      return wire::REJECTED;
  }
  return wire::UNKNOWN;
}

// 翻译入队失败；成功入队的输入须等本 Tick 发布才回送。
wire::InputStatus Refusal(Admission admission) {
  switch (admission) {
    case Admission::UnknownSpace:
      return wire::STALE_ROUTE;
    case Admission::Full:
      return wire::BUSY;
    case Admission::Stale:
      return wire::STALE;
    case Admission::Expired:
      return wire::EXPIRED;
    default:
      return wire::REJECTED;
  }
}

// 将消息中的截止时间转换为本机单调时刻，然后通过正式入口投递。
void PostInput(GameWorker& worker, SpaceId space, Id epoch,
               const wire::RoutedInput& item, const SendFrame& send) {
  const auto request = item.request_id();
  const auto sequence = item.input_seq();
  const EntityBinding binding{
      .m_entity = item.entity_id(),
      .m_generation = item.entity_generation(),
      .m_sessionEpoch = item.session_epoch(),
  };
  const auto local_now = Clock::now();
  const auto wall_now = UnixMilliseconds();
  if (!request || !sequence || !binding.valid() || item.state().empty() ||
      item.state().size() > MAX_CONTROL_BYTES) {
    ReplyToInput(send, request, sequence, space, 0, wire::REJECTED);
    return;
  }
  if (item.expires_at_unix_ms() <= wall_now) {
    ReplyToInput(send, request, sequence, space, 0, wire::EXPIRED);
    return;
  }

  Bytes state(item.state().size());
  std::memcpy(state.data(), item.state().data(), state.size());
  // 受信网关和本机可能有小幅校时偏差，本地有效期始终以 250 ms 为上限。
  const Milliseconds remaining(
      std::min(item.expires_at_unix_ms() - wall_now, INPUT_LIFETIME.count()));
  ControlInput input{
      .m_binding = binding,
      .m_seq = sequence,
      .m_state = std::move(state),
      .m_validUntil = local_now + remaining,
      .m_ownerEpoch = epoch,
  };
  const auto admission = worker.postInput(
      space, std::move(input), std::to_string(request),
      [send, request, sequence, space](InputResult result, Tick tick) {
        ReplyToInput(send, request, sequence, space, tick, WireResult(result));
      });
  if (admission != Admission::Accepted && admission != Admission::Merged) {
    ReplyToInput(send, request, sequence, space, 0, Refusal(admission));
  }
}

// 核对网关指定的实例、Space 和角色代次，动作身份跨网络重试保持稳定。
void PostAction(GameWorker& worker, const std::string& instance,
                const wire::Envelope& frame, const SendFrame& send) {
  wire::RoutedAction routed;
  const bool parsed = routed.ParseFromString(frame.payload());
  const auto& action = routed.action();
  const SpaceId space = routed.space_id();
  const Id forward = routed.forward_id();
  const Id request = action.request_id();
  auto reply = [send, forward, request, space](wire::InputStatus status,
                                               Tick tick) {
    ReplyToAction(send, forward, request, space, tick, status);
  };
  const EntityBinding binding{
      .m_entity = routed.entity_id(),
      .m_generation = routed.entity_generation(),
      .m_sessionEpoch = routed.session_epoch(),
  };
  if (!parsed || !forward || !space || !binding.valid() ||
      !ValidAction(action) || !action.expires_at_unix_ms()) {
    reply(wire::REJECTED, 0);
    return;
  }
  if (routed.worker_instance_id() != instance || !routed.space_owner_epoch() ||
      worker.ownerEpoch(space) != routed.space_owner_epoch()) {
    reply(wire::STALE_ROUTE, 0);
    return;
  }

  const auto now = Clock::now();
  const auto remaining =
      std::clamp<std::int64_t>(action.expires_at_unix_ms() - UnixMilliseconds(),
                               0, INPUT_LIFETIME.count());
  CombatAction command{
      .m_binding = binding,
      .m_ownerEpoch = routed.space_owner_epoch(),
      .m_requestId = request,
      .m_actionId = action.action_id(),
      .m_target = action.target_entity_id(),
      .m_targetGeneration = action.target_generation(),
      .m_aimX = action.aim_x(),
      .m_aimZ = action.aim_z(),
      .m_validUntil = now + Milliseconds(remaining),
  };
  const auto admission = worker.postAction(
      space, std::move(command), [reply](InputResult result, Tick tick) {
        reply(WireResult(result), tick);
      });
  if (admission != Admission::Accepted) {
    reply(Refusal(admission), 0);
  }
}
}  // namespace

std::unique_ptr<NetworkListener> StartSceneIngress(const SceneNetwork& config,
                                                   NetLimits limits,
                                                   const std::string& instance,
                                                   GameWorker& worker,
                                                   bool standby) {
  if (config.m_fixture && !worker.snapshot(config.m_fixture->m_space)) {
    throw std::runtime_error("unknown fixture Space");
  }
  if (config.m_fixture && !standby) {
    BindEntity request{config.m_fixture->m_binding, {}};
    auto ready = request.m_reply.get_future();
    if (worker.bindEntity(config.m_fixture->m_space, std::move(request)) !=
            Admission::Accepted ||
        ready.wait_for(limits.m_timeout) != std::future_status::ready ||
        ready.get() != RequestStatus::Completed) {
      throw std::runtime_error("could not install isolated fixture binding");
    }
  }

  return StartTlsListener(
      config.m_endpoint, config.m_tls, limits,
      [&worker, instance, fixture = config.m_fixture](WireBytes bytes,
                                                      SendFrame send) {
        auto envelope = DecodeFrame(bytes);
        if (envelope && envelope->message_type() == wire::OBSERVER_QUERY) {
          ServeObserverQuery(*envelope, instance, worker, send);
          return;
        }
        if (envelope && envelope->message_type() == wire::STATE_QUERY) {
          ServeStateQuery(*envelope, instance, fixture, worker, send);
          return;
        }
        // 只有同一内部连接的执行回执可以拼帧。状态流和客户端收件独立。
        send = [reply = std::move(send)](WireBytes bytes, SendOptions options) {
          options.m_workerReceipt = true;
          return reply(std::move(bytes), std::move(options));
        };
        if (envelope && envelope->message_type() == wire::ROUTED_ACTION) {
          PostAction(worker, instance, *envelope, send);
          return;
        }
        if (envelope && envelope->message_type() != wire::INPUT_BATCH) {
          ReplyToInput(send, 0, 0, 0, 0, wire::UNSUPPORTED);
          return;
        }
        wire::InputBatch batch;
        if (!envelope || !batch.ParseFromString(envelope->payload()) ||
            !batch.space_id() || batch.inputs_size() == 0 ||
            batch.inputs_size() > MAX_INPUTS_PER_BATCH) {
          ReplyToInput(send, 0, 0, 0, 0, wire::REJECTED);
          return;
        }
        for (const auto& item : batch.inputs()) {
          if (batch.worker_instance_id() != instance ||
              !batch.space_owner_epoch() ||
              batch.space_owner_epoch() !=
                  worker.ownerEpoch(batch.space_id())) {
            ReplyToInput(send, item.request_id(), item.input_seq(),
                         batch.space_id(), 0, wire::STALE_ROUTE);
          } else {
            PostInput(worker, batch.space_id(), batch.space_owner_epoch(), item,
                      send);
          }
        }
      });
}

}  // namespace pop
