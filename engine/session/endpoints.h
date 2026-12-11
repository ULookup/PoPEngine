// 根据进程职责建立内部会话 RPC 边界，进程先停止监听再释放 Worker 和认证后端。
#pragma once

#include <memory>
#include <string>

#include "engine/net/gateway_sessions.h"
#include "engine/session/config.h"

namespace pop {
class AuthBackend;
class GameWorker;

// 为 Gateway 建立到 Auth 和各 Player 分片的有截止时间客户端。
std::shared_ptr<GatewaySessionService> CreateGatewaySessions(
    const SessionConfig& config);

// Platform 的票据消费入口，仅供获授权的 Gateway 访问。
std::unique_ptr<NetworkListener> ListenAuth(const SessionConfig& config,
                                            NetLimits limits,
                                            std::shared_ptr<AuthBackend> auth);

// Control 独立的游戏证书端点，持久登记和查询换图申请。
std::unique_ptr<NetworkListener> ListenMapAuthority(
    const SessionEndpoint& endpoint, NetLimits limits);

// 在 Control 的进程任期内分配并完成席位。
std::unique_ptr<NetworkListener> ListenAdmissionControl(
    const SessionConfig& config, NetLimits limits, std::string holder);

// Player 接收入场与重连，Scene 在单独的授权端点接受绑定指令。
std::unique_ptr<NetworkListener> ListenPlayer(const SessionConfig& config,
                                              NetLimits limits,
                                              const std::string& instance,
                                              GameWorker& worker,
                                              bool assets_enabled);
// Scene 的绑定监听器只接收受信 Player 发来的权威席位信息。
std::unique_ptr<NetworkListener> ListenScene(const SessionConfig& config,
                                             NetLimits limits,
                                             const std::string& instance,
                                             GameWorker& worker);
}  // namespace pop
