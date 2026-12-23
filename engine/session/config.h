// 描述四类服务的会话 RPC 监听与拨号配置，证书身份按调用方向独立校验。
#pragma once

#include <optional>
#include <vector>

#include "engine/net/transport.h"

namespace pop {

// 双向 TLS 的一个命名端点，peer_name 表示此方向允许的对端身份。
struct SessionEndpoint {
  Endpoint m_endpoint;  // 监听地址或拨号目标。
  TlsFiles m_tls;       // 本机证书、私钥、信任根及对端名称。
};

// 当前进程实际启用的阶段六服务；角色无关的端点保持空置。
struct SessionConfig {
  bool m_storageOnly = false;  // 额外角色库实例不重复启动公共域协调器与登录。
  std::optional<SessionEndpoint>
      m_persistence;                            // Worker 与 Platform 角色业务。
  std::optional<SessionEndpoint> m_settlement;  // 独立战斗记录与恢复通道。
  std::optional<SessionEndpoint> m_mapAuthority;  // Control 接受游戏换图授权。
  std::optional<SessionEndpoint> m_listen;        // Auth、Player 或 Control。
  std::optional<SessionEndpoint>
      m_seasonAuthority;  // Platform 接受游戏积分与发信命令。
  std::optional<SessionEndpoint> m_attachListen;  // Scene 仅接受 Player。
  std::optional<SessionEndpoint> m_auth;          // Gateway 消费票据。
  std::vector<SessionEndpoint> m_players;         // 固定的角色分片端点序列。
  std::optional<SessionEndpoint> m_control;       // Player 申请或完成席位。
  std::optional<TlsFiles> m_attachTls;            // Player 拨号至在任 Scene。
};

}  // namespace pop
