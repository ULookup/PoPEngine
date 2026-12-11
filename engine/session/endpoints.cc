// 将四类会话服务接入双向认证 gRPC；阻塞的存储与跨服务调用只在业务线程执行。
#include "engine/session/endpoints.h"

#include <grpcpp/grpcpp.h>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <chrono>
#include <future>
#include <stdexcept>
#include <utility>
#include <vector>

#include "engine/net/business_queue.h"
#include "engine/net/grpc_tls.h"
#include "engine/net/wire_frame.h"
#include "engine/session/directory.h"
#include "engine/session/public_services.h"
#include "services/admission/admission.h"
#include "services/auth/auth_backend.h"
#include "services/community/control.h"
#include "services/game_worker.h"
#include "session_rpc.grpc.pb.h"
#include "storage/session_mysql.h"
#include "storage/world_query.h"
#include "tools/cluster/world_store.h"

namespace pop {
namespace {

// 每次跨服务调用单独设置截止点。超时后按同一业务请求号恢复。
constexpr auto RPC_TIMEOUT = std::chrono::seconds(3);

// gRPC 接受 host:port 和带方括号的 IPv6 地址。
std::string Address(const Endpoint& endpoint) {
  return (endpoint.m_host.find(':') == std::string::npos
              ? endpoint.m_host
              : "[" + endpoint.m_host + "]") +
         ":" + std::to_string(endpoint.m_port);
}

// TLS 证书验证使用部署配置中的服务名，拨号 IP 可随承载实例变化。
std::shared_ptr<grpc::Channel> Channel(const SessionEndpoint& remote) {
  grpc::SslCredentialsOptions tls;
  tls.pem_root_certs = ReadPem(remote.m_tls.m_ca);
  tls.pem_private_key = ReadPem(remote.m_tls.m_key);
  tls.pem_cert_chain = ReadPem(remote.m_tls.m_certificate);
  grpc::ChannelArguments args;
  args.SetSslTargetNameOverride(remote.m_tls.m_peerName);
  return grpc::CreateCustomChannel(Address(remote.m_endpoint),
                                   grpc::SslCredentials(tls), args);
}

// 从可信网关消息复制完整的请求身份。
AdmissionRequest ReadEntry(const session::Entry& input) {
  return {.m_account = input.account(),
          .m_character = input.character(),
          .m_space = input.space(),
          .m_request = input.request(),
          .m_connection = input.connection(),
          .m_reconnect = input.reconnect(),
          .m_match = input.match_id()};
}

// 重试与逐跳调用沿用首次受理的全部身份字段。
void WriteEntry(const AdmissionRequest& request, session::Entry* out) {
  out->set_account(request.m_account);
  out->set_character(request.m_character);
  out->set_space(request.m_space);
  out->set_request(request.m_request);
  out->set_connection(request.m_connection);
  out->set_reconnect(request.m_reconnect);
  out->set_match_id(request.m_match);
}

// 从持久席位及场景回执中还原目标承载、会话代次和出生位姿。
AdmissionRoute ReadRoute(const session::Route& route) {
  return {.m_instance = route.instance(),
          .m_ownerEpoch = route.epoch(),
          .m_binding = {.m_entity = route.entity(),
                        .m_generation = route.generation(),
                        .m_sessionEpoch = route.session_epoch()},
          .m_spawn = {route.x(), route.y(), route.z()},
          .m_tick = route.tick(),
          .m_durableEffects = route.durable_effects()};
}

// 只在内部受控消息上传递出生位置与承载实例身份。
void WriteRoute(const AdmissionRoute& route, session::Route* out) {
  out->set_instance(route.m_instance);
  out->set_epoch(route.m_ownerEpoch);
  out->set_entity(route.m_binding.m_entity);
  out->set_generation(route.m_binding.m_generation);
  out->set_session_epoch(route.m_binding.m_sessionEpoch);
  out->set_x(route.m_spawn.m_x);
  out->set_y(route.m_spawn.m_y);
  out->set_z(route.m_spawn.m_z);
  out->set_tick(route.m_tick);
  out->set_durable_effects(route.m_durableEffects);
}

// 非法或更新版本的结果枚举按未知结果恢复。
AdmissionCode ReadCode(session::Outcome::Code code) {
  switch (code) {
    case session::Outcome::READY:
      return AdmissionCode::Ready;
    case session::Outcome::REJECTED:
      return AdmissionCode::Rejected;
    case session::Outcome::RETRY:
      return AdmissionCode::Retry;
    default:
      return AdmissionCode::Unknown;
  }
}

// 在线路上保留成功、确定拒绝、可重试和提交结果未知四种完成点。
void WriteOutcome(const AdmissionOutcome& result, session::Outcome* out) {
  switch (result.m_code) {
    case AdmissionCode::Ready:
      out->set_code(session::Outcome::READY);
      break;
    case AdmissionCode::Rejected:
      out->set_code(session::Outcome::REJECTED);
      break;
    case AdmissionCode::Retry:
      out->set_code(session::Outcome::RETRY);
      break;
    case AdmissionCode::Unknown:
      out->set_code(session::Outcome::UNKNOWN);
      break;
  }
  out->set_reason(result.m_reason);
  WriteRoute(result.m_route, out->mutable_route());
}

// 使用专属同步 RPC 线程执行一个步骤。连接中断或超时保留未知状态。
template <class Call>
AdmissionOutcome CallStep(const AdmissionRequest& request,
                          const AdmissionRoute& route, Call call) {
  session::Step step;
  WriteEntry(request, step.mutable_entry());
  WriteRoute(route, step.mutable_route());
  session::Outcome reply;
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + RPC_TIMEOUT);
  if (!call(&context, step, &reply).ok()) return {};
  return {ReadCode(reply.code()), reply.reason(), ReadRoute(reply.route())};
}

// 生命周期先关闭并等待 RPC，最后回收其借用的服务对象。
template <class Service>
class Listener final : public NetworkListener {
 public:
  // 不同服务边界各自占有线程限额、证书校验和消息大小限额。
  template <class... Args>
  Listener(const SessionEndpoint& local, NetLimits limits, Args&&... args)
      : m_service(std::forward<Args>(args)...) {
    grpc::ServerBuilder builder;
    grpc::ResourceQuota quota;
    quota.SetMaxThreads(
        static_cast<int>(std::max<std::size_t>(2, limits.m_maxConnections)));
    builder.SetResourceQuota(quota);
    builder.SetMaxReceiveMessageSize(MAX_REALTIME_FRAME_BYTES + 512);
    builder.SetSyncServerOption(grpc::ServerBuilder::MIN_POLLERS, 1);
    builder.SetSyncServerOption(grpc::ServerBuilder::MAX_POLLERS, 4);
    builder.AddListeningPort(Address(local.m_endpoint),
                             ControlCredentials(local.m_tls));
    builder.RegisterService(&m_service);
    if constexpr (requires { m_service.m_public; }) {
      builder.RegisterService(&m_service.m_public);
    }
    m_server = builder.BuildAndStart();
    if (!m_server) throw std::runtime_error("cannot start session RPC");
  }
  // 阻止新调用进入，在业务对象释放前等待已开始的请求退出。
  ~Listener() override {
    m_server->Shutdown(std::chrono::system_clock::now());
    m_server->Wait();
  }

