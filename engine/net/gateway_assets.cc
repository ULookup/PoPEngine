// 将购买和道具命令投递到角色分片，连接失效后由客户端按原请求恢复结果。
#include "engine/net/gateway_assets.h"

#include <utility>

#include "engine/net/wire_frame.h"

namespace pop {
namespace {

// 在业务连接的可靠流回送原事务提交时的结果。
void Reply(const SendFrame& send, Id request, const AssetResult& result,
           bool progress) {
  wire::AssetReceipt receipt;
  receipt.set_request_id(request);
  receipt.set_status(ToAssetStatus(result.m_code));
  receipt.set_operation_id(result.m_purchaseId);
  receipt.set_balance(result.m_balance);
  receipt.set_item_count(result.m_count);
  if (progress) receipt.set_progress(ToItemProgress(result.m_useProgress));
  send(EncodeFrame(progress ? wire::ITEM_USE_PROGRESS : wire::ASSET_RESULT,
                   receipt.SerializeAsString()),
       {});
}

}  // namespace

GatewayAssets::GatewayAssets(NetLimits limits,
                             std::shared_ptr<GatewaySessionService> service)
    : m_limits(limits),
      m_service(std::move(service)),
      m_thread([this](std::stop_token stop) { run(stop); }) {}

void GatewayAssets::submit(const wire::Envelope& frame,
                           const std::shared_ptr<GatewayPeer>& peer,
                           bool reliable, SendFrame reply) {
  const auto kind = frame.message_type();
  const bool query =
      kind == wire::PURCHASE_QUERY || kind == wire::ITEM_USE_QUERY;
  const bool use = kind == wire::ITEM_USE || kind == wire::ITEM_USE_QUERY;
  wire::AssetCommand input;
  if (!input.ParseFromString(frame.payload()) || !reliable ||
      !input.request_id() || !peer ||
      (query ? (input.product_id() || input.quantity())
             : (!input.product_id() || !input.quantity()))) {
    Reply(reply, input.request_id(), {AssetCode::Rejected}, query && use);
    return;
  }
  std::shared_ptr<GatewayAvatar> avatar;
  Id account;
  {
    std::lock_guard lock(peer->m_mutex);
    avatar = peer->m_avatar;
    account = peer->m_account;
    if (!avatar || !account || peer->m_revoked) {
      Reply(reply, input.request_id(), {AssetCode::Stale}, query && use);
      return;
    }
  }
  if (use && !query && !avatar->m_route.m_durableEffects) {
    Reply(reply, input.request_id(), {AssetCode::Rejected}, query && use);
    return;
  }
  const auto& target = avatar->m_route.m_target;
  AssetRequest request{.m_account = account,
                       .m_character = avatar->m_character,
                       .m_sessionEpoch = target.m_binding.m_sessionEpoch,
                       .m_request = input.request_id(),
                       .m_product = input.product_id(),
                       .m_quantity = input.quantity()};
  {
    std::lock_guard lock(m_mutex);
    if (m_pending.size() >= m_limits.m_queueEntries ||
        m_pending.size() >= m_limits.m_queueBytes / sizeof(Command)) {
      Reply(reply, input.request_id(), {AssetCode::Busy}, query && use);
      return;
    }
    m_pending.push_back({request, target.m_space, target.m_binding.m_generation,
                         use, query, Clock::now() + m_limits.m_timeout,
                         BoundReply(peer, avatar, std::move(reply))});
  }
  m_wake.notify_one();
}

void GatewayAssets::run(std::stop_token stop) {
  for (;;) {
    Command command{};
    {
      std::unique_lock lock(m_mutex);
      m_wake.wait(lock, stop, [this] { return !m_pending.empty(); });
      if (stop.stop_requested()) return;
      command = std::move(m_pending.front());
      m_pending.pop_front();
    }
    AssetResult result{AssetCode::Busy};
    if (Clock::now() < command.m_deadline) {
      try {
        result = m_service->asset(command.m_request, command.m_itemUse,
                                  command.m_query, command.m_space,
                                  command.m_generation);
      } catch (const std::exception&) {
        result = {AssetCode::Unknown};
      }
    }
    Reply(command.m_reply, command.m_request.m_request, result,
          command.m_query && command.m_itemUse);
  }
}

}  // namespace pop
