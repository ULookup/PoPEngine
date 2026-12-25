// 将四类会话服务接入双向认证 gRPC；阻塞的存储与跨服务调用只在业务线程执行。
#include "engine/session/endpoints.h"

#include <grpcpp/grpcpp.h>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "asset_store.grpc.pb.h"
#include "engine/net/business_queue.h"
#include "engine/net/grpc_tls.h"
#include "engine/net/wire_frame.h"
#include "engine/session/character_store.h"
#include "engine/session/directory.h"
#include "engine/session/platform_rpc.h"
#include "engine/session/public_services.h"
#include "engine/session/region_balance.h"
#include "engine/session/skill_schedule.h"
#include "engine/session/world_store.h"
#include "godogs/combat_delivery.h"
#include "services/admission/admission.h"
#include "services/auth/auth_backend.h"
#include "services/community/control.h"
#include "services/game_worker.h"
#include "session_rpc.grpc.pb.h"
#include "storage/world_query.h"
#include "tools/cluster/activation_guard.h"
#include "tools/cluster/world_store.h"

namespace pop {
namespace {

// 每次跨服务调用单独设置截止点。超时后按同一业务请求号恢复。
constexpr auto RPC_TIMEOUT = std::chrono::seconds(3);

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
    builder.AddListeningPort(SessionAddress(local.m_endpoint),
                             ControlCredentials(local.m_tls));
    builder.RegisterService(&m_service);
    if constexpr (requires { m_service.m_regions; })
      builder.RegisterService(&m_service.m_regions);
    if constexpr (requires { m_service.m_public; }) {
      builder.RegisterService(&m_service.m_public);
    }
    if constexpr (requires { m_service.prepareRealtime(builder); })
      m_service.prepareRealtime(builder);
    m_server = builder.BuildAndStart();
    if (!m_server) throw std::runtime_error("cannot start session RPC");
    if constexpr (requires { m_service.startRealtime(); })
      m_service.startRealtime();
  }
  // 阻止新调用进入，在业务对象释放前等待已开始的请求退出。
  ~Listener() override {
    if constexpr (requires { m_service.closeRealtime(); })
      m_service.closeRealtime();
    m_server->Shutdown(std::chrono::system_clock::now());
    m_server->Wait();
    if constexpr (requires { m_service.drainRealtime(); })
      m_service.drainRealtime();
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
  RegionBalance m_regions;  // 根据现有放置和工作量给出区域调度建议。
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
      session::Control::NewStub(SessionChannel(*config.m_control));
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
    auto scene =
        session::Scene::NewStub(SessionChannel({endpoints.m_attach, tls}));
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
            !PlatformActivateAssetOwner(request.m_account, request.m_character,
                                        result.m_route.m_binding.m_sessionEpoch,
                                        instance))
          return AdmissionOutcome{AdmissionCode::Retry,
                                  "player_owner_unavailable"};
        return result;
      });
}

// 只从可信网关会话构造命令。外部的 MiningRequest 不能指定身份和路由。
bool WritePresence(const PresenceCall& call, session::CharacterPresence& cmd) {
  cmd.set_event(static_cast<unsigned>(call.m_event));
  cmd.set_deadline_unix_ms(call.m_deadline);
  if (IsGameplayEvent(call.m_event) &&
      !cmd.mutable_mining()->ParseFromString(call.m_mining))
    return false;
  auto* entry = cmd.mutable_entry();
  entry->set_account(call.m_account);
  entry->set_character(call.m_character);
  entry->set_space(call.m_space);
  entry->set_request(call.m_request);
  auto* route = cmd.mutable_binding();
  route->set_instance(call.m_route.m_worker);
  route->set_epoch(call.m_route.m_ownerEpoch);
  const auto& binding = call.m_route.m_target.m_binding;
  route->set_entity(binding.m_entity);
  route->set_generation(binding.m_generation);
  route->set_session_epoch(binding.m_sessionEpoch);
  return true;
}

// 独立的客户端完成队列驱动一类 mTLS RPC，持有至所有网关请求都已交还。
class RealtimeClientQueue {
 public:
  // 一条请求只发一次。按顺序读取初始元数据和最终消息，直到完成通知才销毁。
  struct Request {
    grpc::ClientContext m_context;         // 单一 RPC 的截止时间和认证上下文。
    session::CharacterPresence m_command;  // 当前绑定的原始请求。
    wire::SessionResult m_result;          // 唯一终态。
    grpc::Status m_status;                 // 结束原因。
    std::unique_ptr<grpc::ClientAsyncResponseReader<wire::SessionResult>>
        m_reader;  // 等待交还的 gRPC 读取句柄。
    std::function<void()> m_decided;  // 收到场景邮箱接纳凭证后可发送下一意图。
    std::function<void(wire::SessionResult)> m_done;  // 终态归还在途名额。
    bool m_header = false;  // 正在等待首部完成。
    std::mutex m_start;  // 确保 1.30 版读取首部返回后才开始读终态。
  };

  // 线程不共享业务 IO，也不接触 Avatar 锁。
  RealtimeClientQueue() : m_thread([this] { poll(); }) {}

  // GatewayAssets 持有同一 GatewayClient，所有请求结束后才会发生。
  ~RealtimeClientQueue() {
    m_queue.Shutdown();
    m_thread.join();
  }

  // 只在通道创建时触发一次连接。将首次握手交给原 CQ 驱动，
  // 不持有通道、不重挂监听、不以握手通知替代任何真实请求结果。
  std::shared_ptr<grpc::Channel> connect(const SessionEndpoint& endpoint) {
    auto channel = SessionChannel(endpoint, true);
    channel->GetState(true);
    const auto state = channel->GetState(false);
    if (state == GRPC_CHANNEL_IDLE || state == GRPC_CHANNEL_CONNECTING)
      channel->NotifyOnStateChange(
          state, std::chrono::system_clock::now() + Milliseconds(100), &m_queue,
          this);
    return channel;
  }

