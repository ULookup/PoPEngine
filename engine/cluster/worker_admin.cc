// 将经身份验证的控制调用交给实际 Scene 分片，恢复包只与本机制品清单匹配。
#include "engine/cluster/worker_admin.h"

#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "engine/core/log.h"
#include "engine/net/grpc_tls.h"
#include "engine/scene/map_config.h"
#include "engine/session/character_world.h"
#include "space_checkpoint.pb.h"
#include "tools/cluster/activation_guard.h"
#include "worker_admin.grpc.pb.h"

namespace pop {
namespace {

// 对象上传和 SQL 提交在协调侧执行，Worker 仅接受有界的单场恢复包。
constexpr int MAX_ADMIN_BYTES = 4 * 1024 * 1024;

// 无会话集群保留原本的本地控制校验。有会话的 Worker 必须通过 Platform，
// 请求失败不降级直连主库。管理线程按原控制队列预算汇总恢复包。
std::vector<AvatarMember> ReadAuthority(const cluster::Command& cmd,
                                        SpaceAction action,
                                        std::size_t budget = 0,
                                        bool reconcile = false) {
  AuthorityRead query{.m_action = action,
                      .m_space = cmd.space(),
                      .m_instance = cmd.instance(),
                      .m_epoch = cmd.epoch(),
                      .m_operation = cmd.operation(),
                      .m_members = reconcile};
  auto read = &character_world::Read;
#ifdef POP_BUILD_SESSIONS
  if (PlatformEnabled()) read = &PlatformAuthority;
#endif
  std::vector<AvatarMember> members;
  for (;;) {
    auto page = read(query);
    if (!reconcile) return page;
    if (page.size() > AUTHORITY_PAGE_SIZE)
      throw std::runtime_error("invalid member page");
    const Id previous = query.m_after;
    for (auto& member : page) {
      if (member.m_binding.m_entity <= previous)
        throw std::runtime_error("invalid member cursor");
      const auto bytes = sizeof(member) + member.m_carry.capacity();
      if (bytes > budget)
        throw std::runtime_error("member recovery exceeds control budget");
      budget -= bytes;
      query.m_after = std::max(query.m_after, member.m_binding.m_entity);
      members.push_back(std::move(member));
    }
    if (page.size() < AUTHORITY_PAGE_SIZE) return members;
  }
}

// 将内部 RPC 映射到 Scene 能按 Tick 安全点提交的动作。
SpaceAction SceneAction(cluster::Command::Action action) {
  switch (action) {
    case cluster::Command::ACTIVATE:
      return SpaceAction::Activate;
    case cluster::Command::CHECKPOINT:
      return SpaceAction::Checkpoint;
    case cluster::Command::CONFIRM_CHECKPOINT:
      return SpaceAction::ConfirmCheckpoint;
    case cluster::Command::FREEZE:
      return SpaceAction::Freeze;
    case cluster::Command::INSPECT_ARRIVAL:
      return SpaceAction::InspectArrival;
    case cluster::Command::DEPART_AVATAR:
      return SpaceAction::DepartAvatar;
    case cluster::Command::ARRIVE_AVATAR:
      return SpaceAction::ArriveAvatar;
    case cluster::Command::FINISH_DEPARTURE:
      return SpaceAction::FinishDeparture;
    case cluster::Command::RESUME:
      return SpaceAction::Resume;
    case cluster::Command::RESTORE:
      return SpaceAction::Restore;
    case cluster::Command::VALIDATE_RULES:
      return SpaceAction::ValidateRules;
    case cluster::Command::SWITCH_RULES:
      return SpaceAction::SwitchRules;
    default:
      throw std::invalid_argument("unknown worker action");
  }
}

// 单进程的控制服务串行化排空和激活。实时输入使用独立的 Scene 邮箱。
class Admin final : public NetworkListener,
                    public cluster::WorkerAdmin::Service {
 public:
  // 配置包文件在 ready 之前读入内存，恢复时按检查点内的版本定位。
  Admin(const Config& config, std::string instance, GameWorker& worker)
      : m_config(config), m_instance(std::move(instance)), m_worker(worker) {
    const auto& settings = *config.m_cluster;
    for (const auto& [name, files] : settings.m_releases) {
      m_packages.emplace(name, LoadRulePackage(files.first, files.second));
    }
    for (const auto& space : config.m_spaces) {
      if (space.m_scene) {
        m_defaults.emplace(space.m_id,
                           LoadRulePackage(space.m_scene->m_ruleConfigFile,
                                           space.m_scene->m_rulesFile));
      }
    }

    grpc::ServerBuilder builder;
    builder.SetMaxReceiveMessageSize(MAX_ADMIN_BYTES);
    builder.SetMaxSendMessageSize(MAX_ADMIN_BYTES);
    builder.SetSyncServerOption(
        grpc::ServerBuilder::SyncServerOption::MAX_POLLERS, 4);
    builder.AddChannelArgument(GRPC_ARG_MAX_CONCURRENT_STREAMS, 8);
    grpc::ResourceQuota quota;
    quota.Resize(8 * MAX_ADMIN_BYTES);
    builder.SetResourceQuota(quota);
    const auto& endpoint = settings.m_rpc;
    const auto host = endpoint.m_host.find(':') == std::string::npos
                          ? endpoint.m_host
                          : "[" + endpoint.m_host + "]";
    builder.AddListeningPort(host + ":" + std::to_string(endpoint.m_port),
                             ControlCredentials(settings.m_tls));
    builder.RegisterService(this);
    m_server = builder.BuildAndStart();
    if (!m_server) throw std::runtime_error("cannot start worker admin RPC");
    LOG_INFO("event=worker_ready artifact={} state=READY", settings.m_artifact);
  }

  // 先关闭监听并等待现有管理回调，再由进程入口释放 Worker。
  ~Admin() override { m_server->Shutdown(std::chrono::system_clock::now()); }

  // 绑定实例后执行一项操作，只接受清单里的包名和有界的数值参数。
  grpc::Status Apply(grpc::ServerContext* context, const cluster::Command* cmd,
                     cluster::Result* reply) override {
    const auto wall = std::chrono::system_clock::now().time_since_epoch();
    const auto started = Clock::now();
    auto status = applyCommand(context, cmd, reply);
    const auto trace = context->client_metadata().find("traceparent");
    const auto transfer = context->client_metadata().find("pop-transfer-id");
    if (trace != context->client_metadata().end() &&
        transfer != context->client_metadata().end()) {
      // 仅记录来自受信控制方的有界标识，不将 metadata 或请求体原样写入日志。
      const std::string_view parent(trace->second.data(), trace->second.size());
      const std::string_view id(transfer->second.data(),
                                transfer->second.size());
      constexpr std::string_view HEX = "0123456789abcdef-";
      constexpr std::string_view IDS =
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-";
      if (parent.size() == 55 && parent.find_first_not_of(HEX) == parent.npos &&
          !id.empty() && id.size() <= 96 &&
          id.find_first_not_of(IDS) == id.npos) {
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() -
                                                                 started)
                .count();
        const auto start =
            std::chrono::duration_cast<std::chrono::nanoseconds>(wall).count();
        LOG_INFO(
            "event=worker_rpc_trace traceparent={} transfer_id={} "
            "action={} space={} epoch={} start_ns={} elapsed_ns={} ok={}",
            parent, id, cluster::Command::Action_Name(cmd->action()),
            cmd->space(), cmd->epoch(), start, elapsed, status.ok());
      }
    }
    return status;
  }

