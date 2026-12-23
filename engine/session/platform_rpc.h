// 仅用于 GameWorker 与 Platform 的内部业务通道。共享完成队列只负责通知，
// 串行事务的等待由已有 Player 后台执行器或日志投递线程承担。
#pragma once

#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <stdexcept>
#include <utility>

#include "engine/net/transport.h"
#include "engine/session/config.h"

namespace pop {

// 所有会话端点沿用同一地址与 TLS 规则。
std::string SessionAddress(const Endpoint& endpoint);
// dedicated 启用进程内独立的 HTTP/2 连接池。
std::shared_ptr<grpc::Channel> SessionChannel(const SessionEndpoint& remote,
                                              bool dedicated = false);
// 在 Platform 查角色承载，空字符串表示沿用原路由。
std::string PlatformOwner(Id character, const std::string& instance,
                          std::chrono::system_clock::time_point deadline);

// 只在启用会话的 Worker 装配。返回值持有通道直到所有逻辑执行器退出。
std::unique_ptr<NetworkListener> ConnectPlatform(const SessionConfig& settings);
// Platform 内部业务服务与公共登录端口使用不同的对端身份和并发预算。
std::unique_ptr<NetworkListener> ListenPersistence(
    const SessionConfig& settings, NetLimits limits, bool assets_enabled);
// 无会话的纯集群进程未配置业务通道。
bool PlatformEnabled();
// 由启动握手确认该 Platform 是否运行通用资产投递。
bool PlatformAssetsEnabled();
// 建立内部角色资产服务。
std::unique_ptr<grpc::Service> MakeAssetStore(bool enabled);
// 角色、世界业务的共享 gRPC 连接。
std::shared_ptr<grpc::Channel> PlatformChannel();
// 战斗决定独立于业务查询的 HTTP/2 连接。
std::shared_ptr<grpc::Channel> CombatChannel();
// 唯一由完成线程消费的出站队列。
grpc::CompletionQueue* PlatformCompletions();

// 一次异步调用必须存活至 Finish，gRPC 完成线程只唤醒后台业务执行者。
struct PlatformCall {
  grpc::ClientContext m_context;  // 持有截止时间和调用元数据。
  grpc::Status m_status;          // 传输失败保留未知结果。
  std::promise<bool> m_finished;  // 通知持有响应的后台线程。
};

// 只允许后台业务执行器调用。场景与角色分片仍按邮箱回投，无网络等待。
// 发起端传入生成的 Async 方法，所有 RPC 共用完成队列和原三秒截止。
template <class Reply, class Start>
Reply AwaitPlatform(Start&& start,
                    std::chrono::system_clock::time_point deadline =
                        std::chrono::system_clock::time_point::max()) {
  const auto now = std::chrono::system_clock::now();
  if (now >= deadline) throw std::runtime_error("platform deadline expired");
  PlatformCall call;
  call.m_context.set_deadline(
      std::min(deadline, now + std::chrono::seconds(3)));
  Reply reply;
  auto done = call.m_finished.get_future();
  auto reader = start(&call.m_context, PlatformCompletions());
  if (!reader) throw std::runtime_error("platform call unavailable");
  reader->Finish(&reply, &call.m_status, &call);
  if (!done.get()) throw std::runtime_error("platform result unknown");
  if (!call.m_status.ok())
    throw std::runtime_error(call.m_status.error_message());
  return reply;
}

}  // namespace pop
