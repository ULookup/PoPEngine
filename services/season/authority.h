// 在 Platform 的独立 mTLS 监听器上装配仅可信游戏服务可调用的赛季与邮件接口。
#pragma once

#include <memory>

#include "engine/session/config.h"

namespace pop {
// 对端证书的 SAN 必须匹配端点配置，数据库操作由有界业务队列执行。
std::unique_ptr<NetworkListener> StartSeasonAuthority(
    const SessionEndpoint& endpoint, NetLimits limits);
}  // namespace pop
