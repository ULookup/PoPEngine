// 用 AWS SDK 的路径式 S3 接口读写按内容寻址的恢复包；超出样例预算则拒绝。

#include <aws/core/Aws.h>
#include <aws/core/client/ClientConfiguration.h>
#include <aws/s3/S3Client.h>
#include <aws/s3/model/BucketLocationConstraint.h>
#include <aws/s3/model/CreateBucketRequest.h>
#include <aws/s3/model/GetObjectRequest.h>
#include <aws/s3/model/PutObjectRequest.h>

#include <iostream>
#include <stdexcept>
#include <utility>

#include "tools/cluster/store.h"

namespace pop {
namespace {

// SDK 初始化先于客户端，最后一个客户端销毁后再关闭 SDK。
class SdkLifetime {
 public:
  // 初始化进程级 AWS 资源。
  SdkLifetime() { Aws::InitAPI(m_options); }
  // 归还 AWS 创建的线程和网络资源。
  ~SdkLifetime() { Aws::ShutdownAPI(m_options); }

 private:
  Aws::SDKOptions m_options;  // SDK 生命周期内保持同一组选项。
};

}  // namespace

void RunObjects(std::string_view command, const std::string& digest,
                const std::string& data) {
  if (command != "init" &&
      (digest.size() != 64 ||
       digest.find_first_not_of("0123456789abcdef") != std::string::npos)) {
    throw std::runtime_error("invalid recovery digest");
  }
  SdkLifetime sdk;
  Aws::S3::S3ClientConfiguration config;
  config.endpointOverride = ClusterEnv("POP_S3_ENDPOINT", "http://minio:9000");
  config.region = ClusterEnv("AWS_REGION", "us-east-1");
  config.useVirtualAddressing = false;
  config.connectTimeoutMs = 3000;
  config.requestTimeoutMs = 5000;
  if (config.endpointOverride.starts_with("http://")) {
    config.scheme = Aws::Http::Scheme::HTTP;
  }
  config.caFile = ClusterEnv("POP_S3_CA", "");
  Aws::S3::S3Client client(config);
  const auto bucket = ClusterEnv("POP_S3_BUCKET", "pop-checkpoints");
  if (command == "init") {
    Aws::S3::Model::CreateBucketRequest request;
    request.SetBucket(bucket);
    if (config.region != "us-east-1") {
      Aws::S3::Model::CreateBucketConfiguration placement;
      placement.SetLocationConstraint(
          Aws::S3::Model::BucketLocationConstraintMapper::
              GetBucketLocationConstraintForName(config.region));
      request.SetCreateBucketConfiguration(std::move(placement));
    }
    const auto created = client.CreateBucket(request);
    if (!created.IsSuccess() &&
        created.GetError().GetExceptionName() != "BucketAlreadyOwnedByYou") {
      throw std::runtime_error("S3 bucket setup failed " +
                               created.GetError().GetExceptionName());
    }
    return;
  }
  const auto key = "checkpoints/v1/" + digest;
  if (command == "put") {
    Aws::S3::Model::PutObjectRequest request;
    request.SetBucket(bucket);
    request.SetKey(key);
    auto stream = Aws::MakeShared<Aws::StringStream>("Checkpoint");
    stream->write(data.data(), data.size());
    request.SetBody(stream);
    auto result = client.PutObject(request);
    if (!result.IsSuccess()) {
      throw std::runtime_error("S3 upload failed " +
                               result.GetError().GetExceptionName());
    }
  } else if (command == "get") {
    Aws::S3::Model::GetObjectRequest request;
    request.SetBucket(bucket);
    request.SetKey(key);
    request.SetRange("bytes=0-8388608");
    auto result = client.GetObject(request);
    if (!result.IsSuccess() ||
        result.GetResult().GetContentLength() > 8388608) {
      throw std::runtime_error("S3 recovery package unavailable or oversized");
    }
    std::cout << result.GetResult().GetBody().rdbuf();
  } else {
    throw std::runtime_error("unknown S3 command");
  }
}

}  // namespace pop
