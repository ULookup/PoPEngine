// 从本 World 的 etcd 租约读取实际 Worker 的实时通道与实体绑定端点。
#pragma once

#include <string>
#include <vector>

#include "engine/net/transport.h"

namespace pop {

// 实时输入、复制和新会话绑定必须路由到同一进程实例。
struct WorkerEndpoints {
  Endpoint m_scene;   // Gateway 使用的实时 TLS 地址。
  Endpoint m_attach;  // Player 使用的实体绑定 RPC 地址。
};

// 校验 Control 仍是本世界候选者，返回此次候选资格的创建修订号。
Id ReadControlCandidate(const std::string& holder);

// 按持久归属提供的进程 UUID 查询当前租约，缺失或不完整时抛出异常供重试。
WorkerEndpoints ResolveWorkerEndpoints(const std::string& instance);

// 固定分片地址不可用时从短租约中取得同库的候选角色查询端点。
std::vector<Endpoint> PlayerShardEndpoints(std::size_t shard);

// 解析角色业务持有者登记的受信 Player RPC 端点。
Endpoint ResolvePlayerEndpoint(const std::string& instance);
}  // namespace pop
