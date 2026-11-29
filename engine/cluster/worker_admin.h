// 声明集群模式下 Worker 的 mTLS 管理端点，服务生命期短于所管理的 Worker。
#pragma once

#include <memory>
#include <string>

#include "engine/core/config.h"
#include "engine/net/transport.h"
#include "services/game_worker.h"

namespace pop {

// 注册仅协调器可访问的管理入口。配置和 Worker 在服务停止前保持有效。
std::unique_ptr<NetworkListener> StartWorkerAdmin(const Config& config,
                                                  const std::string& instance,
                                                  GameWorker& worker);

}  // namespace pop