 private:
  Service m_service;                       // 按角色注册的业务入口。
  std::unique_ptr<grpc::Server> m_server;  // 监听器及有界业务线程。
};

// 游戏登记稳定意图并读回进度，控制持有者在独立的事务中提交归属。
class MapAuthority final : public session::MapAuthority::Service {
 public:
  // 可信游戏服务的管理请求单独计入条数、字节和队列等待预算。
  explicit MapAuthority(NetLimits limits) : m_queue(limits) {}

  // 登记目标和期望旧代次，同号异参拒绝。
  grpc::Status RequestMove(grpc::ServerContext* context,
                           const session::MapMove* in,
                           session::MapProgress* out) override {
    if (!in->character() || !in->source_space() || !in->target_space() ||
        in->source_space() == in->target_space() || !in->avatar_owner_epoch())
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid map move"};
    const auto& actor = in->operator_id();
    const auto& reason = in->audit_reason();
    if (actor.empty() != reason.empty() || actor.size() > 96 ||
        reason.size() > 256 ||
        actor.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrst"
                                "uvwxyz0123456789_.@-") != actor.npos)
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid operator audit"};
    return submit(*context, *in, out);
  }
  // 只返回已持久的归属进度。
  grpc::Status QueryMove(grpc::ServerContext* context,
                         const session::MapOperation* in,
                         session::MapProgress* out) override {
    session::MapMove query;
    query.set_transfer_id(in->transfer_id());
    return submit(*context, std::move(query), out);
  }