 private:
  // 执行一次请求，不论在哪个前置条件返回，都由外层记录真实完成状态。
  grpc::Status applyCommand(grpc::ServerContext* context,
                            const cluster::Command* cmd,
                            cluster::Result* reply) {
    if (cmd->instance() != m_instance) {
      return {grpc::StatusCode::FAILED_PRECONDITION,
              "worker incarnation changed"};
    }
    std::lock_guard lock(m_mutex);
    if (context->IsCancelled()) return grpc::Status::CANCELLED;
    reply->set_instance(m_instance);
    reply->set_artifact(m_config.m_cluster->m_artifact);
    if (cmd->action() == cluster::Command::DRAIN) {
      m_draining = true;
      LOG_INFO("event=worker_drain artifact={}", reply->artifact());
    }
    reply->set_draining(m_draining);
    if (cmd->action() == cluster::Command::STATUS ||
        cmd->action() == cluster::Command::DRAIN) {
      for (const auto& space : m_config.m_spaces) {
        if (m_worker.ownerEpoch(space.m_id)) reply->add_serving(space.m_id);
      }
      if (cmd->space()) {
        if (!m_worker.snapshot(cmd->space())) {
          return {grpc::StatusCode::NOT_FOUND, "space resources unavailable"};
        }
        reply->set_epoch(m_worker.ownerEpoch(cmd->space()));
      }
      return grpc::Status::OK;
    }

    try {
      if (!cmd->space() || !cmd->epoch()) {
        throw std::invalid_argument("missing space or epoch");
      }
      if (m_draining && cmd->action() == cluster::Command::INSPECT_ARRIVAL)
        return {grpc::StatusCode::FAILED_PRECONDITION, "target draining"};
      if (m_draining && cmd->action() == cluster::Command::RESTORE) {
        // 排空阻止新预装，已经提交给本实例的归属仍可完成接管。
        ReadAuthority(*cmd, SpaceAction::Activate);
      }
      SpaceCommand request{SceneAction(cmd->action()), cmd->epoch()};
      std::unique_lock<std::mutex> avatar_lock;
      if (cmd->action() == cluster::Command::INSPECT_ARRIVAL ||
          cmd->action() == cluster::Command::DEPART_AVATAR ||
          cmd->action() == cluster::Command::ARRIVE_AVATAR ||
          cmd->action() == cluster::Command::FINISH_DEPARTURE) {
        request.m_operation = cmd->operation();
        request.m_members = ReadAuthority(*cmd, request.m_action);
        if (request.m_members.size() != 1)
          throw std::runtime_error("missing avatar transfer member");
        avatar_lock =
            LockAvatarBinding(request.m_members.front().m_binding.m_entity);
      }
      request.m_checkpointTick = cmd->tick();
      request.m_decisionSeq = cmd->decision_seq();
      if (cmd->action() == cluster::Command::RESTORE) {
        checkpoint::SpaceImage snapshot;
        if (!snapshot.ParseFromString(cmd->checkpoint()) ||
            snapshot.space_id() != cmd->space()) {
          throw std::invalid_argument("invalid restore image");
        }
        request.m_checkpoint = cmd->checkpoint();
        if (snapshot.ruleset_id()) {
          request.m_rules = matchingPackage(cmd->space(), snapshot);
        }
      } else if (cmd->action() == cluster::Command::VALIDATE_RULES ||
                 cmd->action() == cluster::Command::SWITCH_RULES) {
        const auto it = m_packages.find(cmd->package());
        if (it == m_packages.end())
          throw std::invalid_argument("unknown rule package");
        request.m_rules = it->second;
        if (cmd->action() == cluster::Command::SWITCH_RULES &&
            (cmd->ruleset() != it->second.m_rulesetId ||
             cmd->config() != it->second.m_configId)) {
          throw std::invalid_argument("release version mismatch");
        }
      }
      if (cmd->action() == cluster::Command::ACTIVATE) {
        // 管理线程等待当前授权，普通 Tick 不参与数据库或网络调用。
        const auto lane = static_cast<std::size_t>(Lane::Control);
        request.m_reconcileMembers =
            cmd->epoch() > 1 && !m_worker.ownerEpoch(cmd->space()) &&
            m_config.m_sessions && m_config.m_sessions->m_attachListen;
        request.m_members = ReadAuthority(*cmd, request.m_action,
                                          m_config.m_budgets[lane].m_bytes,
                                          request.m_reconcileMembers);
      } else if (cmd->action() == cluster::Command::FREEZE ||
                 cmd->action() == cluster::Command::RESUME) {
        ReadAuthority(*cmd, request.m_action);
      }
      if (context->IsCancelled()) return grpc::Status::CANCELLED;
      auto result = m_worker.manageSpace(cmd->space(), std::move(request));
      LOG_INFO(
          "event=space_control action={} space={} epoch={} tick={} "
          "operation={} ok={}",
          cluster::Command::Action_Name(cmd->action()), cmd->space(),
          cmd->epoch(), result.m_tick, cmd->operation(), result.m_ok);
      if (!result.m_ok) {
        return {grpc::StatusCode::FAILED_PRECONDITION, result.m_error};
      }
      reply->set_epoch(result.m_epoch);
      reply->set_tick(result.m_tick);
      reply->set_ruleset(result.m_rulesetId);
      reply->set_config(result.m_configId);
      reply->set_decision_seq(result.m_decisionSeq);
      reply->mutable_checkpoint()->swap(result.m_checkpoint);
      return grpc::Status::OK;
    } catch (const std::exception& error) {
      return {grpc::StatusCode::FAILED_PRECONDITION, error.what()};
    }
  }

