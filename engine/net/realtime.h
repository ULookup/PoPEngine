// 将两种公网传输接入同一网关路由，并将内部输入批次投递到 GameWorker。
#pragma once

#include <memory>
#include <string>

#include "engine/net/settings.h"

namespace pop {
class GameWorker;
class GatewaySessionService;

// 启动到 Scene 的 mTLS 长连接和两个公网监听器，持有全部网关回调。
std::unique_ptr<NetworkListener> StartRealtimeGateway(
    const GatewayNetwork& config, NetLimits limits,
    std::shared_ptr<GatewaySessionService> sessions = {});

// 开始接收发往本实例的输入；静态场可绑定验收实体，集群场等待权威激活。
std::unique_ptr<NetworkListener> StartSceneIngress(const SceneNetwork& config,
                                                   NetLimits limits,
                                                   const std::string& instance,
                                                   GameWorker& worker,
                                                   bool standby = false);

}  // namespace pop