 private:
  // 请求与查询共享主写入口，基础设施异常返回结果未知。
  grpc::Status submit(grpc::ServerContext& context, session::MapMove input,
                      session::MapProgress* out) {
    const auto& id = input.transfer_id();
    if (id.empty() || id.size() > 96 ||
        id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvw"
                             "xyz0123456789_.-") != id.npos)
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid transfer id"};
    using Result = std::pair<grpc::Status, session::MapProgress>;
    auto done = std::make_shared<std::promise<Result>>();
    auto future = done->get_future();
    const auto deadline = std::min(
        context.deadline(), std::chrono::system_clock::now() + RPC_TIMEOUT);
    const auto bytes = input.ByteSizeLong() + 256;
    if (!m_queue.submit(
            bytes, [input = std::move(input), done, deadline](bool start) {
              Result result;
              if (start && std::chrono::system_clock::now() < deadline) {
                result.first = Execute(input.transfer_id(),
                                       input.character() ? &input : nullptr,
                                       &result.second);
              } else {
                result.first = {grpc::StatusCode::RESOURCE_EXHAUSTED,
                                "map authority busy"};
              }
              done->set_value(std::move(result));
            }))
      return {grpc::StatusCode::RESOURCE_EXHAUSTED, "map authority busy"};
    if (future.wait_until(deadline) != std::future_status::ready)
      return {grpc::StatusCode::DEADLINE_EXCEEDED,
              "query original map transfer"};
    auto [status, progress] = future.get();
    *out = std::move(progress);
    return status;
  }

  // 在持久执行线程读取或登记原业务号，超时回调不会持有调用者的 RPC 内存。
  static grpc::Status Execute(const std::string& id,
                              const session::MapMove* move,
                              session::MapProgress* out) {
    try {
      auto db = OpenWorldConnection();
      auto row = YAML::Load(ExecuteWorldScalar(
          *db,
          "CALL "
          "pop_avatar_transfer(?,JSON_OBJECT('transfer_id',?,'character',?,"
          "'source',?,'target',?,'epoch',?,'operator_id',?,'audit_reason',?))",
          {move ? "request" : "query", id,
           std::to_string(move ? move->character() : 0),
           std::to_string(move ? move->source_space() : 0),
           std::to_string(move ? move->target_space() : 0),
           std::to_string(move ? move->avatar_owner_epoch() : 0),
           move ? move->operator_id() : "", move ? move->audit_reason() : ""}));
      if (row.IsNull())
        return {grpc::StatusCode::NOT_FOUND, "unknown map transfer"};
      out->set_transfer_id(id);
      out->set_state(row["state"].as<std::string>());
      out->set_target_space(row["target"].as<Id>());
      out->set_character(row["character"].as<Id>());
      const bool committed =
          out->state() == "COMMITTED" || out->state() == "ACTIVATED";
      out->set_avatar_owner_epoch(row["old_epoch"].as<Id>() + committed);
      out->set_reason(row["reason"].as<std::string>());
      return grpc::Status::OK;
    } catch (const std::exception& error) {
      if (std::string_view(error.what()) == "map transfer parameter conflict")
        return {grpc::StatusCode::ALREADY_EXISTS, "transfer id conflict"};
      return {grpc::StatusCode::UNAVAILABLE, "query original map transfer"};
    }
  }
  BusinessQueue m_queue;  // 受信换图命令的有界工作队列。
};

// Auth 使用持久消费结果建立账号身份。票据原文只在本次 RPC 存活。
class AuthService final : public session::Auth::Service {
 public:
  // 与 HTTPS 签发入口共用认证后端。
  AuthService(std::shared_ptr<AuthBackend> backend, NetLimits limits)
      : m_public(limits), m_backend(std::move(backend)) {}

  PublicPlatform m_public;  // 同一受控地址上的公共业务服务，各域有独立预算。
  // 将验证过长度的票据编码为与 HTTPS 签发一致的摘要键输入。
  grpc::Status Consume(grpc::ServerContext*, const session::Ticket* input,
                       session::Identity* out) override {
    if (input->value().size() != 32) {
      return {grpc::StatusCode::UNAUTHENTICATED, "invalid ticket"};
    }
    constexpr char HEX[] = "0123456789abcdef";
    std::string token;
    token.reserve(64);
    for (unsigned char c : input->value()) {
      token += HEX[c >> 4];
      token += HEX[c & 15];
    }
    try {
      if (const auto id = m_backend->consume(token)) {
        out->set_account(*id);
        return grpc::Status::OK;
      }
      return {grpc::StatusCode::UNAUTHENTICATED, "invalid ticket"};
    } catch (...) {
      return {grpc::StatusCode::UNAVAILABLE, "ticket authority unavailable"};
    }
  }

 private:
  std::shared_ptr<AuthBackend> m_backend;  // 此监听器与 HTTP 各持有一份引用。
};

