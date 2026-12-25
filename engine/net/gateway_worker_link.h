// 复用到单个 Worker 的输入和状态通道；本对象的在途号只在该承载内解释。
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include "engine/net/input_forwarder.h"
#include "engine/net/observer_replication.h"
#include "engine/net/pending_replies.h"
#include "engine/net/state_channel.h"

namespace pop {

// 每个 Worker 端点各自核算转发、在途回执和观察者查询的预算。
class GatewayWorkerLink {
 public:
  // 启动关键输入与普通状态的两条 mTLS 长连接。
  GatewayWorkerLink(const GatewayNetwork& config, NetLimits limits);

  // 仅供后台安装路由时等待两个通道完成身份握手。
  bool waitReady(TimePoint deadline);

  // 原指令帧和步内毫秒透传，deadline_ms 仍在公网入口按 Unix 毫秒计时。
  void input(const SceneRoute& route, Id sequence, std::string state,
             Tick command_tick, std::uint32_t command_ms,
             std::int64_t deadline_ms, SendFrame send);

  // 可靠转发一个独立动作，作用域由当前绑定指定，重试沿用客户端原号。
  void action(const SceneRoute& route, wire::PlayerAction action,
              SendFrame send);

  // 借出该 Worker 的状态连接，调用方持有本对象直至入队完成。
  StateChannel& states() { return *m_states; }

 private:
  // 旧连接撤回后等待最后一次入队标记完成，再清理已提交的未决请求。
  void disconnected();

  // 从可信内网应答找回原输入来源、序号与权威完成步。
  void receiveReceipt(const WireBytes& bytes);

  // 输入遭拒绝与权威采纳都必须与在途请求匹配才可回送。
  void finish(Id request, Id sequence, SpaceId space, Tick tick,
              wire::InputStatus status);

  PendingReplies m_pending;                     // 本 Worker 的输入回执表。
  PendingReplies m_actions;                     // 离散动作独立关联及等待预算。
  NetLimits m_limits;                         // 输入转发的既有单连接限制。
  std::mutex m_submission;                    // 串行化异步写入队及已提交标记。
  std::unique_ptr<TlsClient> m_scene;          // 先于在途表与提交锁析构。
  std::unique_ptr<StateChannel> m_states;       // 普通采样的独立长连接。
};

}  // namespace pop
