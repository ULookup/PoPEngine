// 进程级区域模拟装配。场景端复用已有控制通道，区域端只接收计算请求。
#pragma once
#include <memory>
#include <string>

#include "engine/core/config.h"
#include "engine/net/transport.h"

namespace pop {
// 同一程序可以承载主场景和本地区域，也可独立承载远端区域。
std::unique_ptr<NetworkListener> StartRegions(const Config& config,
                                              const std::string& instance);
}  // namespace pop