// Control 只接受 Player 凭据；每次变更由世界分片事务重检在任实例。
class ControlService final : public session::Control::Service {
 public:
  // holder 为与同进程节点代理共享的 Control 实例 UUID。
  explicit ControlService(std::string holder)
      : m_holder(std::move(holder)),
        m_matchSeats(StartCommunityControl(m_holder, ReadControlCandidate)) {}
  // 申请或重读稳定席位。
  grpc::Status Reserve(grpc::ServerContext*, const session::Step* s,
                       session::Outcome* out) override {
    return apply(*s, out, true, false);
  }
  // 确认 Scene 已发布的绑定。
  grpc::Status Finish(grpc::ServerContext*, const session::Step* s,
                      session::Outcome* out) override {
    return apply(*s, out, false, false);
  }
  // 按原预约条件取消确定失败的准备。
  grpc::Status Cancel(grpc::ServerContext*, const session::Step* s,
                      session::Outcome* out) override {
    return apply(*s, out, false, true);
  }

 private:
  // 权威结果无法确认时留给原操作号恢复，异常中不返回 SQL 参数。
  grpc::Status apply(const session::Step& step, session::Outcome* out,
                     bool reserve, bool cancel) {
    try {
      const auto entry = ReadEntry(step.entry());
      const auto route = ReadRoute(step.route());
      const auto revision = ReadControlCandidate(m_holder);
      if (!revision) {
        out->set_code(session::Outcome::RETRY);
        return grpc::Status::OK;
      }
      auto result = reserve
                        ? ReserveSeat(m_holder, entry, route, revision)
                        : FinishSeat(m_holder, entry, route, cancel, revision);
      WriteOutcome(result, out);
      return grpc::Status::OK;
    } catch (...) {
      return {grpc::StatusCode::UNAVAILABLE, "seat result unavailable"};
    }
  }
  std::string m_holder;       // 本次 Control 进程的 UUID。
  std::jthread m_matchSeats;  // 以本实例任期消费整组席位请求。
};

// Scene 在受信的 Player 专用入口检查进程、承载和绑定，等待 Tick 发布。
class SceneService final : public session::Scene::Service {
 public:
  // 调用期间 Worker 的生命周期由进程主线程保证。
  SceneService(std::string instance, GameWorker& worker)
      : m_instance(std::move(instance)), m_worker(worker) {}
  // 空间线程在安全点决定结果，RPC 等待在专用线程中。
  grpc::Status Attach(grpc::ServerContext*, const session::Step* s,
                      session::Outcome* out) override {
    try {
      WriteOutcome(AttachScene(m_worker, m_instance, ReadEntry(s->entry()),
                               ReadRoute(s->route())),
                   out);
      return grpc::Status::OK;
    } catch (...) {
      return {grpc::StatusCode::UNAVAILABLE, "binding result unavailable"};
    }
  }

 private:
  std::string m_instance;  // 当前 Worker 启动身份。
  GameWorker& m_worker;    // 持有本机权威分片的进程组件。
};

// 为同一部署的 Player 队列创建可共享的业务操作，所有通道独立于 RPC 回调寿命。
std::shared_ptr<const PlayerOperation> PlayerEntryOperation(
    const SessionConfig& config, std::string instance, bool assets_enabled) {
  std::shared_ptr<session::Control::Stub> stub =
      session::Control::NewStub(Channel(*config.m_control));
  auto control = [stub](auto method) -> AdmissionCall {
    return [stub, method](const AdmissionRequest& entry,
                          const AdmissionRoute& route) {
      return CallStep(entry, route,
                      [&](auto* ctx, const auto& step, auto* reply) {
                        return (stub.get()->*method)(ctx, step, reply);
                      });
    };
  };
  auto attach = [tls = *config.m_attachTls](const AdmissionRequest& entry,
                                            const AdmissionRoute& route) {
    auto endpoints = ResolveWorkerEndpoints(route.m_instance);
    auto scene = session::Scene::NewStub(Channel({endpoints.m_attach, tls}));
    return CallStep(entry, route,
                    [&](auto* ctx, const auto& step, auto* reply) {
                      return scene->Attach(ctx, step, reply);
                    });
  };
  return std::make_shared<const PlayerOperation>(
      [reserve = control(&session::Control::Stub::Reserve),
       finish = control(&session::Control::Stub::Finish),
       cancel = control(&session::Control::Stub::Cancel),
       attach = std::move(attach), instance = std::move(instance),
       assets_enabled](const AdmissionRequest& request) {
        auto local = request;
        local.m_playerInstance = instance;
        auto result = EnterPlayer(local, reserve, attach, finish, cancel);
        if (assets_enabled && result.m_code == AdmissionCode::Ready &&
            !ActivateAssetOwner(request.m_account, request.m_character,
                                result.m_route.m_binding.m_sessionEpoch,
                                instance))
          return AdmissionOutcome{AdmissionCode::Retry,
                                  "player_owner_unavailable"};
        return result;
      });
}

