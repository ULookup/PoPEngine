// 从标准输入读取管理命令 JSON，使用协调器凭据调用一次 Worker，输出结果 JSON。
#include <google/protobuf/util/json_util.h>
#include <grpcpp/grpcpp.h>

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

#include "engine/net/grpc_tls.h"
#include "worker_admin.grpc.pb.h"

namespace {
// 从只读环境变量取得本次部署的文件路径，报错时仅报告变量名。
std::string Required(const char* name) {
  const auto* value = std::getenv(name);
  if (!value || !*value) throw std::runtime_error(name);
  return value;
}
}  // namespace

// 运行单次有截止时间的管理 RPC；超时的写操作由调用方用原操作 ID 查询。
int main(int argc, char** argv) {
  try {
    if (argc != 2) throw std::runtime_error("usage: cluster_worker HOST:PORT");
    grpc::SslCredentialsOptions tls;
    tls.pem_root_certs = pop::ReadPem(Required("POP_CLUSTER_CA"));
    tls.pem_cert_chain = pop::ReadPem(Required("POP_CLUSTER_CERT"));
    tls.pem_private_key = pop::ReadPem(Required("POP_CLUSTER_KEY"));
    grpc::ChannelArguments args;
    if (auto* name = std::getenv("POP_CLUSTER_SERVER_NAME")) {
      args.SetSslTargetNameOverride(name);
    }
    auto stub = pop::cluster::WorkerAdmin::NewStub(
        grpc::CreateCustomChannel(argv[1], grpc::SslCredentials(tls), args));
    const std::string input{std::istreambuf_iterator<char>(std::cin), {}};
    pop::cluster::Command command;
    if (!google::protobuf::util::JsonStringToMessage(input, &command).ok()) {
      throw std::runtime_error("invalid worker command");
    }
    grpc::ClientContext context;
    if (const char* trace = std::getenv("POP_TRACEPARENT")) {
      context.AddMetadata("traceparent", trace);
      context.AddMetadata("pop-transfer-id", Required("POP_TRACE_TRANSFER_ID"));
    }
    context.set_deadline(std::chrono::system_clock::now() +
                         std::chrono::seconds(4));
    pop::cluster::Result result;
    const auto status = stub->Apply(&context, command, &result);
    if (!status.ok()) throw std::runtime_error(status.error_message());
    std::string output;
    if (!google::protobuf::util::MessageToJsonString(result, &output).ok()) {
      throw std::runtime_error("cannot encode worker reply");
    }
    std::cout << output << '\n';
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
