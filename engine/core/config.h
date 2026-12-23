// 声明服务端进程的启动配置及其 YAML 加载入口。

#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "engine/core/types.h"
#include "engine/net/settings.h"
#include "engine/session/config.h"

namespace pop {

// 受协调器证书保护的 Worker 管理端点和本地只读发布清单。
struct WorkerClusterConfig {
  Endpoint m_rpc;          // 独立的控制监听地址。
  TlsFiles m_tls;          // 允许的协调器身份及 Worker 证书。
  std::string m_artifact;  // 随部署发布的二进制制品版本。
  // 包名映射到配置与 Lua 源文件，路径在配置装配阶段解析。
  std::map<std::string, std::pair<std::string, std::string>> m_releases;
};

// 每个矩形区域有一个计算节点。下标 0 是本机，其余按 peers 的声明顺序。
struct RegionConfig {
  std::optional<SessionEndpoint> m_listen;  // 专用区域执行节点的受信端口。
  std::vector<SessionEndpoint> m_peers;     // 主场景可用的远端节点。
  std::string m_mapFile;                    // 区域端使用的烘焙资源。
  std::vector<float> m_x, m_z;              // 递增的 X/Z 分界坐标，单位米。
  std::vector<unsigned> m_owners;           // 以 Z 为行、X 为列的分配表。
  bool m_balance = false;                   // 允许 Control 调整区域分配。
};

// 校验后的本地进程配置；GameWorker 使用其中的线程和 Space 配置。
struct Config {
  std::size_t m_logEntries{};         // 异步日志队列能容纳的条数。
  unsigned m_playerShards{};          // 要启动的 Player 执行分片数。
  unsigned m_sceneShards{};           // 要启动的 Scene 执行分片数。
  unsigned m_computeThreads{};        // 处理只读任务的计算线程数。
  Budgets m_budgets{};                // 每个 Space 创建邮箱时采用的通道预算。
  std::vector<SpaceConfig> m_spaces;  // 本 Worker 承载的 Space 及其分片。
  std::optional<SessionConfig> m_sessions{};  // 显式装配的账号与场景接入端点。
  std::optional<RegionConfig> m_regions{};    // 仅在分区模式装配。
  NetworkConfig m_network;            // 可选的角色网络配置。
  std::optional<WorkerClusterConfig> m_cluster{};  // 集群 Worker 只读预热。
};

// 从 path 读取与 role 匹配的配置；缺项或绑定冲突时抛出异常。
Config LoadConfig(const std::string& path, const std::string& role);

}  // namespace pop