// Player RPC 向角色所属分片投递，存储及远程等待在独立业务执行线程完成。
class PlayerService final : public session::Player::Service {
 public:
  // 受理的工作共享通道，连接提前断开时仍可按原请求完成。
  PlayerService(const SessionConfig& config, GameWorker& worker,
                std::string instance, bool assets_enabled)
      : m_worker(worker),
        m_enter(PlayerEntryOperation(config, instance, assets_enabled)),
        m_public(worker, instance, assets_enabled),
        m_instance(std::move(instance)),
        m_assetsEnabled(assets_enabled) {}

  // 角色状态保存在固定分片，持有者进程变化后重新解析该实例的租约。
  grpc::Status Locate(grpc::ServerContext* context, const session::Entry* in,
                      session::PlayerLocation* out) override {
    auto location = std::make_shared<session::PlayerLocation>();
    auto lookup = [who = in->character(), local = m_instance, location] {
      auto db = OpenSessionMysql("POP_PLAYER_MYSQL_");
      const auto instance = ExecuteWorldScalar(
          *db,
          "SELECT COALESCE((SELECT owner_instance_id FROM player_owner_guard "
          "WHERE character_id=? AND active),IF(EXISTS(SELECT 1 FROM "
          "player_worker_drain WHERE instance_id=?),'#',''))",
          {std::to_string(who), local});
      if (instance == "#") throw std::runtime_error("player draining");
      if (!instance.empty() && instance != local) {
        const auto endpoint = ResolvePlayerEndpoint(instance);
        location->set_host(endpoint.m_host);
        location->set_port(endpoint.m_port);
      }
    };
    const auto now = std::chrono::system_clock::now();
    const auto deadline =
        Clock::now() + (std::min(context->deadline(), now + RPC_TIMEOUT) - now);
    if (m_worker.runPlayerJob(in->character(), std::move(lookup), 512,
                              deadline) != AdmissionCode::Ready)
      return {grpc::StatusCode::UNAVAILABLE, "player location unavailable"};
    *out = *location;
    return grpc::Status::OK;
  }

  // 选角成功后只有角色会话，席位由后续首次入场建立。
  grpc::Status Select(grpc::ServerContext* ctx, const session::Entry* in,
                      session::Outcome* out) override {
    return m_public.select(ctx, *in, *out);
  }
  // Gateway 在转发公共业务前核实连接仍持有本角色。
  grpc::Status Authorize(grpc::ServerContext* ctx,
                         const session::PublicCall* in,
                         session::Outcome* out) override {
    return m_public.authorize(ctx, *in, *out);
  }
  // Player 在角色分片完成邮件授权消费和资产入账。
  grpc::Status Claim(grpc::ServerContext* ctx, const session::PublicCall* in,
                     business::Reply* out) override {
    session::Outcome outcome;
    return m_public.authorize(ctx, *in, outcome, out);
  }
  // 返回角色分片回投的结果；写操作超时后只能凭原请求号查询。
  grpc::Status Enter(grpc::ServerContext* context, const session::Entry* s,
                     session::Outcome* out) override {
    try {
      const auto now = std::chrono::system_clock::now();
      const auto deadline = std::min(context->deadline(), now + RPC_TIMEOUT);
      if (deadline <= now) return grpc::Status::CANCELLED;
      const auto outcome = m_worker.enterPlayer(
          ReadEntry(*s), m_enter, Clock::now() + (deadline - now));
      if (outcome.m_code == AdmissionCode::Ready) {
        const auto endpoints =
            ResolveWorkerEndpoints(outcome.m_route.m_instance);
        out->set_scene_host(endpoints.m_scene.m_host);
        out->set_scene_port(endpoints.m_scene.m_port);
      }
      WriteOutcome(outcome, out);
      return grpc::Status::OK;
    } catch (...) {
      return {grpc::StatusCode::UNAVAILABLE, "enter result unavailable"};
    }
  }

