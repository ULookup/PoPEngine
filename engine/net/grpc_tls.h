// 为内部控制 RPC 读取证书并建立按对端 SAN 授权的双向认证。
#pragma once

#include <grpcpp/security/server_credentials.h>

#include <memory>
#include <string>

#include "engine/net/transport.h"

namespace pop {

// 从受控路径读取 PEM；读取失败时只报告错误类别。
std::string ReadPem(const std::string& path);

// 建立服务端凭据，要求证书链与配置的对端名称同时匹配。
std::shared_ptr<grpc::ServerCredentials> ControlCredentials(
    const TlsFiles& files);

}  // namespace pop
