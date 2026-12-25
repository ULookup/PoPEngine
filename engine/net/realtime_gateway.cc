// 将 TCP/TLS 与 QUIC 公网连接绑定到已认证角色，按可信路由投递输入与复制请求。
// 回环样例独立使用显式配置的身份，各连接的会话与基线状态独立。
#include <openssl/crypto.h>

#include <array>
#include <fstream>
#include <stdexcept>
#include <utility>

#include "engine/net/gateway_admission.h"
#include "engine/net/gateway_assets.h"
#include "engine/net/gateway_business.h"
#include "engine/net/gateway_worker_link.h"
#include "engine/net/quic_transport.h"
#include "engine/net/realtime.h"
#include "engine/net/tls_transport.h"
#include "engine/net/wire_frame.h"

namespace pop {
namespace {

// 隔离驱动每次验收生成一份独立的 32 字节随机凭据。
using FixtureToken = std::array<char, 32>;

// 只读取预期长度，避免误将其他文件作为验收密钥。
FixtureToken ReadToken(const std::string& path) {
  FixtureToken token;
  std::ifstream file(path, std::ios::binary);
  if (!file.read(token.data(), token.size()) ||
      file.peek() != std::char_traits<char>::eof()) {
    throw std::runtime_error("invalid isolated fixture token file");
  }
  return token;
}

// 两种传输均为每条物理连接复制一次该上下文，首次合法使用时分配对象。
struct PublicConnection {
  std::shared_ptr<GatewayPeer> m_peer;  // 正式连接的身份和已安装的角色路由。
  std::shared_ptr<ObserverReplication> m_fixtureObserver;  // 回环复制水位。
};

// 正式和隔离输入均携带场景步号、步内毫秒与完整状态。目标时刻由场景限制。
bool ValidInput(const auto& input, std::optional<QuicChannel> channel) {
  return channel != QuicChannel::Stream && input.input_seq() &&
         input.command_tick() && input.command_ms() < TICK_STEP.count() &&
         !input.state().empty() && input.state().size() <= MAX_CONTROL_BYTES;
}

// 网关持有适配器，逆序析构使公网回调退出后才停止会话与 Worker 通道。
class RealtimeGateway final : public NetworkListener {
 public:
  // 身份由受控会话服务授权，离线配置可只装配隔离样例入口。
  RealtimeGateway(const GatewayNetwork& config, NetLimits limits,
                  std::shared_ptr<GatewaySessionService> service) {
    if (config.m_fixture) {
      m_token = ReadToken(config.m_fixture->m_tokenFile);
      m_fixture = config.m_fixture->m_route;
      m_fixtureLink = std::make_unique<GatewayWorkerLink>(config, limits);
    }
    if (service) {
      m_business = std::make_unique<GatewayBusiness>(limits, service);
      m_assets = std::make_unique<GatewayAssets>(limits, service);
      m_admission = std::make_unique<GatewayAdmission>(config, limits,
                                                       std::move(service));
    }
    auto receive = [this, connection = PublicConnection{}](
                       WireBytes bytes, SendFrame reply,
                       std::optional<QuicChannel> channel) mutable {
      forward(bytes, std::move(reply), connection, channel);
    };
    m_tcp = StartTlsListener(
        config.m_ingress, config.m_publicTls, limits,
        [receive](WireBytes bytes, SendFrame reply) mutable {
          receive(std::move(bytes), std::move(reply), std::nullopt);
        });
    m_quic = StartQuicListener(config.m_ingress, config.m_publicTls, limits,
                               receive);
  }

 private:
  // 仅当显式安装了回环身份且等长凭据匹配时才允许样例协议。
  bool authorized(const std::string& token) const {
    return m_fixture && token.size() == m_token.size() &&
           CRYPTO_memcmp(token.data(), m_token.data(), m_token.size()) == 0;
  }