  // 读回是否可以提前解除同一绑定的顺序要求。普通观察只等待一次。
  void submit(session::Player::Stub& stub, std::unique_ptr<Request> owned) {
    auto* request = owned.get();
    request->m_reader = stub.AsyncRealtime(
        &request->m_context, request->m_command, &m_queue);
    owned.release();
    if (request->m_decided) {
      std::lock_guard lock(request->m_start);
      request->m_header = true;
      request->m_reader->ReadInitialMetadata(request);
    } else {
      request->m_reader->Finish(&request->m_result, &request->m_status, request);
    }
  }

 private:
  // 元数据读取和最终消息顺序处理，失败时仍取得 RPC 的最终状态。
  void poll() {
    void* raw;
    bool ok;
    while (m_queue.Next(&raw, &ok)) {
      if (raw == this) continue;  // 一次性握手通知或到期，均没有 RPC 对象。
      auto* request = static_cast<Request*>(raw);
      if (request->m_header) {
        std::lock_guard lock(request->m_start);
        request->m_header = false;
        if (ok && request->m_context.GetServerInitialMetadata().count(
                      "pop-scene-queued"))
          request->m_decided();
        request->m_reader->Finish(&request->m_result, &request->m_status,
                                  request);
      } else {
        if (!ok || !request->m_status.ok()) request->m_result.Clear();
        request->m_done(std::move(request->m_result));
        delete request;
      }
    }
  }

  grpc::CompletionQueue m_queue;  // 唯一的网络通知源。
  std::thread m_thread;           // 独立接收事件。
};

// 入场线程预建两条专用通道。后续指令不查目录、不重新读凭据。
class BoundRealtime final : public RealtimeEndpoint {
 public:
  // 两个 RPC 目标属于同一 Scene 实例，隔离快照拥塞。
  BoundRealtime(const SessionEndpoint& endpoint, RealtimeClientQueue& skills,
                RealtimeClientQueue& views)
      : m_skillChannel(skills.connect(endpoint)),
        m_skills(session::Player::NewStub(m_skillChannel)),
        m_views(session::Player::NewStub(views.connect(endpoint))),
        m_skillCalls(skills),
        m_viewCalls(views) {}

  // 只读取本次调用使用的同一条技能通道，不发起连接、不等待握手。
  std::optional<bool> skillReady() const override {
    return m_skillChannel->GetState(false) == GRPC_CHANNEL_READY;
  }

  void send(const PresenceCall& call, TimePoint until,
            std::function<void()> decided,
            std::function<void(wire::SessionResult)> done) override {
    auto request = std::make_unique<RealtimeClientQueue::Request>();
    if (!WritePresence(call, request->m_command)) {
      done({});
      return;
    }
    const auto now = std::chrono::system_clock::now();
    request->m_context.set_deadline(
        std::min(now + RPC_TIMEOUT, now + (until - Clock::now())));
    const auto op = request->m_command.mining().op();
    if (call.m_event == pop::Presence::Skill)
      request->m_decided = std::move(decided);
    request->m_done = std::move(done);
    if (op == 0 || op == 11)
      m_viewCalls.submit(*m_views, std::move(request));
    else
      m_skillCalls.submit(*m_skills, std::move(request));
  }

 private:
  std::shared_ptr<grpc::Channel> m_skillChannel;  // 与技能 Stub 共享同一连接。

  std::unique_ptr<session::Player::Stub> m_skills;  // 技能和撤销。
  std::unique_ptr<session::Player::Stub> m_views;   // 本人观察。
  RealtimeClientQueue& m_skillCalls;  // 由 GatewayClient 持有的技能完成队列。
  RealtimeClientQueue& m_viewCalls;   // 观察专用完成队列。
};

// 一次受控异步 RPC 的消息、上下文和返回通道均归本对象所有。
// 直到发送最后一个终态的完成事件，专用轮询线程才回收它。
struct RealtimeCall {
  // 同一对象不会同时挂起两个异步发送。
  enum class Stage { Accept, Header, Finish };
  std::atomic<Stage> m_stage{Stage::Accept};  // 当前网络操作。
  grpc::ServerContext m_context;            // Gateway 身份及原截止点。
  session::CharacterPresence m_call;        // 可信请求。
  wire::SessionResult m_reply;              // 已清除内部信息的结果。
  grpc::ServerAsyncResponseWriter<wire::SessionResult> m_stream{&m_context};
  std::atomic_uint m_pending{1};  // 最终业务结果和可能提前发送的初始元数据。
  std::atomic_size_t* m_active = nullptr;  // 快照或原单查询，计至发送完成。
  std::shared_ptr<SkillSchedule::Lease> m_skill;  // 与技能调度任务共同持有。

  // 只在监听服务的轮询线程完成最后一个网络事件时释放。
  ~RealtimeCall() {
    if (m_active) --*m_active;
  }

  // 场景邮箱接纳后立即允许下一意图，初始元数据不表示动作已合法起手。
  void queued() {
    m_context.AddInitialMetadata("pop-scene-queued", "1");
    ++m_pending;
    m_stage = Stage::Header;
    m_stream.SendInitialMetadata(this);
  }

  // 只有最终结果与元数据均完成时执行。普通动作直接发一次响应。
  void complete() {
    if (!--m_pending) finish(grpc::Status::OK);
  }

  // 在受理之前可以直接回送确定的错误。
  void finish(const grpc::Status& status) {
    m_stage = Stage::Finish;
    m_stream.Finish(m_reply, status, this);
  }
};

// 只报告本次投递的去向。同原号先前是否已经成立由场景原单决定。
wire::SessionResult RejectSkill(const session::CharacterPresence& call,
                                const std::string& check, const char* reason) {
  wire::SessionResult result;
  result.set_request_id(call.entry().request());
  result.set_status(wire::SESSION_REJECTED);
  auto* reply = result.mutable_mining();
  reply->set_request_id(call.entry().request());
  reply->set_space_id(call.entry().space());
  reply->set_op(call.mining().op());
  reply->set_reject_at(check);
  reply->set_reason(reason);
  return result;
}

