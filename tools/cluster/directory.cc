// 用 etcd v3 gRPC 客户端执行线性化读与修订号条件写；目录并不授予场景写权。

#include <chrono>
#include <etcd/SyncClient.hpp>
#include <etcd/v3/action_constants.hpp>
#include <iostream>
#include <memory>
#include <stdexcept>

#include "tools/cluster/store.h"

namespace pop {
namespace {

// 单次请求的错误只输出操作和状态码，以免暴露服务凭据。
void CheckResponse(const etcd::Response& response) {
  if (!response.is_ok()) {
    throw std::runtime_error("etcd operation failed " +
                             std::to_string(response.error_code()));
  }
}

}  // namespace

void RunDirectory(std::span<char*> args, const std::string& value) {
  if (args.size() < 2) throw std::runtime_error("missing directory key");
  const auto endpoint = ClusterEnv("POP_ETCD_ENDPOINT", "http://etcd:2379");
  const auto ca = ClusterEnv("POP_ETCD_CA", "");
  std::unique_ptr<etcd::SyncClient> client;
  if (ca.empty()) {
    client = std::make_unique<etcd::SyncClient>(endpoint);
  } else {
    client = std::make_unique<etcd::SyncClient>(endpoint, ca,
                                                ClusterEnv("POP_ETCD_CERT"),
                                                ClusterEnv("POP_ETCD_KEY"), "");
  }
  client->set_grpc_timeout(std::chrono::seconds(4));
  const std::string_view op = args[0];
  const std::string key = args[1];
  if (op == "get" && args.size() == 2) {
    auto reply = client->get(key);
    if (reply.error_code() == etcdv3::ERROR_KEY_NOT_FOUND) return;
    CheckResponse(reply);
    std::cout << reply.value().created_index() << ' '
              << reply.value().modified_index() << '\n'
              << reply.value().as_string();
    return;
  }
  if (op != "cas" || args.size() != 4) {
    throw std::runtime_error("invalid directory command");
  }
  const auto revision = std::stoll(args[2]);
  const auto ttl = std::stoi(args[3]);
  int64_t lease = 0;
  if (ttl) {
    auto granted = client->leasegrant(ttl);
    CheckResponse(granted);
    lease = granted.value().lease();
    if (!lease) throw std::runtime_error("etcd returned an empty lease");
  }
  auto reply = revision ? client->modify_if(key, value, revision, lease)
                        : client->add(key, value, lease);
  if (reply.error_code() == etcdv3::ERROR_COMPARE_FAILED ||
      reply.error_code() == etcdv3::ERROR_KEY_ALREADY_EXISTS ||
      reply.error_code() == etcdv3::ERROR_KEY_NOT_FOUND) {
    std::cout << "conflict";
  } else {
    CheckResponse(reply);
    std::cout << "ok";
  }
}

}  // namespace pop