  // 在与入场相同的角色分片内执行购买、扣除或查询，RPC 超时沿原号恢复。
  grpc::Status Asset(grpc::ServerContext* context,
                     const session::PlayerAsset* input,
                     wire::AssetReceipt* out) override {
    const auto kind = input->operation();
    const bool query =
        kind == wire::PURCHASE_QUERY || kind == wire::ITEM_USE_QUERY;
    const bool use = kind == wire::ITEM_USE || kind == wire::ITEM_USE_QUERY;
    const auto& data = input->command();
    const AssetRequest request{.m_account = input->account(),
                               .m_character = input->character(),
                               .m_sessionEpoch = input->session_epoch(),
                               .m_request = data.request_id(),
                               .m_product = data.product_id(),
                               .m_quantity = data.quantity()};
    const auto space = input->space();
    const auto generation = input->generation();
    out->set_request_id(request.m_request);
    if (!m_assetsEnabled) {
      out->set_status(wire::ASSET_BUSY);
      return grpc::Status::OK;
    }
    if ((!query && !use && kind != wire::PURCHASE) || !request.m_account ||
        !request.m_character || !request.m_sessionEpoch || !request.m_request ||
        !space || !generation ||
        (query ? (request.m_quantity || request.m_product)
               : (!request.m_quantity || !request.m_product))) {
      out->set_status(wire::ASSET_REJECTED);
      return grpc::Status::OK;
    }
    auto result = std::make_shared<AssetResult>();
    auto work = [result, request, instance = m_instance, use, query, space,
                 generation] {
      const auto epoch =
          ActivateAssetOwner(request.m_account, request.m_character,
                             request.m_sessionEpoch, instance);
      if (!epoch) {
        result->m_code = AssetCode::Stale;
      } else if (use) {
        *result = query ? QueryItemUse(request, instance, epoch)
                        : UseItem(request, instance, epoch, space, generation);
      } else {
        *result = query ? QueryPurchase(request, instance, epoch)
                        : Purchase(request, instance, epoch);
      }
    };
    const auto now = std::chrono::system_clock::now();
    const auto deadline = std::min(context->deadline(), now + RPC_TIMEOUT);
    const auto bytes =
        sizeof(work) + m_instance.size() + sizeof(AssetResult) + 160;
    const auto code =
        m_worker.runPlayerJob(request.m_character, std::move(work), bytes,
                              Clock::now() + (deadline - now));
    if (code != AdmissionCode::Ready) {
      out->set_status(code == AdmissionCode::Retry ? wire::ASSET_BUSY
                                                   : wire::ASSET_UNKNOWN);
    } else {
      out->set_status(ToAssetStatus(result->m_code));
      out->set_operation_id(result->m_purchaseId);
      out->set_balance(result->m_balance);
      out->set_item_count(result->m_count);
      out->set_progress(ToItemProgress(result->m_useProgress));
    }
    return grpc::Status::OK;
  }

 private:
  GameWorker& m_worker;  // 角色分片及其有界任务执行器。
  std::shared_ptr<const PlayerOperation> m_enter;  // 入场事务和跨服务步骤。
  PublicPlayer m_public;   // 角色选择和公共业务身份校验。
  std::string m_instance;  // 本进程独立启动身份，用于角色写入隔离。
  bool m_assetsEnabled;    // 本 Player 是否显式装配资产后台。
};