// Player RPC 向角色所属分片投递，存储及远程等待在独立业务执行线程完成。
class PlayerService final
    : public session::Player::WithAsyncMethod_Realtime<
          session::Player::Service> {
 public:
  // 受理的工作共享通道，连接提前断开时仍可按原请求完成。
  PlayerService(const SessionConfig& config, GameWorker& worker,
                std::string instance, bool assets_enabled, NetLimits limits)
      : m_worker(worker),
        m_enter(PlayerEntryOperation(config, instance, assets_enabled)),
        m_public(worker, instance, assets_enabled),
        m_instance(std::move(instance)),
        m_assetsEnabled(assets_enabled),
        m_mining(FootEnabled() && std::getenv("GODOGS_MINING")),
        m_limit(limits.m_queueEntries) {
    if (!m_mining) return;
    for (auto& queue : m_refresh)
      queue = std::make_unique<BusinessQueue>(limits);
    m_views = std::make_unique<BusinessQueue>(limits);
    m_queries = std::make_unique<BusinessQueue>(limits);
    m_skills = std::make_unique<SkillSchedule>(
        limits,
        [this](const auto& task, SkillSchedule::Return done) {
          return postSkill(task, std::move(done));
        },
        [this](auto& task, const auto& step) {
          finishSkill(task, step);
        });
  }

  // 回收现场请求与刷新任务。战斗交付由进程在所有分片退出后停止。
  ~PlayerService() override {
    m_skills.reset();
    m_views.reset();
    m_queries.reset();
    for (auto& queue : m_refresh) queue.reset();
  }

  // 独立完成队列只服务战斗、现场读取与查单，不运行任何同步业务 RPC。
  void prepareRealtime(grpc::ServerBuilder& builder) {
    m_network = builder.AddCompletionQueue();
  }

  // gRPC 1.30 的混合服务要求专人持续拉取完成队列，不能等待同步 Player。
  void startRealtime() {
    acceptRealtime();
    m_poll = std::thread([this] {
      void* raw = nullptr;
      bool ok = false;
      std::size_t live = 1;
      while (live && m_network->Next(&raw, &ok)) {
        auto* rpc = static_cast<RealtimeCall*>(raw);
        switch (rpc->m_stage.load()) {
          case RealtimeCall::Stage::Accept:
            if (!ok) {
              delete rpc;
              --live;
              break;
            }
            if (acceptRealtime()) ++live;
            dispatchRealtime(rpc);
            break;
          case RealtimeCall::Stage::Header:
            rpc->complete();
            break;
          case RealtimeCall::Stage::Finish:
            delete rpc;
            --live;
            break;
        }
      }
    });
  }

  // 和 RequestRealtime 互斥，禁止在监听器开始关闭后补发接收请求。
  void closeRealtime() {
    std::lock_guard lock(m_acceptMutex);
    m_closing = true;
  }

  // 已受理的异步响应都已收到完成通知后才关闭队列。
  void drainRealtime() {
    m_poll.join();
    m_network->Shutdown();
    void* raw;
    bool ok;
    while (m_network->Next(&raw, &ok)) {}
  }

  // 一次只挂一个新的接收请求。每次受理后立即补充。
  bool acceptRealtime() {
    std::lock_guard lock(m_acceptMutex);
    if (m_closing) return false;
    auto* rpc = new RealtimeCall;
    RequestRealtime(&rpc->m_context, &rpc->m_call, &rpc->m_stream,
                    m_network.get(), m_network.get(), rpc);
    return true;
  }

  // 服务端按事件种类校验，游戏请求不可能从这里触发任意业务。
  void dispatchRealtime(RealtimeCall* rpc) {
    auto* ctx = &rpc->m_context;
    const auto* call = &rpc->m_call;
    const auto& intent = call->mining();
    const auto& entry = call->entry();
    const auto& route = call->binding();
    const bool view = intent.op() == 0;
    const bool query = intent.op() == 11;
    const bool skill = IsSkillOp(intent.op());
    const auto expected = skill ? pop::Presence::Skill : pop::Presence::Mining;
    const auto received = Clock::now();
    const auto now = std::chrono::system_clock::now();
    const auto deadline = std::min(ctx->deadline(), now + RPC_TIMEOUT);
    if (!m_skills || deadline <= now || !call->has_mining() ||
        (!view && !query && !skill && intent.op() != 12) ||
        call->event() != static_cast<unsigned>(expected) ||
        !entry.account() || !entry.space() || !entry.character() ||
        !entry.request() || entry.request() != intent.request_id() ||
        intent.ByteSizeLong() > 176 || intent.amounts_size() > 4 ||
        ((skill || intent.op() == 12) &&
         (!intent.command_tick() || intent.command_ms() >= TICK_STEP.count())) ||
        route.instance() != m_instance || !route.epoch() ||
        route.entity() != entry.character() || !route.session_epoch() ||
        !route.generation()) {
      rpc->finish(grpc::Status::CANCELLED);
      return;
    }
    // 观察和查单继续独立限流。技能和作业取消共用有序通道。
    if (view || query) {
      auto* active = view ? &m_activeViews : &m_activeQueries;
      if (active->fetch_add(1) >= m_limit) {
        --*active;
        rpc->finish({grpc::StatusCode::RESOURCE_EXHAUSTED, "busy"});
        return;
      }
      rpc->m_active = active;
    } else {
      // 只按已安装的控制绑定增加额度。失效绑定仍需场景按原规则裁定。
      const auto allowance = m_worker.skillAllowance(
          entry.space(), route.epoch(), ReadRoute(route).m_binding);
      rpc->m_skill = m_skills->reserve(*call, allowance);
      if (!rpc->m_skill) {
        if (skill) {
          rpc->m_reply = RejectSkill(
              *call, "worker.inflight",
              "角色保留和共享的在途条数或字节额度不足，本次未送入场景。");
          rpc->finish(grpc::Status::OK);
        } else {
          rpc->finish({grpc::StatusCode::RESOURCE_EXHAUSTED, "busy"});
        }
        return;
      }
    }
    // 绑定校验、配额分配和入队消耗原 RPC 的等待时间。
    const auto until = received + (deadline - now);
    auto replied = std::make_shared<std::atomic_bool>(false);
    auto done = [rpc, replied](wire::SessionResult result) {
      if (replied->exchange(true)) return;
      if (result.has_mining()) result.mutable_mining()->clear_scene_facts();
      rpc->m_reply.Swap(&result);
      rpc->complete();
    };
    if (view || query) {
      const bool accepted = (view ? m_views : m_queries)->submit(
          call->SpaceUsedLong() + 256,
          [this, cmd = *call, until, done](bool start) {
            try {
              if (start && Clock::now() < until) {
                if (cmd.mining().op() == 11)
                  queryOrder(cmd, until, done);
                else
                  viewFromScene(cmd, until, done);
                return;
              }
            } catch (const std::exception&) {
              // 现场拒绝或已失去绑定时绝不返回旧的私人数据。
            }
            done({});
          });
      if (!accepted) done({});
    } else {
      const auto queued = [rpc, skill] {
        if (skill) rpc->queued();
      };
      const auto decided = [this, rpc] {
        if (m_activeQueries.fetch_add(1) >= m_limit) {
          --m_activeQueries;
          return false;
        }
        // 先取得查单名额，再交还网络侧技能引用。调度器持有到本次回投完成。
        rpc->m_active = &m_activeQueries;
        rpc->m_skill.reset();
        return true;
      };
      if (!m_skills->submit({*call, until, done, queued, decided, rpc->m_skill}))
        done(RejectSkill(*call, "worker.schedule",
                         "战斗调度器已停止接收请求，本次未送入场景。"));
    }
  }

  // Locate 只读已提交的归属，在有界 RPC 线程直接查目录。迁移后的写入仍
  // 由原事务复核 owner、会话和现场，不复用上次路由，也不等待 Player 写队列。
  grpc::Status Locate(grpc::ServerContext* context, const session::Entry* in,
                      session::PlayerLocation* out) override {
    if (!in->character() || context->IsCancelled()) return grpc::Status::CANCELLED;
    try {
      const auto instance =
          PlatformOwner(in->character(), m_instance, context->deadline());
      if (!instance.empty() && instance != m_instance) {
        const auto endpoint = ResolvePlayerEndpoint(instance);
        out->set_host(endpoint.m_host);
        out->set_port(endpoint.m_port);
      }
      return grpc::Status::OK;
    } catch (...) {
      return {grpc::StatusCode::UNAVAILABLE, "player location unavailable"};
    }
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
      const auto until = Clock::now() + (deadline - now);
      if (m_mining && !DrainCombat(until, {.m_space = s->space(),
                                           .m_character = s->character()})) {
        out->set_code(session::Outcome::RETRY);
        return grpc::Status::OK;
      }
      const auto outcome = m_worker.enterPlayer(ReadEntry(*s), m_enter, until);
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

  // 已认证的网关提交失联、恢复或离场。Player 线程协调资格与持久状态，
  // Scene 独占实时状态。纯读走独立连接，任何必需的写入仍由 Player 串行提交。
  grpc::Status Presence(grpc::ServerContext* ctx,
                        const session::CharacterPresence* call,
                        wire::SessionResult* out) override {
    if (!FootEnabled() || call->event() > unsigned(pop::Presence::Skill))
      return grpc::Status::CANCELLED;
    // 标记只由网关产生。跨进程再核对操作号，禁止以普通查询进入技能通道或反向绕行。
    const auto kind = static_cast<pop::Presence>(call->event());
    if (kind == pop::Presence::Skill ||
        IsGameplayEvent(kind) != call->has_mining() ||
        (call->has_mining() &&
         (call->mining().op() <= 0 || call->mining().op() == 11 ||
          call->mining().op() == 12 ||
          IsSkillOp(call->mining().op()))))
      return grpc::Status::CANCELLED;
    const auto now = std::chrono::system_clock::now();
    const auto deadline = std::min(ctx->deadline(), now + RPC_TIMEOUT);
    const auto until = Clock::now() + (deadline - now);
    if (deadline <= now) return grpc::Status::CANCELLED;
    return business(call, out, until);
  }

  // 只有后台刷新或主动业务可调用。初次加载和周期维护走独立操作码。
  grpc::Status business(const session::CharacterPresence* call,
                        wire::SessionResult* out, TimePoint until) {
    auto result = std::make_shared<wire::SessionResult>();
    if (call->event() == unsigned(pop::Presence::Mining) &&
        call->mining().op() == 0 && tryView(*call, *result)) {
      out->Swap(result.get());
      return grpc::Status::OK;
    }
    // 调用方超时后，已受理的任务仍可能执行到回投。Worker 持有并回收此队列。
    auto work = [worker = &m_worker, instance = m_instance, mining = m_mining,
                 cmd = *call, result, until]() mutable {
      const auto& entry = cmd.entry();
      const auto& route = cmd.binding();
      const auto event = static_cast<pop::Presence>(cmd.event());
      result->set_request_id(entry.request());
      result->set_status(wire::SESSION_REJECTED);
      if (!entry.account() || !entry.character() || !entry.space()) return;
      // 旧网关仍跟踪原连接。只有平台已确认原会话失联，才允许在接管场
      // 继续处理该连接的失联/到期通知。旧技能、控制和主动离场绝不改路由。
      if (mining && route.instance() != instance &&
          route.entity() == entry.character() && route.epoch() &&
          (event == pop::Presence::Lost || event == pop::Presence::Expire)) {
        const auto epoch = worker->ownerEpoch(entry.space());
        if (epoch <= route.epoch()) return;
        const auto saved =
            PlatformPresence(cmd, instance, pop::Presence::Query, {}, {}, {});
        if (!saved.ok() || saved.control() != 1 ||
            saved.space() != entry.space() ||
            saved.epoch() != route.session_epoch() || !saved.deadline())
          return;
        cmd.mutable_binding()->set_instance(instance);
        cmd.mutable_binding()->set_epoch(epoch);
        cmd.set_deadline_unix_ms(saved.deadline());
      }
      if (event != pop::Presence::Query &&
          (route.instance() != instance || !route.session_epoch() ||
           route.entity() != entry.character() || !route.epoch()))
        return;
      auto guard = LockAvatarBinding(entry.character());
      if (IsGameplayEvent(event)) {
        // 不接收客户端身份、坐标或价格。场景检查与库存发布都通过该绑定。
        const auto& intent = cmd.mining();
        if (!std::getenv("GODOGS_MINING") || !intent.request_id() ||
            intent.request_id() != entry.request())
          return;
        // 取证和安装在 Scene 核对同一受信绑定，实时技能无法走到此路径。
        const auto scene = [&](const std::string& state,
                               wire::MiningReply& out) {
          const auto step = worker->manageSpace(
              entry.space(),
              {.m_action = SpaceAction::Mining,
               .m_epoch = route.epoch(),
               .m_operation = intent.SerializeAsString(),
               .m_members = {{.m_binding = ReadRoute(route).m_binding,
                              .m_carry = state}},
               .m_account = entry.account()});
          return step.m_ok && !step.m_checkpoint.empty() &&
                 out.ParseFromString(step.m_checkpoint);
        };
        wire::MiningReply eligibility;
        if (!scene({}, eligibility)) return;
        const bool timed = intent.op() == 25 || intent.op() == 34;
        // 现场护送命令提交的是履约状态，支付进度另查原号。
        const bool escort = intent.op() >= 37 && intent.op() <= 39 &&
                            eligibility.scene_facts() == "escort";
        if (escort || eligibility.ok() == 2 || (timed && !intent.finish())) {
          eligibility.clear_scene_facts();
          *result->mutable_mining() = std::move(eligibility);
          result->set_status(wire::SESSION_READY);
          return;
        }
        // 已绑定角色的库存、生命和原单只依赖已登记的冲突对象。
        // 场内其他队伍的发奖不占用本次业务窗口。
        if (!DrainCombat(until, {.m_space = entry.space(),
                                 .m_character = entry.character(),
                                 .m_criticalOnly = intent.op() == 32})) {
          result->set_status(wire::SESSION_RETRY);
          return;
        }
        auto state = PlatformTrade(cmd, eligibility);
        if (state.request_id() != intent.request_id()) return;
        wire::MiningReply installed;
        if (!scene(state.SerializeAsString(), installed)) return;
        installed.clear_scene_facts();
        *result->mutable_mining() = std::move(installed);
        result->set_status(wire::SESSION_READY);
        return;
      }
      if (event == pop::Presence::Transfer) {
        // 仅网关后台可投递。数据库和空间命令按原交接号重试，超时不做反向决定。
        const auto move = [&](SpaceAction action) {
          return worker->manageSpace(
              entry.space(),
              {.m_action = action,
               .m_epoch = route.epoch(),
               .m_decisionSeq = entry.request(),
               .m_members = {{.m_binding = ReadRoute(route).m_binding}}});
        };
        const auto frozen = move(SpaceAction::PrepareTruck);
        if (!frozen.m_ok) {
          if (frozen.m_error == "unknown")
            result->set_status(wire::SESSION_UNKNOWN);
          else if (frozen.m_error == "truck destination busy")
            result->set_status(wire::SESSION_RETRY);
          return;
        }
        wire::VehiclePose car;
        if (!car.ParseFromString(frozen.m_checkpoint)) return;
        if (car.transfer_state() == 1) {
          // 仅车上实际迁移的角色会更换承载。车仓和车主另由转交事务核对。
          if (mining) {
            for (Id who : car.occupants()) {
              if (who && !DrainCombat(until, {.m_space = entry.space(),
                                              .m_character = who})) {
                result->set_status(wire::SESSION_RETRY);
                return;
              }
            }
          }
          const auto decision =
              PlatformTruck(cmd, car, frozen.m_destinationEpoch);
          if (decision == 0) {
            if (!move(SpaceAction::AbortTruck).m_ok)
              result->set_status(wire::SESSION_RETRY);
            return;
          }
          result->set_status(wire::SESSION_RETRY);
          if (decision != 1) return;
          const auto applied = move(SpaceAction::CommitTruck);
          if (!applied.m_ok || !car.ParseFromString(applied.m_checkpoint))
            return;
        }
        if (car.transfer_id() != entry.request() || car.transfer_state() != 2)
          return;
        result->set_space_id(car.space_id());
        result->set_destination_epoch(frozen.m_destinationEpoch);
        *result->mutable_handoff() = car;
        result->set_status(wire::SESSION_READY);
        return;
      }
      const auto step = [&](pop::Presence op) {
        return worker->manageSpace(
            entry.space(),
            {.m_action = SpaceAction::CharacterPresence,
             .m_epoch = route.epoch(),
             .m_presence = op,
             .m_deadline = cmd.deadline_unix_ms(),
             .m_members = {{.m_binding = ReadRoute(route).m_binding}}});
      };
      const auto record = [&](pop::Presence op, Position p = {},
                              FootState stance = {},
                              std::string_view offline = {}) {
        return PlatformPresence(cmd, instance, op, p, stance, offline);
      };
      auto state = record(pop::Presence::Query);
      if (!state.ok()) return;
      const bool leaving = event == pop::Presence::Leave ||
                           event == pop::Presence::Expire;
      const bool committed =
          (event == pop::Presence::Leave && state.left()) ||
          (event == pop::Presence::Expire && state.control() == 4);
      if (event != pop::Presence::Query) {
        if (state.epoch() != route.session_epoch()) return;
        if (!committed) {
          const auto frozen = step(event);
          if (!frozen.m_ok) {
            result->set_status(wire::SESSION_RETRY);
            return;
          }
          if (mining &&
              !DrainCombat(until, {.m_space = entry.space(),
                                   .m_character = entry.character()})) {
            result->set_status(wire::SESSION_RETRY);
            return;
          }
          // 将同一冻结点的生命和脚底位置交给一个离场事务，重试沿用原号。
          state = record(event, frozen.m_position, frozen.m_stance,
                         leaving ? frozen.m_offlineState : std::string_view{});
          if (!state.ok()) {
            result->set_status(wire::SESSION_RETRY);
            return;
          }
          result->set_server_tick(frozen.m_tick);
        }
        if (leaving && std::getenv("GODOGS_MINING")) {
          // 原会话离场后按合同中最后的有效随行资格处理；原号重试不再次支付。
          if (!PlatformEscortLeave(cmd)) {
            result->set_status(wire::SESSION_RETRY);
            return;
          }
        }
        if (leaving && !step(pop::Presence::Remove).m_ok) {
          result->set_status(wire::SESSION_RETRY);
          return;
        }
      }
      result->set_character_id(entry.character());
      result->set_space_id(state.space());
      result->set_status(wire::SESSION_READY);
      result->set_control(state.control());
      result->set_deadline_unix_ms(state.deadline());
      result->set_x(state.x());
      result->set_y(state.y());
      result->set_z(state.z());
      result->set_leave_confirmed(state.left());
      result->set_map_version(2);
    };
    // 撬锁、采矿和夺车沿用原业务复核窗口。技能由独立调度线程复核。
    const auto& intent = call->mining();
    const auto op = intent.op();
    const bool timed = op == 4 || op == 25 || op == 34;
    int left = 1;
    for (;;) {
      const auto code = m_worker.runPlayerJob(
          call->entry().character(), work, sizeof(*call) + 512, until);
      if (code != AdmissionCode::Ready)
        return {grpc::StatusCode::UNAVAILABLE, "presence result unknown"};
      const auto& reply = result->mining();
      if (!left || !timed || !intent.finish() || reply.ok() != 2 ||
          reply.mine_request() != intent.request_id())
        break;
      const int remaining = reply.mine_duration_ms() - reply.mine_elapsed_ms();
      if (remaining < 0 || remaining > left * TICK_STEP.count())
        break;
      const auto resume = Clock::now() + std::chrono::milliseconds(remaining);
      if (resume >= until) break;
      --left;
      std::this_thread::sleep_until(resume);
      result->Clear();
    }
    out->Swap(result.get());
    return grpc::Status::OK;
  }

  // 在与入场相同的角色分片内执行购买、扣除或查询，RPC 超时沿原号恢复。
  grpc::Status Asset(grpc::ServerContext* context,
                     const session::PlayerAsset* input,
                     wire::AssetReceipt* out) override {
    out->set_request_id(input->command().request_id());
    if (!input->character() || !out->request_id()) {
      out->set_status(wire::ASSET_REJECTED);
      return grpc::Status::OK;
    }
    auto result = std::make_shared<wire::AssetReceipt>();
    const auto now = std::chrono::system_clock::now();
    const auto deadline = std::min(context->deadline(), now + RPC_TIMEOUT);
    auto work = [result, data = *input, instance = m_instance, deadline] {
      session::AssetOperation command;
      command.set_worker(instance);
      *command.mutable_input() = data;
      auto stub = session::AssetStore::NewStub(PlatformChannel());
      *result = AwaitPlatform<wire::AssetReceipt>(
          [&](auto* ctx, auto* cq) {
            return stub->AsyncExecute(ctx, command, cq);
          },
          deadline);
      if (result->request_id() != data.command().request_id())
        throw std::runtime_error("invalid asset receipt");
    };
    const auto code = m_worker.runPlayerJob(input->character(), std::move(work),
                                            input->ByteSizeLong() + 512,
                                            Clock::now() + (deadline - now));
    if (code == AdmissionCode::Ready)
      out->Swap(result.get());
    else
      out->set_status(code == AdmissionCode::Retry ? wire::ASSET_BUSY
                                                   : wire::ASSET_UNKNOWN);
    return grpc::Status::OK;
  }

 private:
  // 直接投递目标场景。已受理请求的回调只唤醒技能调度器。
  Admission postSkill(const SkillSchedule::Task& task,
                      SkillSchedule::Return done) {
    const auto& call = task.m_call;
    const auto& entry = call.entry();
    const auto& route = call.binding();
    const auto& intent = call.mining();
    const auto action = intent.op() == 12 ? SpaceAction::Mining
                                          : SpaceAction::Skill;
    return m_worker.postSkill(
        entry.space(),
        {.m_action = action,
         .m_epoch = route.epoch(),
         .m_operation = intent.SerializeAsString(),
         .m_presence = pop::Presence::Skill,
         .m_members = {{.m_binding = ReadRoute(route).m_binding}},
         .m_account = entry.account(),
         .m_commandTick = intent.command_tick(),
         .m_commandMs = intent.command_ms()},
        std::move(done));
  }

  // 只答复这次意图的裁定。后续固定段不产生网络调用和重复投递。
  void finishSkill(SkillSchedule::Task& task, const SpaceCommandResult& step) {
    const auto& call = task.m_call;
    const auto& entry = call.entry();
    wire::MiningReply reply;
    if (!step.m_ok) {
      if (step.m_error.starts_with("mailbox.")) {
        task.m_reply(RejectSkill(call, "worker." + step.m_error,
                                 "本次未进入场景战斗队列。"));
      } else if (step.m_error == "dispatch_deadline") {
        task.m_reply(RejectSkill(call, "worker.dispatch_deadline",
                                 "调度等待超时，本次未送入场景。"));
      } else if (step.m_error == "expired" || step.m_error == "cancelled") {
        task.m_reply(RejectSkill(call, "scene." + step.m_error,
                                 "本次已排队，场景处理前已失效。"));
      } else if (step.m_error == "presence binding changed" ||
                 step.m_error == "presence owner changed" ||
                 step.m_error == "not controllable") {
        task.m_reply(RejectSkill(call, "scene.binding",
                                 "当前角色不受此连接控制，本次未执行。"));
      } else {
        task.m_reply({});
      }
      return;
    }
    if (!reply.ParseFromString(step.m_checkpoint) ||
        reply.request_id() != entry.request()) {
      task.m_reply({});
      return;
    }
    // 同号重发可命中场景热原单，沿用当时已生效的伤害、消耗与动作进度。
    // 此处只答复现场结果。op11 查单仍由 FinishCombat 等待持久提交。
    if (reply.scene_facts() != "history") {
      // 热原单只回当时的裁定。按已验证的当前连接路由，不带旧场景快照。
      if (!reply.bag_max_slots()) reply.set_space_id(entry.space());
      reply.clear_scene_facts();
      wire::SessionResult result;
      result.set_request_id(entry.request());
      result.set_status(wire::SESSION_READY);
      result.mutable_mining()->Swap(&reply);
      task.m_reply(std::move(result));
    } else {
      // 冷原单交还独立查询预算，不重做攻击。
      if (task.m_decided && task.m_decided())
        FinishCombat(call, std::move(reply), task.m_reply, task.m_until);
      else
        task.m_reply({});
    }
  }

  // 只向仍拥有本角色的当前连接提供原单。历史财物查单留在业务队列内处理。
  void queryOrder(const session::CharacterPresence& call, TimePoint until,
                  const std::function<void(wire::SessionResult)>& done) {
    const auto& entry = call.entry();
    const auto& route = call.binding();
    const auto step = m_worker.manageSpace(
        entry.space(), {.m_action = SpaceAction::Mining,
                        .m_epoch = route.epoch(),
                        .m_operation = call.mining().SerializeAsString(),
                        .m_members = {{.m_binding = ReadRoute(route).m_binding}},
                        .m_account = entry.account()});
    wire::MiningReply reply;
    if (!step.m_ok || !reply.ParseFromString(step.m_checkpoint) ||
        reply.request_id() != entry.request() || reply.ok() != 1) {
      done({});
      return;
    }
    reply.Clear();
    if (QueryCombat(entry.character(), entry.request(), reply)) {
      reply.set_receipt_id(entry.request());
      if (!reply.receipt_op()) reply.set_receipt_op(reply.op());
      reply.set_op(11);
      FinishCombat(call, std::move(reply), done, until);
      return;
    }
    // 冷原单交给后台分区，不能占用本机内存原单的查询线程。
    refresh(call, until, done);
  }

  // op0 直接读取本人绑定的当前视图。首次没有视图时异步完成初始化。
  void viewFromScene(const session::CharacterPresence& call, TimePoint until,
                     const std::function<void(wire::SessionResult)>& done) {
    const auto& entry = call.entry();
    const auto& route = call.binding();
    const auto step = m_worker.manageSpace(
        entry.space(), {.m_action = SpaceAction::Mining,
                        .m_epoch = route.epoch(),
                        .m_operation = call.mining().SerializeAsString(),
                        .m_members = {{.m_binding = ReadRoute(route).m_binding,
                                       .m_carry = "cached"}},
                        .m_account = entry.account()});
    wire::SessionResult cached;
    auto* reply = cached.mutable_mining();
    if (!step.m_ok || !reply->ParseFromString(step.m_checkpoint) ||
        reply->request_id() != entry.request()) {
      done({});
      return;
    }
    const bool warm = reply->ok() == 1 && reply->market_time_ms() &&
                      reply->space_id() == entry.space() && !reply->op();
    if (warm) {
      cached.set_request_id(entry.request());
      cached.set_status(wire::SESSION_READY);
      done(std::move(cached));
    }
    // 只合并未结束的刷新。缓存命中不停止市场、护送等后台业务更新。
    const auto who = entry.character();
    bool start;
    {
      std::lock_guard lock(m_refreshMutex);
      start = m_refreshing.insert(who).second;
    }
    if (!start) {
      if (!warm) done({});
      return;
    }
    const auto finish = [this, who, warm, done](wire::SessionResult result) {
      {
        std::lock_guard lock(m_refreshMutex);
        m_refreshing.erase(who);
      }
      if (!warm) done(std::move(result));
    };
    refresh(call, until, finish);
  }

  // 仅业务读取和需要持久化的维护使用这四个入口。网络与判定线程不做等待。
  void refresh(const session::CharacterPresence& call, TimePoint until,
               const std::function<void(wire::SessionResult)>& finish) {
    const auto who = call.entry().character();
    if (!m_refresh[who % m_refresh.size()]->submit(
            call.SpaceUsedLong() + 256,
            [this, call, finish, until](bool start) {
              wire::SessionResult result;
              try {
                if (start && Clock::now() < until)
                  business(&call, &result, until);
              } catch (const std::exception&) {
                result.Clear();
              }
              finish(std::move(result));
            }))
      finish({});
  }

  // 只有数据库的一致读和当前 Scene 都能证明无需推进事务才复用私有快照。
  // 内部视图仅刷新业务快照，不触碰绑定锁。过期、首次进入和需结算的情况回到
  // 完整 Player 工作流。读失败本身不产生业务结果。
  bool tryView(const session::CharacterPresence& call, wire::SessionResult& out) {
    const auto& entry = call.entry();
    const auto& route = call.binding();
    const auto& intent = call.mining();
    if (!std::getenv("GODOGS_MINING") || !entry.account() || !entry.character() ||
        !entry.space() || !entry.request() || intent.request_id() != entry.request() ||
        route.instance() != m_instance || !route.session_epoch() || !route.epoch() ||
        !route.generation() || route.entity() != entry.character())
      return false;
    try {
      auto state = PlatformPlayerView(call);
      if (!state.market_time_ms()) return false;
      const auto step = m_worker.manageSpace(
          entry.space(), {.m_action = SpaceAction::Mining,
                          .m_epoch = route.epoch(),
                          .m_operation = intent.SerializeAsString(),
                          .m_members = {{.m_binding = ReadRoute(route).m_binding,
                                         .m_carry = "view" + state.SerializeAsString()}},
                          .m_account = entry.account()});
      wire::MiningReply reply;
      if (!step.m_ok || !reply.ParseFromString(step.m_checkpoint) ||
          !reply.market_time_ms() || reply.ok() != 1 || reply.op() ||
          reply.space_id() != entry.space() || reply.request_id() != entry.request())
        return false;
      reply.clear_scene_facts();
      out.set_request_id(entry.request());
      out.set_status(wire::SESSION_READY);
      out.mutable_mining()->Swap(&reply);
      return true;
    } catch (const std::exception&) {
      return false;
    }
  }

  GameWorker& m_worker;  // 角色分片及其有界任务执行器。
  std::shared_ptr<const PlayerOperation> m_enter;  // 入场事务和跨服务步骤。
  PublicPlayer m_public;   // 角色选择和公共业务身份校验。
  std::string m_instance;  // 本进程独立启动身份，用于角色写入隔离。
  bool m_assetsEnabled;    // 本 Player 是否显式装配资产后台。
  const bool m_mining;     // 仅 Godogs 入口装配实时调度。
  const std::size_t m_limit;  // 快照、查单各自的在途调用上限。
  std::atomic_size_t m_activeViews{};   // 含等待初始库存的观察。
  std::atomic_size_t m_activeQueries{};  // 原单查询独立在途预算。
  std::mutex m_refreshMutex;  // 仅在启动和完成背景刷新时短暂使用。
  std::set<Id> m_refreshing;  // 同角色只允许一个在途刷新。
  std::array<std::unique_ptr<BusinessQueue>, 4> m_refresh;  // 后台读取业务。
  std::unique_ptr<BusinessQueue> m_views;   // 只读取 Scene 快照。
  std::unique_ptr<BusinessQueue> m_queries;  // 热原单和持久原单查询。
  std::unique_ptr<SkillSchedule> m_skills;  // 真实意图的一次性投递和回执。
  std::unique_ptr<grpc::ServerCompletionQueue> m_network;  // 专用完成队列。
  std::mutex m_acceptMutex;  // 保护挂起接收与关停顺序。
  bool m_closing = false;    // 已经停止接受新调用。
  std::thread m_poll;        // 唯一网络事件消费者。
};

// 一个 Gateway 按配置共享受信的 Auth 和角色分片通道，RPC 在其后台执行器运行。
class GatewayClient final : public GatewaySessionService {
 public:
  // 同一角色在部署固定的目录中始终选中同一 Player 分片端点。
  explicit GatewayClient(const SessionConfig& config)
      : m_auth(session::Auth::NewStub(SessionChannel(*config.m_auth))),
        m_platform(session::Platform::NewStub(SessionChannel(*config.m_auth))) {
    if (FootEnabled() && std::getenv("GODOGS_MINING")) {
      m_skillCalls = std::make_unique<RealtimeClientQueue>();
      m_viewCalls = std::make_unique<RealtimeClientQueue>();
    }
    for (const auto& remote : config.m_players) {
      m_players.push_back(session::Player::NewStub(SessionChannel(remote)));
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
    std::shared_ptr<RealtimeEndpoint> realtime;
    if (FootEnabled() && std::getenv("GODOGS_MINING"))
      realtime = realtimeFor(route.m_instance, character % m_players.size());
    return {
        .m_status = SessionStatus::Ready,
        .m_route = {.m_target = {space, route.m_binding},
                    .m_worker = std::move(route.m_instance),
                    .m_ownerEpoch = route.m_ownerEpoch,
                    .m_endpoint = {out.scene_host(), static_cast<std::uint16_t>(
                                                         out.scene_port())},
                    .m_durableEffects = route.m_durableEffects},
        .m_tick = route.m_tick,
        .m_realtime = std::move(realtime)};
  }

  // 只有 Gateway 能向内部服务声明失联或已安装本人基线。
  void presence(const PresenceCall& call, wire::SessionResult& result) override {
    session::CharacterPresence cmd;
    if (!WritePresence(call, cmd)) return;
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + RPC_TIMEOUT);
    auto stub = playerFor(call.m_character);
    if (!stub->Presence(&ctx, cmd, &result).ok()) {
      result.Clear();
      result.set_request_id(call.m_request);
      result.set_status(wire::SESSION_UNKNOWN);
    }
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
  // 只有接入线程调用。按已授权的 Scene Worker 实例和凭据分组复用通道，
  // 不以 Player 持有者代替现场实例。无活跃引用的旧实例在下次入场时回收。
  std::shared_ptr<RealtimeEndpoint> realtimeFor(const std::string& instance,
                                                std::size_t shard) {
    std::erase_if(m_realtime, [](const auto& item) {
      return item.second.expired();
    });
    auto& prior = m_realtime[{instance, shard}];
    if (auto current = prior.lock()) return current;
    auto target = std::make_shared<BoundRealtime>(
        SessionEndpoint{ResolvePlayerEndpoint(instance), m_playerTls[shard]},
        *m_skillCalls, *m_viewCalls);
    prior = target;
    return target;
  }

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
        std::shared_ptr<session::Player::Stub> peer = session::Player::NewStub(
            SessionChannel({endpoint, m_playerTls[index]}));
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
    return session::Player::NewStub(SessionChannel(
        {{location.host(), static_cast<std::uint16_t>(location.port())},
         m_playerTls[index]}));
  }

  std::unique_ptr<RealtimeClientQueue> m_skillCalls;  // 技能网络事件。
  std::unique_ptr<RealtimeClientQueue> m_viewCalls;   // 观察网络事件。
  std::unique_ptr<session::Auth::Stub> m_auth;  // 登录票据消费。
  std::unique_ptr<session::Platform::Stub>
      m_platform;  // 认证网关专用的公共服务端口。
  std::vector<TlsFiles> m_playerTls;  // 各数据分片允许的 Player 服务身份。
  std::vector<std::shared_ptr<session::Player::Stub>>
      m_players;  // 按角色分片。
  std::map<std::pair<std::string, std::size_t>,
           std::weak_ptr<RealtimeEndpoint>> m_realtime;  // 随在场路由存活。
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
      *config.m_listen, limits, config, worker, instance, assets_enabled,
      limits);
}
std::unique_ptr<NetworkListener> ListenScene(const SessionConfig& config,
                                             NetLimits limits,
                                             const std::string& instance,
                                             GameWorker& worker) {
  return std::make_unique<Listener<SceneService>>(*config.m_attachListen,
                                                  limits, instance, worker);
}
}  // namespace pop
