// 把可信角色的可靠资产命令移交给独立业务线程，网络回调只做校验和有界入队。
#pragma once

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

#include "engine/net/gateway_admission.h"

namespace pop {

// 一个 Gateway 共用有界资产队列，阻塞的 Player RPC 独立于战斗和会话处理。
class GatewayAssets {
 public:
  // 业务适配器与队列一同存活，限额沿用网关部署设置。
  GatewayAssets(NetLimits limits,
                std::shared_ptr<GatewaySessionService> service);
  // 在原连接上校验可靠通道、当前角色和请求字段，再向角色分片投递。
  void submit(const wire::Envelope& frame,
              const std::shared_ptr<GatewayPeer>& peer, bool reliable,
              SendFrame reply);

 private:
  // 角色与会话信息来自网关已授权的绑定，全程持有值副本。
  struct Command {
    AssetRequest m_request;  // 可信身份和首次发送的业务参数。
    SpaceId m_space;         // 道具预期生效的 Space。
    Id m_generation;         // 道具目标 Avatar 的生命周期。
    bool m_itemUse;          // 操作域为消耗品或购买。
    bool m_query;            // 此操作是否只查询原事务。
    TimePoint m_deadline;    // 尚未受理时的单调时钟截止点。
    SendFrame m_reply;       // 仅向原物理连接投递的可靠结果。
  };
  // 逐项运行 RPC，已受理操作的未知结果留给原请求号查询。
  void run(std::stop_token stop);

  NetLimits m_limits;  // 本队列的条目、字节及时间限额。
  std::shared_ptr<GatewaySessionService>
      m_service;                       // 部署的 mTLS Player 客户端。
  std::mutex m_mutex;                  // 保护待受理命令。
  std::condition_variable_any m_wake;  // 收件和退出唤醒业务线程。
  std::deque<Command> m_pending;       // 等待 Player RPC 的命令。
  std::jthread m_thread;               // 先退出线程再释放其依赖。
};

}  // namespace pop