// 一个 Gateway 按配置共享受信的 Auth 和角色分片通道，RPC 在其后台执行器运行。
class GatewayClient final : public GatewaySessionService {
 public:
  // 同一角色在部署固定的目录中始终选中同一 Player 分片端点。
  explicit GatewayClient(const SessionConfig& config)
      : m_auth(session::Auth::NewStub(Channel(*config.m_auth))),
        m_platform(session::Platform::NewStub(Channel(*config.m_auth))) {
    for (const auto& remote : config.m_players) {
      m_players.push_back(session::Player::NewStub(Channel(remote)));
      m_playerTls.push_back(remote.m_tls);
    }
  }
  // Auth 明确拒绝与提交结果未知分别向上返回。
  TicketResult consume(std::string_view ticket) override {
    session::Ticket input;
    input.set_value(ticket.data(), ticket.size());
    session::Identity out;
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + RPC_TIMEOUT);
    const auto status = m_auth->Consume(&context, input, &out);
    if (status.ok() && out.account())
      return {SessionStatus::Ready, out.account()};
    return {status.error_code() == grpc::StatusCode::UNAUTHENTICATED
                ? SessionStatus::Rejected
                : SessionStatus::Unknown,
            0};
  }
  // 取得可信角色身份与会话代次，场景接入随后独立进行。
  std::pair<SessionStatus, Id> select(Id account, Id character, Id request,
                                      std::string_view connection) override {
    session::Entry entry;
    entry.set_character(character);
    entry.set_account(account);
    entry.set_request(request);
    entry.set_connection(std::string(connection));
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + RPC_TIMEOUT);
    session::Outcome out;
    if (!playerFor(character)->Select(&ctx, entry, &out).ok())
      return {SessionStatus::Unknown, 0};
    if (out.code() == session::Outcome::REJECTED)
      return {SessionStatus::Rejected, 0};
    if (out.code() == session::Outcome::RETRY) return {SessionStatus::Retry, 0};
    if (out.code() == session::Outcome::READY && out.route().session_epoch())
      return {SessionStatus::Ready, out.route().session_epoch()};
    return {SessionStatus::Unknown, 0};
  }

  // Player 核对绑定，领取直接进入本角色的资产执行域，其余业务交给 Platform。
  business::Reply publicCall(Id account, Id character, Id epoch,
                             std::string_view connection,
                             const business::Request& request) override {
    session::PublicCall input;
    auto* identity = input.mutable_identity();
    identity->set_account(account);
    identity->set_character(character);
    identity->set_connection(std::string(connection));
    input.set_session_epoch(epoch);
    *input.mutable_request() = request;
    grpc::ClientContext ctx;
    const auto deadline = std::chrono::system_clock::now() + RPC_TIMEOUT;
    ctx.set_deadline(deadline);
    auto player = playerFor(character);
    business::Reply reply;
    reply.set_request_id(request.request_id());
    if (request.has_season() &&
        request.season().command() == season::SeasonRequest::CLAIM_MAIL) {
      business::Reply claimed;
      if (player->Claim(&ctx, input, &claimed).ok() &&
          claimed.request_id() == request.request_id())
        return claimed;
      return reply;
    }
    session::Outcome authorized;
    if (!player->Authorize(&ctx, input, &authorized).ok()) return reply;
    if (authorized.code() != session::Outcome::READY) {
      if (authorized.code() == session::Outcome::REJECTED)
        reply.set_code(business::Reply::REJECTED);
      if (authorized.code() == session::Outcome::RETRY)
        reply.set_code(business::Reply::BUSY);
      return reply;
    }
    grpc::ClientContext service_ctx;
    service_ctx.set_deadline(deadline);
    business::Reply result;
    if (m_platform->Public(&service_ctx, input, &result).ok() &&
        result.request_id() == request.request_id())
      return result;
    return reply;
  }

  // 按原物理连接清理频道订阅，后继连接不能被迟到的清理影响。
  void disconnectChat(Id character, std::string_view connection) override {
    session::Entry input;
    input.set_character(character);
    input.set_connection(std::string(connection));
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + RPC_TIMEOUT);
    session::Outcome out;
    m_platform->DisconnectChannel(&ctx, input, &out);
  }

  // 绑定成功结果同时携带可信实体、承载代次和已核实的实际网络端点。
  EnterResult enter(Id account, Id request_id, Id character, SpaceId space,
                    std::string_view connection, bool reconnect,
                    Id match_id) override {
    session::Entry entry;
    WriteEntry({.m_account = account,
                .m_character = character,
                .m_space = space,
                .m_request = request_id,
                .m_connection = std::string(connection),
                .m_reconnect = reconnect,
                .m_match = match_id},
               &entry);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + RPC_TIMEOUT);
    session::Outcome out;
    auto stub = playerFor(character);
    if (!stub->Enter(&context, entry, &out).ok()) return {};
    if (out.code() == session::Outcome::RETRY) return {SessionStatus::Retry};
    if (out.code() == session::Outcome::REJECTED)
      return {SessionStatus::Rejected};
    if (out.code() != session::Outcome::READY || !out.scene_port() ||
        out.scene_port() > 65535 || out.scene_host().empty())
      return {};
    auto route = ReadRoute(out.route());
    return {
        .m_status = SessionStatus::Ready,
        .m_route = {.m_target = {space, route.m_binding},
                    .m_worker = std::move(route.m_instance),
                    .m_ownerEpoch = route.m_ownerEpoch,
                    .m_endpoint = {out.scene_host(), static_cast<std::uint16_t>(
                                                         out.scene_port())},
                    .m_durableEffects = route.m_durableEffects},
        .m_tick = route.m_tick};
  }

  // 按角色选择 Player 分片，查询与提交都保留客户端首次生成的业务号。
  AssetResult asset(const AssetRequest& request, bool item_use, bool query,
                    SpaceId space, Id generation) override {
    session::PlayerAsset command;
    command.set_account(request.m_account);
    command.set_character(request.m_character);
    command.set_session_epoch(request.m_sessionEpoch);
    command.set_space(space);
    command.set_generation(generation);
    command.set_operation(
        item_use ? (query ? wire::ITEM_USE_QUERY : wire::ITEM_USE)
                 : (query ? wire::PURCHASE_QUERY : wire::PURCHASE));
    auto* payload = command.mutable_command();
    payload->set_request_id(request.m_request);
    payload->set_product_id(request.m_product);
    payload->set_quantity(request.m_quantity);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + RPC_TIMEOUT);
    wire::AssetReceipt out;
    auto stub = playerFor(request.m_character);
    if (!stub->Asset(&context, command, &out).ok() ||
        out.request_id() != request.m_request)
      return {};
    AssetCode code;
    switch (out.status()) {
      case wire::ASSET_COMMITTED:
        code = AssetCode::Committed;
        break;
      case wire::ASSET_CONFLICT:
        code = AssetCode::Conflict;
        break;
      case wire::ASSET_REJECTED:
        code = AssetCode::Rejected;
        break;
      case wire::ASSET_NOT_FOUND:
        code = AssetCode::NotFound;
        break;
      case wire::ASSET_BUSY:
        code = AssetCode::Busy;
        break;
      case wire::ASSET_STALE:
        code = AssetCode::Stale;
        break;
      default:
        return {};
    }
    AssetResult result{code, out.operation_id(), out.balance(),
                       out.item_count()};
    switch (out.progress()) {
      case wire::ITEM_DEDUCTED:
        result.m_useProgress = ItemUseProgress::Deducted;
        break;
      case wire::ITEM_APPLY_COMMITTED:
        result.m_useProgress = ItemUseProgress::ApplyCommitted;
        break;
      case wire::ITEM_REFUNDED:
        result.m_useProgress = ItemUseProgress::Refunded;
        break;
      default:
        break;
    }
    return result;
  }

 private:
  // 在业务队列中查询分片入口；实际写事务再次检查持有者，关闭查写竞态。
  std::shared_ptr<session::Player::Stub> playerFor(Id character) {
    const auto index = character % m_players.size();
    session::Entry key;
    key.set_character(character);
    session::PlayerLocation location;
    const auto deadline = std::chrono::system_clock::now() + RPC_TIMEOUT;
    auto locate = [&](const std::shared_ptr<session::Player::Stub>& stub) {
      grpc::ClientContext ctx;
      ctx.set_deadline(std::min(deadline, std::chrono::system_clock::now() +
                                              std::chrono::milliseconds(900)));
      return stub->Locate(&ctx, key, &location).ok();
    };
    auto reader = m_players[index];
    if (!locate(reader)) {
      reader.reset();
      for (const auto& endpoint : PlayerShardEndpoints(index)) {
        if (std::chrono::system_clock::now() >= deadline) break;
        std::shared_ptr<session::Player::Stub> peer =
            session::Player::NewStub(Channel({endpoint, m_playerTls[index]}));
        if (locate(peer)) {
          reader = std::move(peer);
          break;
        }
      }
      if (!reader) throw std::runtime_error("player shard unavailable");
    }
    if (location.host().empty()) return reader;
    if (!location.port() || location.port() > 65535)
      throw std::runtime_error("invalid player route");
    return session::Player::NewStub(
        Channel({{location.host(), static_cast<std::uint16_t>(location.port())},
                 m_playerTls[index]}));
  }

  std::unique_ptr<session::Auth::Stub> m_auth;  // 登录票据消费。
  std::unique_ptr<session::Platform::Stub>
      m_platform;  // 认证网关专用的公共服务端口。
  std::vector<TlsFiles> m_playerTls;  // 各数据分片允许的 Player 服务身份。
  std::vector<std::shared_ptr<session::Player::Stub>>
      m_players;  // 按角色分片。
};
}  // namespace

