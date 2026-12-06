// 使用本轮测试 CA 签发的游戏身份向 Platform 发送一条可信赛季或邮件命令。
#include <google/protobuf/text_format.h>
#include <grpcpp/grpcpp.h>

#include <iostream>
#include <iterator>
#include <string>

#include "engine/net/grpc_tls.h"
#include "season_authority.grpc.pb.h"

// 命令由标准输入提供；返回业务状态，单独报告不允许访问的调用身份。
int main(int argc, char** argv) {
  if (argc != 5) return 2;
  grpc::SslCredentialsOptions tls;
  tls.pem_root_certs = pop::ReadPem(argv[2]);
  tls.pem_cert_chain = pop::ReadPem(argv[3]);
  tls.pem_private_key = pop::ReadPem(argv[4]);
  grpc::ChannelArguments options;
  options.SetSslTargetNameOverride("platform");
  auto channel =
      grpc::CreateCustomChannel(argv[1], grpc::SslCredentials(tls), options);
  auto stub = pop::season::internal::SeasonAuthority::NewStub(channel);
  const std::string body(std::istreambuf_iterator<char>(std::cin), {});
  pop::season::internal::GameCommand request;
  if (!google::protobuf::TextFormat::ParseFromString(body, &request)) return 2;
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() +
                       std::chrono::seconds(3));
  pop::season::internal::GameResult result;
  const auto status = stub->Apply(&context, request, &result);
  if (status.error_code() == grpc::StatusCode::PERMISSION_DENIED) {
    std::cout << "denied\n";
    return 0;
  }
  if (!status.ok()) return 1;
  std::cout << result.status() << "\n";
}
