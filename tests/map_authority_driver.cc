// 使用隔离游戏服务证书申请或查询正式换图，从标准输入读 Protobuf 文本。
#include <google/protobuf/text_format.h>
#include <grpcpp/grpcpp.h>

#include <chrono>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>

#include "engine/net/grpc_tls.h"
#include "session_rpc.grpc.pb.h"

// 发起一次有截止时间的 RPC，输出持久进度或 gRPC 错误码。
int main(int argc, char** argv) {
  if (argc != 6) return 2;
  grpc::SslCredentialsOptions tls;
  tls.pem_root_certs = pop::ReadPem(argv[2]);
  tls.pem_cert_chain = pop::ReadPem(argv[3]);
  tls.pem_private_key = pop::ReadPem(argv[4]);
  grpc::ChannelArguments args;
  args.SetSslTargetNameOverride("coordinator");
  auto stub = pop::session::MapAuthority::NewStub(
      grpc::CreateCustomChannel(argv[1], grpc::SslCredentials(tls), args));
  const std::string body(std::istreambuf_iterator<char>(std::cin), {});
  grpc::ClientContext ctx;
  ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(4));
  pop::session::MapProgress out;
  grpc::Status status;
  if (std::string_view(argv[5]) == "query") {
    pop::session::MapOperation in;
    if (!google::protobuf::TextFormat::ParseFromString(body, &in)) return 2;
    status = stub->QueryMove(&ctx, in, &out);
  } else {
    pop::session::MapMove in;
    if (!google::protobuf::TextFormat::ParseFromString(body, &in)) return 2;
    status = stub->RequestMove(&ctx, in, &out);
  }
  if (!status.ok()) {
    std::cout << status.error_code() << '\n';
    return 0;
  }
  std::cout << out.state() << ' ' << out.target_space() << ' '
            << out.avatar_owner_epoch() << '\n';
}
