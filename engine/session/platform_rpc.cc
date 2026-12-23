// Platform 独占持久业务监听器。Worker 的后台执行器共享一个 gRPC 完成线程，
// 角色、场景和网关不在完成线程内执行 SQL 或游戏逻辑。
#include "engine/session/platform_rpc.h"

#include <algorithm>
#include <thread>
#include <vector>

#include "asset_store.grpc.pb.h"
#include "engine/net/grpc_tls.h"
#include "engine/session/character_store.h"
#include "engine/session/combat_store.h"
#include "engine/session/world_store.h"

namespace pop {
// gRPC 接受 host:port 和带方括号的 IPv6 地址。
std::string SessionAddress(const Endpoint& endpoint) {
  return (endpoint.m_host.find(':') == std::string::npos
              ? endpoint.m_host
              : "[" + endpoint.m_host + "]") +
         ":" + std::to_string(endpoint.m_port);
}

// TLS 证书验证使用部署配置中的服务名，拨号 IP 可随承载实例变化。
std::shared_ptr<grpc::Channel> SessionChannel(const SessionEndpoint& remote,
                                              bool dedicated) {
  grpc::SslCredentialsOptions tls;
  tls.pem_root_certs = ReadPem(remote.m_tls.m_ca);
  tls.pem_private_key = ReadPem(remote.m_tls.m_key);
  tls.pem_cert_chain = ReadPem(remote.m_tls.m_certificate);
  grpc::ChannelArguments args;
  // 技能与业务不共享 HTTP/2 并发流名额或连接级发送窗口。
  if (dedicated) args.SetInt(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, 1);
  args.SetSslTargetNameOverride(remote.m_tls.m_peerName);
  return grpc::CreateCustomChannel(SessionAddress(remote.m_endpoint),
                                   grpc::SslCredentials(tls), args);
}

namespace {
// 两个端口分别限制角色业务和战斗提交，不与 Auth 共用连接或同步线程。
class StoreServer {
 public:
  // 独立资源配额。所有服务实例均在服务停止之后释放。
  StoreServer(const SessionEndpoint& endpoint, NetLimits limits,
              std::vector<std::unique_ptr<grpc::Service>> handlers)
      : m_handlers(std::move(handlers)) {
    grpc::ServerBuilder builder;
    grpc::ResourceQuota quota;
    quota.SetMaxThreads(
        static_cast<int>(std::max<std::size_t>(4, limits.m_maxConnections)));
    builder.SetResourceQuota(quota);
    builder.SetMaxReceiveMessageSize(4 * 1024 * 1024);
    builder.AddChannelArgument(GRPC_ARG_MAX_CONCURRENT_STREAMS,
                               static_cast<int>(limits.m_queueEntries));
    builder.SetSyncServerOption(grpc::ServerBuilder::MIN_POLLERS, 1);
    builder.SetSyncServerOption(grpc::ServerBuilder::MAX_POLLERS, 4);
    builder.AddListeningPort(SessionAddress(endpoint.m_endpoint),
                             ControlCredentials(endpoint.m_tls));
    for (auto& handler : m_handlers) builder.RegisterService(handler.get());
    m_server = builder.BuildAndStart();
    if (!m_server) throw std::runtime_error("cannot start Platform storage");
  }

  // 先等待所有已进入事务处理的调用退出。
  ~StoreServer() {
    m_server->Shutdown(std::chrono::system_clock::now());
    m_server->Wait();
  }

 private:
  std::vector<std::unique_ptr<grpc::Service>> m_handlers;  // 固定业务接口。
  std::unique_ptr<grpc::Server> m_server;                  // mTLS 监听。
};

// Platform 在两个专用端口完成注册之后才对外报告就绪。
struct Stores final : NetworkListener {
  // 构造参数已由会话配置读取器检查。
  Stores(const SessionConfig& config, NetLimits limits, bool enabled) {
    std::vector<std::unique_ptr<grpc::Service>> business;
    business.push_back(MakeAssetStore(enabled));
    business.push_back(MakeCharacterStore());
    business.push_back(MakeWorldStore());
    m_business = std::make_unique<StoreServer>(config.m_persistence.value(),
                                               limits, std::move(business));
    std::vector<std::unique_ptr<grpc::Service>> settlement;
    settlement.push_back(MakeCombatStore());
    m_combat = std::make_unique<StoreServer>(config.m_settlement.value(),
                                             limits, std::move(settlement));
  }
  std::unique_ptr<StoreServer> m_business;  // 角色、准入与世界事务。
  std::unique_ptr<StoreServer> m_combat;    // 战斗记录、重放与查单。
};

struct Client;
// 一个进程只承载一个 Worker，主线程在启动分片前安装，分片回收后清空。
Client* g_client = nullptr;

// Worker 启动握手不接受失联时回退本地数据库。
struct Client final : NetworkListener {
  // 连接建立后即可投递；启动的首次能力查询检验实际服务是否可达。
  explicit Client(const SessionConfig& settings)
      : m_business(SessionChannel(settings.m_persistence.value(), true)),
        m_combat(SessionChannel(settings.m_settlement.value(), true)),
        m_thread([this] { poll(); }) {
    g_client = this;
  }

  // 调用者先停止命令入口、Player 和日志交付，最后关闭共享队列。
  ~Client() override {
    m_cq.Shutdown();
    m_thread.join();
    g_client = nullptr;
  }

  // 取走通知所有权，再唤醒后台调用者，避免访问已经回收的 RPC。
  void poll() {
    void* raw = nullptr;
    bool ok = false;
    while (m_cq.Next(&raw, &ok)) {
      auto done = std::move(static_cast<PlatformCall*>(raw)->m_finished);
      done.set_value(ok);
    }
  }

  std::shared_ptr<grpc::Channel> m_business;  // 角色业务连接。
  std::shared_ptr<grpc::Channel> m_combat;    // 战斗记录专用连接。
  bool m_assets = false;                      // 消息泵是否已启用。
  grpc::CompletionQueue m_cq;                 // 共享 I/O 回调。
  std::thread m_thread;                       // 只处理完成通知。
};

// 未启用的进程不得误用角色业务通道。
Client& CurrentClient() {
  if (!g_client) throw std::runtime_error("Platform RPC not configured");
  return *g_client;
}
}  // namespace

std::unique_ptr<NetworkListener> ConnectPlatform(
    const SessionConfig& settings) {
  if (g_client) throw std::logic_error("duplicate Platform client");
  auto client = std::make_unique<Client>(settings);
  auto stub = session::AssetStore::NewStub(client->m_business);
  session::StoreHello hello;
  auto reply = AwaitPlatform<session::StoreFeatures>([&](auto* ctx, auto* cq) {
    ctx->set_wait_for_ready(true);
    return stub->AsyncDescribe(ctx, hello, cq);
  });
  client->m_assets = reply.assets_enabled();
  return client;
}

std::unique_ptr<NetworkListener> ListenPersistence(
    const SessionConfig& settings, NetLimits limits, bool assets_enabled) {
  return std::make_unique<Stores>(settings, limits, assets_enabled);
}

bool PlatformEnabled() { return g_client != nullptr; }
bool PlatformAssetsEnabled() { return CurrentClient().m_assets; }
std::shared_ptr<grpc::Channel> PlatformChannel() {
  return CurrentClient().m_business;
}
std::shared_ptr<grpc::Channel> CombatChannel() {
  return CurrentClient().m_combat;
}
grpc::CompletionQueue* PlatformCompletions() { return &CurrentClient().m_cq; }

}  // namespace pop