  // 在预热资源中匹配产生该快照的不可变版本，随后由 Scene 核验地图。
  const RulePackage& matchingPackage(
      SpaceId space, const checkpoint::SpaceImage& image) const {
    auto matches = [&](const RulePackage& package) {
      return package.m_rulesetId == image.ruleset_id() &&
             package.m_configId == image.config_id() &&
             package.m_resourceId == image.resource_id();
    };
    auto original = m_defaults.find(space);
    if (original != m_defaults.end() && matches(original->second)) {
      return original->second;
    }
    for (const auto& [_, package] : m_packages) {
      if (matches(package)) return package;
    }
    throw std::runtime_error("checkpoint rule package unavailable");
  }

  const Config& m_config;  // 进程只读配置与已预热的 Space 列表。
  std::string m_instance;  // 本次启动的 UUID。
  GameWorker& m_worker;    // 由进程入口持有的权威执行域。
  std::map<std::string, RulePackage> m_packages;  // 按发布清单名称寻址。
  std::map<SpaceId, RulePackage> m_defaults;      // 各场出厂规则包。
  std::mutex m_mutex;                             // 串行化本实例上的管理决策。
  bool m_draining = false;                        // 排空后拒绝取得新的 Space。
  std::unique_ptr<grpc::Server> m_server;         // 内网管理监听器。
};

}  // namespace

std::unique_ptr<NetworkListener> StartWorkerAdmin(const Config& config,
                                                  const std::string& instance,
                                                  GameWorker& worker) {
  return std::make_unique<Admin>(config, instance, worker);
}

}  // namespace pop
