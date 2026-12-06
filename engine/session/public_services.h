// 将公共业务 RPC 路由到 Platform 各专属队列或持有角色写权的 Player 执行器。
#pragma once

#include <array>
#include <memory>
#include <string>

#include "engine/net/business_queue.h"
#include "session_rpc.grpc.pb.h"

namespace pop {
class GameWorker;

// Platform 在与 Auth 相同的受控监听地址暴露独立的公共业务 RPC 服务。
class PublicPlatform final : public session::Platform::Service {
 public:
  // 每个服务使用独立的排队和执行预算。
  explicit PublicPlatform(NetLimits limits);
  // 入队后在调用期限内等候结果，超时通过稳定的业务号查询。
  grpc::Status Public(grpc::ServerContext* context,
                      const session::PublicCall* input,
                      business::Reply* out) override;
  // 原连接终止后撤销其全部订阅，条件删除不会影响新连接。
  grpc::Status DisconnectChannel(grpc::ServerContext*,
                                 const session::Entry* entry,
                                 session::Outcome* out) override;

 private:
  std::array<std::unique_ptr<BusinessQueue>,
             static_cast<std::size_t>(PublicService::Count)>
      m_queues;  // 六个服务的执行线程。
};

// 在 Player 有界业务执行器完成选角、校验当前会话或领取邮件附件。
class PublicPlayer {
 public:
  // 使用正在服务本角色分片的 Worker 及其启动身份。
  PublicPlayer(GameWorker& worker, std::string instance, bool assets_enabled);
  // 核验账号目录与角色归属，提交独立选角并返回会话代次。
  grpc::Status select(grpc::ServerContext* context, const session::Entry& entry,
                      session::Outcome& out);
  // 复核当前会话和连接，并在领取分支核验角色写权。
  grpc::Status authorize(grpc::ServerContext* context,
                         const session::PublicCall& input,
                         session::Outcome& out,
                         business::Reply* claim = nullptr);

 private:
  GameWorker& m_worker;    // 持有对应的角色队列。
  std::string m_instance;  // 登记在角色守卫中的 Worker 启动身份。
  bool m_assetsEnabled;    // 此部署是否装配角色资产。
};
}  // namespace pop