  // 从该物理连接取得已安装的可信路由，继续以同一个不可变绑定处理此帧。
  void characterMessage(const wire::Envelope& frame, SendFrame reply,
                        const std::shared_ptr<GatewayPeer>& peer,
                        std::optional<QuicChannel> channel,
                        std::int64_t expires) {
    std::shared_ptr<GatewayAvatar> avatar;
    bool revoked = false;
    if (peer) {
      std::lock_guard lock(peer->m_mutex);
      avatar = peer->m_avatar;
      revoked = peer->m_revoked;
    }
    if (frame.message_type() == wire::PLAYER_ACTION) {
      wire::PlayerAction action;
      if (!action.ParseFromString(frame.payload()) || !frame.receipt_id() ||
          !ValidAction(action) || !action.command_tick() ||
          action.command_ms() >= TICK_STEP.count() ||
          channel == QuicChannel::Datagram || !avatar || revoked ||
          !avatar->m_observer->controlReady()) {
        ReplyToAction(reply, 0, action.request_id(), 0, 0,
                      revoked ? wire::STALE : wire::REJECTED);
        return;
      }
      NotifyReceived(reply, frame);
      // 网关可以收紧客户端截止时间。当前已过期的重试也交给 Scene 查原结果。
      action.DiscardUnknownFields();
      if (!action.expires_at_unix_ms() ||
          action.expires_at_unix_ms() > expires) {
        action.set_expires_at_unix_ms(expires);
      }
      avatar->m_link->action(avatar->m_route, std::move(action),
                             BoundReply(peer, avatar, std::move(reply), true));
      return;
    }
    if (frame.message_type() == wire::PLAYER_INPUT) {
      wire::PlayerInput input;
      if (!input.ParseFromString(frame.payload()) || !frame.receipt_id() ||
          !ValidInput(input, channel) || !avatar || revoked ||
          !avatar->m_observer->controlReady()) {
        ReplyToInput(reply, 0, input.input_seq(), 0, 0,
                     revoked ? wire::STALE : wire::REJECTED);
        return;
      }
      NotifyReceived(reply, frame);
      avatar->m_link->input(
          avatar->m_route, input.input_seq(), std::move(*input.mutable_state()),
          input.command_tick(), input.command_ms(), expires,
          BoundReply(peer, avatar, std::move(reply), true));
      return;
    }
    wire::ReplicaPoll poll;
    if (!poll.ParseFromString(frame.payload()) || !poll.query_id() ||
        poll.feedback_size() > MAX_OBSERVER_BLOCKS || !avatar || revoked ||
        ((poll.subscribe() || avatar->m_observer->streaming()) &&
         (channel == QuicChannel::Datagram ||
          bool(poll.focus_entity_id()) != bool(poll.focus_generation())))) {
      ReplyReplicaStatus(
          reply, poll.query_id(), 0,
          revoked ? wire::STATE_STALE_ROUTE : wire::STATE_REJECTED);
      return;
    }
    poll.DiscardUnknownFields();
    ReplicationRequest request{
        .m_queryId = poll.query_id(),
        .m_feedback = std::move(*poll.mutable_feedback()),
        .m_focus = poll.focus_entity_id(),
        .m_focusGeneration = poll.focus_generation()};
    auto bound = BoundReply(peer, avatar, std::move(reply));
    auto& states = avatar->m_link->states();
    if (poll.subscribe() || avatar->m_observer->streaming()) {
      states.subscribe(std::move(request), avatar->m_route, avatar->m_observer,
                       std::move(bound));
    } else {
      states.replicate(std::move(request), avatar->m_route, avatar->m_observer,
                       std::move(bound));
    }
  }

  // 仅处理已发布的隔离驱动消息，样例令牌无法授予账号或正式路由。
  void fixtureMessage(const wire::Envelope& frame, SendFrame reply,
                      PublicConnection& connection,
                      std::optional<QuicChannel> channel,
                      std::int64_t expires) {
    if (frame.message_type() == wire::SAMPLE_REPLICA_POLL) {
      wire::SampleReplicaPoll poll;
      if (!poll.ParseFromString(frame.payload()) || !poll.query_id() ||
          poll.feedback_size() > MAX_OBSERVER_BLOCKS ||
          !authorized(poll.fixture_token())) {
        ReplyReplicaStatus(reply, poll.query_id(), 0, wire::STATE_REJECTED);
      } else {
        if (!connection.m_fixtureObserver) {
          connection.m_fixtureObserver =
              std::make_shared<ObserverReplication>();
        }
        poll.DiscardUnknownFields();
        m_fixtureLink->states().replicate(
            {.m_queryId = poll.query_id(),
             .m_feedback = std::move(*poll.mutable_feedback())},
            *m_fixture, connection.m_fixtureObserver, std::move(reply));
      }
      return;
    }
    if (frame.message_type() == wire::SAMPLE_STATE_QUERY) {
      wire::SampleStateQuery query;
      if (!query.ParseFromString(frame.payload()) || !query.query_id() ||
          !authorized(query.fixture_token())) {
        ReplyStateStatus(reply, query.query_id(), 0, wire::STATE_REJECTED);
      } else {
        m_fixtureLink->states().query(query.query_id(), *m_fixture,
                                      std::move(reply));
      }
      return;
    }
    wire::SampleInput sample;
    if (!sample.ParseFromString(frame.payload()) ||
        !authorized(sample.fixture_token()) ||
        !ValidInput(sample, channel)) {
      ReplyToInput(reply, 0, sample.input_seq(), 0, 0, wire::REJECTED);
      return;
    }
    m_fixtureLink->input(*m_fixture, sample.input_seq(),
                         std::move(*sample.mutable_state()), sample.command_tick(),
                         sample.command_ms(), expires, std::move(reply));
  }

