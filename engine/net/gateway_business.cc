// 各域通过独立队列处理请求，频道推送沿原物理连接的在线订阅投递。
#include "engine/net/gateway_business.h"

#include <chrono>
#include <vector>

#include "engine/net/wire_frame.h"

namespace pop {
namespace {

// 回执关联本次调用号。具体业务状态见域结果。
business::Reply Result(Id request, business::Reply::Code code) {
  business::Reply result;
  result.set_request_id(request);
  result.set_code(code);
  return result;
}

// 公共业务与在线聊天使用不同可靠回送类型。
SendStatus Publish(const SendFrame& send, const business::Reply& result,
                   bool chat) {
  return send(EncodeFrame(chat ? wire::CHAT_RESULT : wire::PUBLIC_RESULT,
                          result.SerializeAsString()),
              {});
}

}  // namespace

GatewayBusiness::GatewayBusiness(NetLimits limits,
                                 std::shared_ptr<GatewaySessionService> service)
    : m_limits(limits),
      m_service(std::move(service)),
      m_poll([this](std::stop_token stop) { poll(stop); }) {
  for (auto& queue : m_queues) queue = std::make_unique<BusinessQueue>(limits);
}

business::Reply GatewayBusiness::call(const std::shared_ptr<GatewayPeer>& peer,
                                      const business::Request& request) {
  if (!peer) return Result(request.request_id(), business::Reply::REJECTED);
  Id account, character, epoch;
  std::string connection;
  {
    std::lock_guard lock(peer->m_mutex);
    if (peer->m_revoked || !peer->m_selected || !peer->m_epoch) {
      return Result(request.request_id(), business::Reply::REJECTED);
    }
    account = peer->m_account;
    character = peer->m_selected;
    epoch = peer->m_epoch;
    connection = peer->m_identity;
  }
  try {
    return m_service->publicCall(account, character, epoch, connection,
                                 request);
  } catch (const std::exception&) {
    return Result(request.request_id(), business::Reply::UNKNOWN);
  }
}

void GatewayBusiness::submit(const wire::Envelope& frame,
                             const std::shared_ptr<GatewayPeer>& peer,
                             bool reliable, SendFrame reply) {
  const bool chat = frame.message_type() == wire::CHAT_COMMAND;
  business::Request request;
  if (!reliable || !request.ParseFromString(frame.payload()) ||
      !request.request_id() || (!chat && !frame.receipt_id()) ||
      request.command_case() == business::Request::COMMAND_NOT_SET || !peer ||
      chat != (ServiceFor(request) == PublicService::Chat) ||
      request.community().kind() == community::RECEIVE_MESSAGES) {
    Publish(reply, Result(request.request_id(), business::Reply::REJECTED),
            chat);
    return;
  }
  if (!chat) {
    bool authenticated;
    {
      std::lock_guard lock(peer->m_mutex);
      authenticated = peer->m_account && peer->m_selected && peer->m_epoch &&
                      !peer->m_revoked;
    }
    if (!authenticated) {
      Publish(reply, Result(request.request_id(), business::Reply::REJECTED),
              false);
      return;
    }
    NotifyReceived(reply, frame);
  }
  const Id id = request.request_id();
  const auto index = static_cast<std::size_t>(ServiceFor(request));
  const auto bytes = sizeof(request) + frame.payload().size() + 256;
  const bool accepted = m_queues[index]->submit(
      bytes, [this, request = std::move(request), weak = std::weak_ptr(peer),
              reply, chat](bool start) {
        auto peer = weak.lock();
        const auto kind = request.community().kind();
        if (start && peer && kind == community::JOIN_CHANNEL) {
          std::scoped_lock lock(peer->m_mutex, m_mutex);
          const auto key =
              std::make_pair(peer->m_identity, request.community().group_id());
          const auto capacity =
              m_limits.m_queueBytes / (sizeof(Subscription) + 128);
          if (!m_channels.contains(key) && m_channels.size() >= capacity)
            start = false;
        }
        auto result = start
                          ? call(peer, request)
                          : Result(request.request_id(), business::Reply::BUSY);
        if (chat && peer && result.has_community() &&
            result.community().status() == community::OK) {
          std::scoped_lock lock(peer->m_mutex, m_mutex);
          const auto group = request.community().group_id();
          const auto key = std::make_pair(peer->m_identity, group);
          if (kind == community::JOIN_CHANNEL && !peer->m_revoked) {
            auto& sub = m_channels[key];
            const Id ack = sub ? sub->m_ack : 0;
            sub = std::make_shared<Subscription>(
                Subscription{weak, peer->m_selected, group, ack, reply});
            m_wake.notify_one();
          } else if (kind == community::LEAVE_CHANNEL) {
            m_channels.erase(key);
          }
        }
        Publish(reply, result, chat);
      });
  if (!accepted) Publish(reply, Result(id, business::Reply::BUSY), chat);
}

void GatewayBusiness::poll(std::stop_token stop) {
  using namespace std::chrono_literals;
  while (!stop.stop_requested()) {
    std::vector<
        std::pair<std::pair<std::string, Id>, std::shared_ptr<Subscription>>>
        batch;
    {
      std::unique_lock lock(m_mutex);
      m_wake.wait(lock, stop, [this] { return !m_channels.empty(); });
      if (stop.stop_requested()) return;
      for (const auto& sub : m_channels) batch.push_back(sub);
    }
    for (const auto& [key, sub] : batch) {
      if (stop.stop_requested()) return;
      auto peer = sub->m_peer.lock();
      business::Request request;
      request.set_request_id(1);
      auto* get = request.mutable_community();
      get->set_kind(community::RECEIVE_MESSAGES);
      get->set_request_id(1);
      get->set_group_id(sub->m_group);
      get->set_ack_message(sub->m_ack);
      auto result = call(peer, request);
      if (!peer || result.code() == business::Reply::REJECTED) {
        m_service->disconnectChat(sub->m_character, key.first);
      }
      std::lock_guard lock(m_mutex);
      auto current = m_channels.find(key);
      if (current == m_channels.end() || current->second != sub) continue;
      if (!peer || result.code() == business::Reply::REJECTED ||
          result.community().status() == community::REJECTED) {
        if (peer && result.community().reason() == "subscription_closed") {
          result.set_request_id(0);
          result.mutable_community()->set_group_id(sub->m_group);
          Publish(sub->m_reply, result, true);
        }
        m_channels.erase(current);
      } else if (result.community().messages_size()) {
        result.set_request_id(0);
        const auto sent = Publish(sub->m_reply, result, true);
        if (sent == SendStatus::Queued) {
          sub->m_ack = result.community().messages().rbegin()->message_id();
        } else if (sent == SendStatus::Closed) {
          m_channels.erase(current);
        }
      }
    }
    std::unique_lock lock(m_mutex);
    m_wake.wait_for(lock, stop, 100ms, [] { return false; });
  }
}
}  // namespace pop
