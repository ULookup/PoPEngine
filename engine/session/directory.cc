// 只读访问节点代理发布的租约，按持久所有权实例核对描述中的身份。
#include "engine/session/directory.h"

#include <cpprest/json.h>

#include <charconv>
#include <chrono>
#include <etcd/SyncClient.hpp>
#include <memory>
#include <stdexcept>

#include "tools/cluster/store.h"

namespace pop {
namespace {

// 节点代理登记 host:port，IPv6 使用方括号。
Endpoint ParseEndpoint(const std::string& address) {
  const auto split = address.rfind(':');
  if (split == address.npos || split == 0) {
    throw std::invalid_argument("invalid registered endpoint");
  }
  auto host = address.substr(0, split);
  if (host.front() == '[' && host.back() == ']') {
    host = host.substr(1, host.size() - 2);
  }
  unsigned port = 0;
  const auto end = address.data() + address.size();
  const auto parsed = std::from_chars(address.data() + split + 1, end, port);
  if (host.empty() || parsed.ec != std::errc{} || parsed.ptr != end || !port ||
      port > 65535) {
    throw std::invalid_argument("invalid registered endpoint");
  }
  return {std::move(host), static_cast<std::uint16_t>(port)};
}
// 对当前 World 做线性化读取，目录不可达时由调用方保留原流程状态。
etcd::Response ReadRegistration(const std::string& key, bool list = false) {
  const auto endpoint = ClusterEnv("POP_ETCD_ENDPOINT", "http://etcd:2379");
  const auto ca = ClusterEnv("POP_ETCD_CA", "");
  auto client = ca.empty() ? std::make_unique<etcd::SyncClient>(endpoint)
                           : std::make_unique<etcd::SyncClient>(
                                 endpoint, ca, ClusterEnv("POP_ETCD_CERT"),
                                 ClusterEnv("POP_ETCD_KEY"), "");
  client->set_grpc_timeout(std::chrono::seconds(2));
  const auto path =
      "/popengine/" + ClusterEnv("POP_WORLD", "sample") + "/" + key;
  auto result = list ? client->ls(path, 8) : client->get(path);
  if (!result.is_ok())
    throw std::runtime_error("session registration unavailable");
  return result;
}
}  // namespace

Id ReadControlCandidate(const std::string& holder) {
  const auto result = ReadRegistration("coordinator");
  if (web::json::value::parse(result.value().as_string()).as_string() !=
          holder ||
      result.value().created_index() <= 0)
    return 0;
  return static_cast<Id>(result.value().created_index());
}

namespace {
// 校验实际租约内的实例身份，再读取调用方向对应的端点。
web::json::value WorkerRegistration(const std::string& instance) {
  if (instance.empty() || instance.size() > 96 ||
      instance.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                                 "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") !=
          instance.npos) {
    throw std::invalid_argument("invalid worker identity");
  }
  const auto result = ReadRegistration("workers/" + instance);
  auto registration = web::json::value::parse(result.value().as_string());
  if (registration.at("instance").as_string() != instance) {
    throw std::runtime_error("worker registration changed");
  }
  return registration;
}
}  // namespace

std::vector<Endpoint> PlayerShardEndpoints(std::size_t shard) {
  const auto result =
      ReadRegistration("player-shards/" + std::to_string(shard) + "/", true);
  std::vector<Endpoint> endpoints;
  for (const auto& value : result.values()) {
    endpoints.push_back(
        ParseEndpoint(web::json::value::parse(value.as_string()).as_string()));
  }
  return endpoints;
}

Endpoint ResolvePlayerEndpoint(const std::string& instance) {
  return ParseEndpoint(WorkerRegistration(instance).at("player").as_string());
}

WorkerEndpoints ResolveWorkerEndpoints(const std::string& instance) {
  const auto registration = WorkerRegistration(instance);
  return {.m_scene = ParseEndpoint(registration.at("scene").as_string()),
          .m_attach = ParseEndpoint(registration.at("attach").as_string())};
}
}  // namespace pop
