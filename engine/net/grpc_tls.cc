// 为控制服务和 Worker 管理服务共用证书链与调用方角色检查。
#include "engine/net/grpc_tls.h"

#include <grpc/grpc_security_constants.h>
#include <grpcpp/security/auth_metadata_processor.h>

#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace pop {
namespace {
// 从 gRPC 已验证的证书 SAN 中匹配配置的调用方，限制同一 CA 下的服务权限。
class PeerIdentity final : public grpc::AuthMetadataProcessor {
 public:
  // 保存允许访问 Control 的对端身份。
  explicit PeerIdentity(std::string name) : m_name(std::move(name)) {}

  // 身份检查仅读取连接认证上下文，不需要阻塞线程。
  bool IsBlocking() const override { return false; }

  // 证书链通过 TLS 验证后，逐个检查完整 SAN，防止角色混用。
  grpc::Status Process(const InputMetadata&, grpc::AuthContext* context,
                       OutputMetadata*, OutputMetadata*) override {
    for (const auto& san :
         context->FindPropertyValues(GRPC_X509_SAN_PROPERTY_NAME)) {
      if (std::string_view(san.data(), san.size()) == m_name) {
        return grpc::Status::OK;
      }
    }
    return {grpc::StatusCode::PERMISSION_DENIED, "unknown control peer"};
  }

 private:
  std::string m_name;  // 调用方证书中必须出现的身份。
};

}  // namespace

// 读取启动凭据，错误消息仅描述配置失败，不包含证书或密钥内容。
std::string ReadPem(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  std::string pem{std::istreambuf_iterator<char>(file), {}};
  if (pem.empty() || file.bad()) {
    throw std::runtime_error("cannot read Control TLS credential");
  }
  return pem;
}

std::shared_ptr<grpc::ServerCredentials> ControlCredentials(
    const TlsFiles& files) {
  grpc::SslServerCredentialsOptions tls(
      GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
  tls.pem_root_certs = ReadPem(files.m_ca);
  tls.pem_key_cert_pairs.push_back(
      {ReadPem(files.m_key), ReadPem(files.m_certificate)});
  auto credentials = grpc::SslServerCredentials(tls);
  credentials->SetAuthMetadataProcessor(
      std::make_shared<PeerIdentity>(files.m_peerName));
  return credentials;
}

}  // namespace pop