std::shared_ptr<GatewaySessionService> CreateGatewaySessions(
    const SessionConfig& config) {
  return std::make_shared<GatewayClient>(config);
}
std::unique_ptr<NetworkListener> ListenAuth(const SessionConfig& config,
                                            NetLimits limits,
                                            std::shared_ptr<AuthBackend> auth) {
  return std::make_unique<Listener<AuthService>>(*config.m_listen, limits,
                                                 std::move(auth), limits);
}
std::unique_ptr<NetworkListener> ListenMapAuthority(
    const SessionEndpoint& endpoint, NetLimits limits) {
  return std::make_unique<Listener<MapAuthority>>(endpoint, limits, limits);
}

std::unique_ptr<NetworkListener> ListenAdmissionControl(
    const SessionConfig& config, NetLimits limits, std::string holder) {
  return std::make_unique<Listener<ControlService>>(*config.m_listen, limits,
                                                    std::move(holder));
}
std::unique_ptr<NetworkListener> ListenPlayer(const SessionConfig& config,
                                              NetLimits limits,
                                              const std::string& instance,
                                              GameWorker& worker,
                                              bool assets_enabled) {
  return std::make_unique<Listener<PlayerService>>(
      *config.m_listen, limits, config, worker, instance, assets_enabled);
}
std::unique_ptr<NetworkListener> ListenScene(const SessionConfig& config,
                                             NetLimits limits,
                                             const std::string& instance,
                                             GameWorker& worker) {
  return std::make_unique<Listener<SceneService>>(*config.m_attachListen,
                                                  limits, instance, worker);
}
}  // namespace pop
