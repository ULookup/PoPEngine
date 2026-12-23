// Gateway 在原连接的收件回调中按到达顺序将完整控制输入提交到异步 TLS 队列。
#pragma once

#include <functional>
#include <string>

#include "engine/net/tls_transport.h"
#include "realtime.pb.h"

namespace pop {

// 网关没有场景的计划步和控制版本，不能在转发前替换某个角色的早期输入。
class InputForwarder {
 public:
  // 按请求号、输入序号和场景编号通知网关未交给场景执行的结果。
  using Refusal = std::function<void(Id, Id, SpaceId, wire::InputStatus)>;

  // 借用与离散动作共用的有界发送队列，提交后不等待套接字写入。
  InputForwarder(TlsClient& client, NetLimits limits, Refusal on_refusal);

  // 在一次调用内编码一条完整输入，保持原截止时间和绑定代次。
  void post(SpaceId space, Id owner_epoch, const std::string& worker,
            wire::RoutedInput input);

 private:
  TlsClient& m_client;  // 当前 GameWorker 的异步输入通道。
  NetLimits m_limits;   // 单条输入也不能超出连接的条数和字节限制。
  Refusal m_onRefusal;  // 通过原请求号从网关的在途表取出回执目标。
};

}  // namespace pop
