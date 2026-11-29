// Platform 显式安装认证后端时，在健康监听器上同时提供内网票据签发端点。
#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "engine/net/transport.h"

namespace pop {

class AuthBackend;

// 仅从专用认证线程解析表单与校验口令。返回 HTTP 状态，成功时填写票据原文。
unsigned IssueTicketForm(AuthBackend& backend, std::string_view form,
                         std::string& ticket);

// 监听原有健康查询和 POST /auth/ticket。认证计算与数据库等待在独立线程执行。
std::unique_ptr<NetworkListener> StartPlatformHealth(
    Endpoint endpoint, NetLimits limits, std::shared_ptr<AuthBackend> backend);

}  // namespace pop