  // 认证命令只走可靠通道；输入和采样共享同一物理连接已安装的可信身份。
  void forward(const WireBytes& bytes, SendFrame reply,
               PublicConnection& connection,
               std::optional<QuicChannel> channel) {
    const auto expires = UnixMilliseconds() + INPUT_LIFETIME.count();
    auto frame = DecodeFrame(bytes);
    if (!frame) {
      ReplyToInput(reply, 0, 0, 0, 0, wire::REJECTED);
      return;
    }
    if (channel && ((channel == QuicChannel::Chat) !=
                    (frame->message_type() == wire::CHAT_COMMAND))) {
      return;
    }
    switch (frame->message_type()) {
      case wire::PUBLIC_COMMAND:
        if (FootEnabled()) break;
        [[fallthrough]];
      case wire::CHAT_COMMAND:
        if (m_business) {
          m_business->submit(*frame, connection.m_peer,
                             channel != QuicChannel::Datagram,
                             std::move(reply));
          return;
        }
        break;
      case wire::PURCHASE:
      case wire::ITEM_USE:
        if (FootEnabled()) break;
        [[fallthrough]];
      case wire::PURCHASE_QUERY:
      case wire::COMBAT_INTENT:
      case wire::MINING_COMMAND:
      case wire::ITEM_USE_QUERY:
        if (m_assets) {
          m_assets->submit(*frame, connection.m_peer,
                           channel != QuicChannel::Datagram, std::move(reply));
          return;
        }
        break;
      case wire::LEAVE_WORLD:
      case wire::QUERY_LEAVE:
        if (!FootEnabled()) break;
        [[fallthrough]];
      case wire::SELECT_CHARACTER:
      case wire::BIND_CONNECTION:
      case wire::ENTER_WORLD:
      case wire::RECONNECT:
        if (m_admission) {
          if (!connection.m_peer) {
            connection.m_peer = std::make_shared<GatewayPeer>();
          }
          m_admission->submit(*frame, connection.m_peer,
                              channel != QuicChannel::Datagram,
                              std::move(reply));
          return;
        }
        break;
      case wire::PLAYER_INPUT:
      case wire::PLAYER_ACTION:
      case wire::REPLICA_POLL:
        characterMessage(*frame, std::move(reply), connection.m_peer, channel,
                         expires);
        return;
      case wire::SAMPLE_REPLICA_POLL:
      case wire::SAMPLE_STATE_QUERY:
      case wire::SAMPLE_INPUT:
        fixtureMessage(*frame, std::move(reply), connection, channel, expires);
        return;
      default:
        break;
    }
    ReplyToInput(reply, 0, 0, 0, 0, wire::UNSUPPORTED);
  }

  std::optional<SceneRoute> m_fixture;               // 只用于回环夹具的目标。
  FixtureToken m_token{};                            // 启动时注入的验收凭据。
  std::unique_ptr<GatewayWorkerLink> m_fixtureLink;  // 静态验收的 Worker 通道。
  std::unique_ptr<GatewayAdmission>
      m_admission;                          // 正式会话与动态 Worker 通道。
  std::unique_ptr<GatewayBusiness> m_business;  // 公共服务和在线频道。
  std::unique_ptr<GatewayAssets> m_assets;  // 角色分片资产通道。
  std::unique_ptr<NetworkListener> m_tcp;   // TCP/TLS 兼容入口。
  std::unique_ptr<NetworkListener> m_quic;  // MsQuic 公网入口。
};

}  // namespace

std::unique_ptr<NetworkListener> StartRealtimeGateway(
    const GatewayNetwork& config, NetLimits limits,
    std::shared_ptr<GatewaySessionService> sessions) {
  return std::make_unique<RealtimeGateway>(config, limits, std::move(sessions));
}

}  // namespace pop
