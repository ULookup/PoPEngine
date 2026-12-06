// 将认证后的公共业务投递至独立服务队列，并按物理连接维护在线频道收件。
#pragma once

#include <array>
#include <map>

#include "business.pb.h"
#include "engine/net/business_queue.h"
#include "engine/net/gateway_admission.h"

namespace pop {

// 连接的回调仅做解码和有界投递；每个域独立调用 Player 和 Platform。
class GatewayBusiness {
 public:
  // 内部业务适配器与网关同寿命。
  GatewayBusiness(NetLimits limits,
                  std::shared_ptr<GatewaySessionService> service);
  // 从当前物理连接取得可信身份，拒绝无选角身份及不匹配的消息通道。
  void submit(const wire::Envelope& frame,
              const std::shared_ptr<GatewayPeer>& peer, bool reliable,
              SendFrame reply);

 private:
  // 订阅只持有连接的弱引用，游标在可靠消息成功排入后推进。
  struct Subscription {
    std::weak_ptr<GatewayPeer> m_peer;  // 原始连接。
    Id m_character;                     // 发起订阅的角色。
    Id m_group;                         // 当前频道。
    Id m_ack = 0;                       // 已排入传输的最高消息号。
    SendFrame m_reply;                  // 原可靠聊天流。
  };
  // 取得当前角色后交给受控业务服务；失效连接的请求不再受理。
  business::Reply call(const std::shared_ptr<GatewayPeer>& peer,
                       const business::Request& request);
  // 到期拉取每个在线频道，确认权限后在原连接上推送。
  void poll(std::stop_token stop);

  NetLimits m_limits;  // 每个域独立使用的配置预算。
  std::shared_ptr<GatewaySessionService> m_service;  // 受控 RPC 客户端。
  std::mutex m_mutex;                                // 保护收件订阅及其代次。
  std::condition_variable_any m_wake;                // 停机或新增订阅时唤醒。
  std::map<std::pair<std::string, Id>, std::shared_ptr<Subscription>>
      m_channels;       // 以物理连接及频道区分旧订阅。
  std::jthread m_poll;  // 后台获取跨网关消息。
  std::array<std::unique_ptr<BusinessQueue>,
             static_cast<std::size_t>(PublicService::Count)>
      m_queues;  // 六个服务各自限流。
};
}  // namespace pop
