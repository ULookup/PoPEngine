// 解析服务端进程配置，在启动前校验角色、队列预算和 Space 放置。

#include "engine/core/config.h"

#include <yaml-cpp/yaml.h>

#include <cmath>
#include <filesystem>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

#include "engine/scene/map_config.h"

namespace pop {
namespace {

// 从 YAML 读取整数预算或下标，校验调用方指定的下限与 int 上限。
unsigned Number(const YAML::Node& node, const std::string& key,
                int minimum = 1) {
  auto value = node[key].as<long long>(-1);
  if (value < minimum || value > std::numeric_limits<int>::max()) {
    throw std::runtime_error("invalid or missing " + key);
  }
  return static_cast<unsigned>(value);
}

// 读取 key 对应的非零标识；缺失、转换失败或为零均拒绝配置。
Id Identifier(const YAML::Node& node, const std::string& key) {
  auto value = node[key].as<Id>(0);
  if (value == 0) {
    throw std::runtime_error("invalid or missing " + key);
  }
  return value;
}

// 读取必要字符串；报错时只记录键名，保护凭据内容。
std::string RequiredText(const YAML::Node& node, const char* key) {
  const auto value = node[key].as<std::string>("");
  if (value.empty()) {
    throw std::runtime_error(std::string("missing network field ") + key);
  }
  return value;
}

// 检查 TCP/UDP 端口后才收窄为传输库的整数类型。
Endpoint ReadEndpoint(const YAML::Node& node) {
  const auto port = Number(node, "port");
  if (port > 65535) {
    throw std::runtime_error("network port outside 1..65535");
  }
  return {RequiredText(node, "host"), static_cast<std::uint16_t>(port)};
}

// 内部链路必须同时配置可信 CA、对端身份与本端密钥对。
TlsFiles ReadTls(const YAML::Node& node, bool mutual) {
  return {
      .m_ca = mutual ? RequiredText(node, "ca") : "",
      .m_certificate = RequiredText(node, "certificate"),
      .m_key = RequiredText(node, "key"),
      .m_peerName = mutual ? RequiredText(node, "peer_name") : "",
  };
}

// 会话 RPC 使用独立的双向 TLS 端点，角色决定可用的服务边界。
SessionEndpoint ReadSessionEndpoint(const YAML::Node& node) {
  return {ReadEndpoint(node), ReadTls(node["tls"], true)};
}

// 固定的 Player 端点序列用于按角色标识选择分片。
SessionConfig ReadSessions(const YAML::Node& node, const std::string& role) {
  SessionConfig config;
  if (role == "gateway") {
    config.m_auth = ReadSessionEndpoint(node["auth"]);
    const auto players = node["players"];
    if (!players.IsSequence() || !players.size()) {
      throw std::runtime_error("sessions.players requires at least one shard");
    }
    for (const auto& player : players) {
      config.m_players.push_back(ReadSessionEndpoint(player));
    }
  } else {
    config.m_storageOnly =
        role == "platform" && node["storage_only"].as<bool>(false);
    if (!config.m_storageOnly)
      config.m_listen = ReadSessionEndpoint(node["listen"]);
    if (role == "game_worker" || config.m_storageOnly ||
        (role == "platform" && (node["persistence"] || node["settlement"]))) {
      config.m_persistence = ReadSessionEndpoint(node["persistence"]);
      config.m_settlement = ReadSessionEndpoint(node["settlement"]);
    }
    if (role == "control" && node["map_authority"])
      config.m_mapAuthority = ReadSessionEndpoint(node["map_authority"]);
    if (role == "platform" && node["season_authority"]) {
      config.m_seasonAuthority = ReadSessionEndpoint(node["season_authority"]);
    }
    if (role == "game_worker") {
      config.m_attachListen = ReadSessionEndpoint(node["attach_listen"]);
      config.m_control = ReadSessionEndpoint(node["control"]);
      config.m_attachTls = ReadTls(node["attach_tls"], true);
    }
  }
  return config;
}

// 验收身份只允许装配在明确的回环地址上，避免 DNS 变化扩大信任范围。
void RequireLoopback(const Endpoint& endpoint) {
  if (endpoint.m_host != "127.0.0.1" && endpoint.m_host != "::1") {
    throw std::runtime_error("isolated_fixture requires a loopback address");
  }
}

// 验收绑定从配置读取，网关无需信任客户端声称的归属信息。
SceneBinding ReadBinding(const YAML::Node& node) {
  return {Identifier(node, "space_id"),
          {.m_entity = Identifier(node, "entity_id"),
           .m_generation = Identifier(node, "entity_generation"),
           .m_sessionEpoch = Identifier(node, "session_epoch")}};
}

// 读取每场资源组合。相对路径以进程 YAML 所在目录为基准。
std::shared_ptr<const MapConfig> ReadMap(const YAML::Node& node,
                                         const std::filesystem::path& base) {
  if (!node.IsMap()) {
    throw std::runtime_error("scene must be a mapping");
  }
  auto file = [&](const char* key) {
    const auto name = node[key].as<std::string>("");
    if (name.empty()) {
      throw std::runtime_error(std::string("missing scene.") + key);
    }
    return (base / name).lexically_normal().string();
  };
  auto map = std::make_shared<MapConfig>();
  map->m_mapFile = file("map_file");
  map->m_ruleConfigFile = file("rule_config_file");
  map->m_rulesFile = file("rules_file");
  map->m_viewRadius = node["view_radius_meters"].as<float>();
  if (node["near_radius_meters"]) {
    map->m_nearRadius = node["near_radius_meters"].as<float>();
    if (!(map->m_nearRadius > 0 && map->m_nearRadius <= map->m_viewRadius)) {
      throw std::invalid_argument("near_radius_meters outside view radius");
    }
  }
  if (const auto economy = node["economy"]) {
    if (!economy.IsMap())
      throw std::invalid_argument("scene.economy must be a mapping");
    map->m_economyEnabled = true;
    if (const auto effects = economy["item_health"]) {
      if (!effects.IsMap())
        throw std::invalid_argument("item_health must be a mapping");
      for (const auto& entry : effects) {
        const auto item = entry.first.as<Id>();
        const auto delta = entry.second.as<int>();
        if (!item || !delta || !map->m_itemHealth.emplace(item, delta).second)
          throw std::invalid_argument("invalid item_health entry");
      }
    }
  }
  const auto entities = node["entities"];
  if (!entities.IsSequence()) {
    throw std::runtime_error("scene.entities must be a sequence");
  }
  std::set<Id> ids;
  for (const auto& spawn : entities) {
    const EntityBinding binding{
        .m_entity = Identifier(spawn, "entity_id"),
        .m_generation = Identifier(spawn, "entity_generation"),
        .m_sessionEpoch = Identifier(spawn, "session_epoch"),
    };
    if (!ids.insert(binding.m_entity).second) {
      throw std::runtime_error("duplicate scene entity_id");
    }
    LifeReward reward{};
    if (const auto value = spawn["reward"]) {
      if (!map->m_economyEnabled || !value.IsMap())
        throw std::invalid_argument("spawn reward requires scene.economy");
      reward = {Identifier(value, "item"), Identifier(value, "quantity")};
    }
    map->m_spawns.push_back({binding,
                             {spawn["x"].as<float>(), spawn["y"].as<float>(),
                              spawn["z"].as<float>()},
                             reward});
  }
  return map;
}

// 按进程角色加载所需端点，缺少 network 段时沿用空载启动契约。
NetworkConfig ReadNetwork(const YAML::Node& net, const std::string& role) {
  NetworkConfig config;
  if (!net) {
    return config;
  }
  if (!net.IsMap()) {
    throw std::runtime_error("network must be a mapping");
  }
  if (const auto limits = net["limits"]) {
    config.m_limits = {
        .m_maxConnections = Number(limits, "max_connections"),
        .m_queueEntries = Number(limits, "queue_entries"),
        .m_queueBytes = Number(limits, "queue_bytes"),
        .m_timeout = Milliseconds(Number(limits, "timeout_ms")),
    };
  }

  const auto fixture = net["isolated_fixture"];
  if (role == "gateway") {
    GatewayNetwork gateway{
        ReadEndpoint(net["ingress"]),
        net["scene"] ? ReadEndpoint(net["scene"]) : Endpoint{},
        ReadTls(net["public_tls"], false),
        ReadTls(net["tls"], true),
        {}};
    if (fixture) {
      RequireLoopback(gateway.m_ingress);
      RequireLoopback(gateway.m_scene);
      gateway.m_fixture = FixtureRoute{
          .m_route = {.m_target = ReadBinding(fixture),
                      .m_worker = RequiredText(fixture, "worker_instance_id"),
                      .m_ownerEpoch =
                          fixture["space_owner_epoch"]
                              ? Identifier(fixture, "space_owner_epoch")
                              : INITIAL_SPACE_OWNER_EPOCH},
          .m_tokenFile = RequiredText(fixture, "token_file")};
    }
    config.m_service = std::move(gateway);
  } else if (role == "game_worker") {
    if (config.m_limits.m_maxConnections < 2) {
      throw std::runtime_error(
          "Scene needs separate input and state connections");
    }
    SceneNetwork scene{
        ReadEndpoint(net["scene"]), ReadTls(net["tls"], true), {}};
    if (fixture) {
      RequireLoopback(scene.m_endpoint);
      scene.m_fixture = ReadBinding(fixture);
    }
    config.m_service = std::move(scene);
  } else if (role == "platform") {
    config.m_service = PlatformNetwork{ReadEndpoint(net["http"])};
  } else if (role == "control") {
    config.m_service =
        ControlNetwork{ReadEndpoint(net["rpc"]), ReadTls(net["tls"], true)};
  }
  return config;
}

}  // namespace

Config LoadConfig(const std::string& path, const std::string& role) {
  auto yaml = YAML::LoadFile(path);
  Config config;
  if (yaml["role"].as<std::string>("") != role) {
    throw std::runtime_error("role must be " + role);
  }

  config.m_logEntries = Number(yaml, "log_entries");
  config.m_network = ReadNetwork(yaml["network"], role);
  if (const auto sessions = yaml["sessions"]) {
    if (!yaml["network"] || yaml["network"]["isolated_fixture"]) {
      throw std::runtime_error("sessions requires a dedicated service network");
    }
    config.m_sessions = ReadSessions(sessions, role);
  }
  if (role == "gateway" && yaml["network"] && !config.m_sessions &&
      !yaml["network"]["scene"]) {
    throw std::runtime_error("missing network.scene");
  }
  if (role != "game_worker") {
    return config;
  }

  if (const auto regions = yaml["regions"]) {
    RegionConfig map;
    if (regions["listen"]) {
      if (yaml["network"] || config.m_sessions || yaml["cluster"] ||
          yaml["spaces"])
        throw std::runtime_error("region peer cannot accept public sessions");
      map.m_listen = ReadSessionEndpoint(regions["listen"]);
      map.m_mapFile = RequiredText(regions, "map_file");
      config.m_regions = std::move(map);
      return config;
    }
    if (!config.m_sessions || !regions["peers"].IsSequence() ||
        !regions["peers"].size() || regions["peers"].size() > 63)
      throw std::runtime_error("invalid region peers");
    for (const auto& peer : regions["peers"])
      map.m_peers.push_back(ReadSessionEndpoint(peer));
    const auto read = [&](const char* name, std::vector<float>& edges) {
      if (!regions[name].IsSequence() || regions[name].size() > 255)
        throw std::runtime_error("invalid region edges");
      for (const auto& edge : regions[name]) {
        const auto coordinate = edge.as<float>();
        if (!std::isfinite(coordinate) ||
            (!edges.empty() && coordinate <= edges.back()))
          throw std::runtime_error("region edges must be increasing");
        edges.push_back(coordinate);
      }
    };
    read("x", map.m_x);
    read("z", map.m_z);
    map.m_balance = regions["balance"].as<bool>(false);
    const auto count = (map.m_x.size() + 1) * (map.m_z.size() + 1);
    if (count < 2 || count > 256 || !regions["owners"].IsSequence() ||
        regions["owners"].size() != count)
      throw std::runtime_error("invalid region layout");
    for (const auto& owner : regions["owners"]) {
      auto index = owner.as<unsigned>();
      if (index > map.m_peers.size())
        throw std::runtime_error("invalid region owner");
      map.m_owners.push_back(index);
    }
    config.m_regions = std::move(map);
  }
  if (const auto cluster = yaml["cluster"]) {
    WorkerClusterConfig settings{ReadEndpoint(cluster["rpc"]),
                                 ReadTls(cluster["tls"], true),
                                 RequiredText(cluster, "artifact"),
                                 {}};
    const auto base = std::filesystem::path(path).parent_path();
    const auto releases = cluster["releases"];
    if (releases && !releases.IsMap()) {
      throw std::runtime_error("cluster.releases must be a mapping");
    }
    for (const auto& item : releases) {
      const auto files =
          std::make_pair(base / RequiredText(item.second, "rule_config_file"),
                         base / RequiredText(item.second, "rules_file"));
      if (!settings.m_releases.emplace(item.first.as<std::string>(), files)
               .second) {
        throw std::runtime_error("duplicate cluster release package");
      }
    }
    config.m_cluster = std::move(settings);
  }
  config.m_playerShards = Number(yaml, "player_shards");
  config.m_sceneShards = Number(yaml, "scene_shards");
  config.m_computeThreads = Number(yaml, "compute_threads");

  auto queues = yaml["queues"];
  if (!queues.IsMap()) {
    throw std::runtime_error("missing queues");
  }

  unsigned index = 0;  // 与 Lane 枚举对应的预算下标。
  for (const auto* name : {"control", "input", "result", "background"}) {
    auto queue = queues[name];
    if (!queue.IsMap()) {
      throw std::runtime_error(std::string("missing queues.") + name);
    }
    try {
      config.m_budgets[index++] = {Number(queue, "max_entries"),
                                   Number(queue, "max_bytes"),
                                   Milliseconds(Number(queue, "max_age_ms")),
                                   Number(queue, "per_source")};
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string("queues.") + name + ": " +
                               error.what());
    }
  }

  auto spaces = yaml["spaces"];
  if (!spaces.IsSequence()) {
    throw std::runtime_error("spaces must be a sequence");
  }

  std::set<SpaceId> bound;  // 已绑定的 Space 标识，用于拒绝重复分配。
  for (const auto& node : spaces) {
    SpaceConfig space{Identifier(node, "space_id"),
                      Number(node, "scene_shard", 0)};
    if (!bound.insert(space.m_id).second) {
      throw std::runtime_error("duplicate space_id");
    }
    if (space.m_shard >= config.m_sceneShards) {
      throw std::runtime_error("scene_shard outside scene_shards");
    }
    if (const auto scene = node["scene"]) {
      space.m_scene = ReadMap(scene, std::filesystem::path(path).parent_path());
    }
    config.m_spaces.push_back(std::move(space));
  }
  return config;
}

}  // namespace pop
