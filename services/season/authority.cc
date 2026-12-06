// 游戏的可信来源提交连续积分序号、截止位置与奖励规则；独立 TLS
// 身份隔离游戏写入。
#include "services/season/authority.h"

#include <google/protobuf/util/json_util.h>
#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <chrono>
#include <future>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>

#include "engine/net/business_queue.h"
#include "engine/net/grpc_tls.h"
#include "season_authority.grpc.pb.h"
#include "services/assets/repository.h"

namespace pop {
namespace {
using GameCommand = season::internal::GameCommand;
// 将受信命令转为角色与 World
// 分片中已经规定的持久操作。受理后的超时由业务键恢复。
std::string Submit(const season::internal::GameCommand& input) {
  const auto period = std::to_string(input.period_id());
  const auto world = AssetDomain::World;
  switch (input.command_case()) {
    case GameCommand::kOpen: {
      const auto& open = input.open();
      if (!input.period_id() || open.sources().empty() ||
          open.sources_size() > 256 || open.prizes_size() > 1024)
        return "rejected";
      std::set<std::uint64_t> sources(open.sources().begin(),
                                      open.sources().end());
      if (sources.contains(0) ||
          sources.size() != static_cast<size_t>(open.sources_size()))
        return "rejected";
      std::set<std::uint64_t> ranks;
      for (const auto& prize : open.prizes())
        if (!prize.rank() || !ranks.insert(prize.rank()).second ||
            !prize.asset() || !prize.expires() || !prize.quantity() ||
            (prize.kind() != "ITEM" && prize.kind() != "CURRENCY") ||
            prize.body().size() > 384)
          return "rejected";
      google::protobuf::util::JsonPrintOptions options;
      options.always_print_primitive_fields = true;
      std::string json;
      if (!google::protobuf::util::MessageToJsonString(open, &json, options)
               .ok())
        return "rejected";
      return AssetScalar(world,
                         "CALL "
                         "pop_season_open(?,JSON_EXTRACT(?,'$.sources'),JSON_"
                         "EXTRACT(?,'$.prizes'))",
                         {period, json, json});
    }
    case GameCommand::kScore: {
      const auto& r = input.score();
      if (!input.period_id() || !r.source() || !r.sequence() || !r.character())
        return "rejected";
      return AssetScalar(
          world, "CALL pop_season_score(?,?,?,?,?)",
          {period, std::to_string(r.source()), std::to_string(r.sequence()),
           std::to_string(r.character()), std::to_string(r.delta())});
    }
    case GameCommand::kCutoff: {
      const auto& r = input.cutoff();
      if (!input.period_id() || !r.source()) return "rejected";
      return AssetScalar(world, "CALL pop_season_cutoff(?,?,?)",
                         {period, std::to_string(r.source()),
                          std::to_string(r.last_sequence())});
    }
    case GameCommand::kClose:
      if (!input.period_id()) return "rejected";
      return AssetScalar(world, "CALL pop_season_close(?)", {period});
    case GameCommand::kCreateMail: {
      const auto& m = input.create_mail();
      if (!m.character() || !m.asset() || !m.quantity() || !m.expires() ||
          m.grant_id().size() != 32 ||
          m.grant_id().find_first_not_of("abcdef0123456789") !=
              std::string::npos ||
          (m.kind() != "CURRENCY" && m.kind() != "ITEM") ||
          m.body().size() > 384)
        return "rejected";
      return AssetScalar(
          world, "CALL pop_season_create_mail(?,?,?,?,?,?,?)",
          {m.grant_id(), std::to_string(m.character()), m.body(), m.kind(),
           std::to_string(m.asset()), std::to_string(m.quantity()),
           std::to_string(m.expires())});
    }
    case GameCommand::kRevoke: {
      const auto& id = input.revoke().grant_id();
      if (id.size() != 32 ||
          id.find_first_not_of("abcdef0123456789") != std::string::npos)
        return "rejected";
      return AssetScalar(world, "CALL pop_season_revoke(?)", {id});
    }
    default:
      return "rejected";
  }
}

// 区分 SQL 显式业务拒绝和无法确定提交结果的基础设施错误。
std::string Execute(const GameCommand& input) {
  try {
    return Submit(input);
  } catch (const std::exception& error) {
    static const std::set<std::string_view> rejected = {
        "invalid_period", "period_conflict", "invalid_source",
        "invalid_score",  "score_conflict",  "past_source_cutoff",
        "invalid_cutoff", "missing_period",  "invalid_mail",
        "mail_conflict",  "missing_mail"};
    return rejected.contains(error.what()) ? "rejected" : "unknown";
  }
}

// 独立的业务监听器接收游戏服务证书，将请求交给持久执行线程。
class Authority final : public NetworkListener,
                        public season::internal::SeasonAuthority::Service {
 public:
  // 构造时验证监听地址和双向证书，端口未就绪时中止启动。
  Authority(const SessionEndpoint& local, NetLimits limits) : m_queue(limits) {
    grpc::ServerBuilder builder;
    grpc::ResourceQuota quota;
    quota.SetMaxThreads(
        static_cast<int>(std::max<std::size_t>(2, limits.m_maxConnections)));
    builder.SetResourceQuota(quota);
    builder.SetMaxReceiveMessageSize(MAX_REALTIME_FRAME_BYTES);
    builder.SetSyncServerOption(grpc::ServerBuilder::MIN_POLLERS, 1);
    builder.SetSyncServerOption(grpc::ServerBuilder::MAX_POLLERS, 4);
    const auto& address = local.m_endpoint;
    const auto host = address.m_host.find(':') == std::string::npos
                          ? address.m_host
                          : "[" + address.m_host + "]";
    builder.AddListeningPort(host + ":" + std::to_string(address.m_port),
                             ControlCredentials(local.m_tls));
    builder.RegisterService(this);
    m_server = builder.BuildAndStart();
    if (!m_server) throw std::runtime_error("season authority unavailable");
  }
  // 停止监听后等待回调结束，再回收队列和正在执行的数据库任务。
  ~Authority() override {
    m_server->Shutdown(std::chrono::system_clock::now());
    m_server->Wait();
  }
  // 调用者断开后任务持有请求副本和回执，不借用 RPC 的栈或输出内存。
  grpc::Status Apply(grpc::ServerContext* context, const GameCommand* input,
                     season::internal::GameResult* out) override {
    const auto deadline =
        std::min(context->deadline(),
                 std::chrono::system_clock::now() + std::chrono::seconds(3));
    auto done = std::make_shared<std::promise<std::string>>();
    auto future = done->get_future();
    if (!m_queue.submit(256 + input->ByteSizeLong(), [req = *input, done,
                                                      deadline](bool ready) {
          done->set_value(ready && std::chrono::system_clock::now() < deadline
                              ? Execute(req)
                              : "busy");
        }))
      out->set_status("busy");
    else if (future.wait_until(deadline) == std::future_status::ready)
      out->set_status(future.get());
    else
      out->set_status("unknown");
    return grpc::Status::OK;
  }

 private:
  BusinessQueue m_queue;                   // 每个可信端点独有的命令受理预算。
  std::unique_ptr<grpc::Server> m_server;  // 仅当前进程管理的监听器。
};
}  // namespace
std::unique_ptr<NetworkListener> StartSeasonAuthority(
    const SessionEndpoint& endpoint, NetLimits limits) {
  return std::make_unique<Authority>(endpoint, limits);
}
}  // namespace pop
