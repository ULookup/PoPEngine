// Platform 处理已授权的公共业务，Player 执行角色会话与资产事务。
#include "engine/session/public_services.h"

#include <future>

#include "services/admission/admission.h"
#include "services/assets/assets.h"
#include "services/community/community.h"
#include "services/game_worker.h"
#include "services/market/market.h"
#include "services/season/season.h"

namespace pop {
namespace {
// RPC 等候预算与其他内部业务接口一致。
TimePoint Deadline(const grpc::ServerContext& ctx) {
  const auto now = std::chrono::system_clock::now();
  return Clock::now() +
         (std::min(ctx.deadline(), now + std::chrono::seconds(3)) - now);
}

// 将网关提供的可信角色和物理连接复制为队列可持有的值。
AdmissionRequest Identity(const session::Entry& in) {
  return {.m_account = in.account(),
          .m_character = in.character(),
          .m_space = 0,
          .m_request = in.request(),
          .m_connection = in.connection(),
          .m_reconnect = false};
}

// 阻塞等待数据库或消息服务只发生在公共服务自己的执行线程上。
business::Reply Dispatch(const session::PublicCall& input) {
  const auto& req = input.request();
  const auto& who = input.identity();
  business::Reply out;
  out.set_request_id(req.request_id());
  switch (req.command_case()) {
    case business::Request::kCommunity:
      ExecuteCommunity(who.character(), who.connection(), req.community(),
                       *out.mutable_community());
      break;
    case business::Request::kMarket:
      *out.mutable_market() = ExecuteMarket(who.character(), req.market());
      break;
    case business::Request::kSeason:
      if (req.season().command() == season::SeasonRequest::CLAIM_MAIL) {
        out.set_code(business::Reply::REJECTED);
        return out;
      }
      *out.mutable_season() = SeasonPlatform(req.season(), who.character());
      break;
    default:
      out.set_code(business::Reply::REJECTED);
      return out;
  }
  out.set_code(business::Reply::DONE);
  return out;
}

}  // namespace

PublicPlatform::PublicPlatform(NetLimits limits) {
  for (auto& queue : m_queues) queue = std::make_unique<BusinessQueue>(limits);
}

grpc::Status PublicPlatform::Public(grpc::ServerContext* context,
                                    const session::PublicCall* input,
                                    business::Reply* out) {
  out->set_request_id(input->request().request_id());
  if (!input->session_epoch() || !input->identity().account() ||
      !input->identity().character() ||
      input->identity().connection().size() != 32 ||
      !input->request().request_id()) {
    out->set_code(business::Reply::REJECTED);
    return grpc::Status::OK;
  }
  auto done = std::make_shared<std::promise<business::Reply>>();
  auto future = done->get_future();
  auto& queue =
      m_queues[static_cast<std::size_t>(ServiceFor(input->request()))];
  const auto deadline = Deadline(*context);
  if (!queue->submit(input->ByteSizeLong() + 256,
                     [input = *input, done, deadline](bool start) {
                       business::Reply result;
                       result.set_request_id(input.request().request_id());
                       result.set_code(business::Reply::BUSY);
                       if (start && Clock::now() < deadline) {
                         try {
                           result = Dispatch(input);
                         } catch (const std::exception&) {
                           result.set_code(business::Reply::UNKNOWN);
                         }
                       }
                       done->set_value(std::move(result));
                     })) {
    out->set_code(business::Reply::BUSY);
  } else if (future.wait_until(deadline) == std::future_status::ready) {
    *out = future.get();
  }
  return grpc::Status::OK;
}

grpc::Status PublicPlatform::DisconnectChannel(grpc::ServerContext*,
                                               const session::Entry* entry,
                                               session::Outcome* out) {
  if (!entry->character() || entry->connection().size() != 32)
    return {grpc::StatusCode::INVALID_ARGUMENT, "invalid channel subscription"};
  const bool accepted =
      m_queues[static_cast<std::size_t>(PublicService::Chat)]->submit(
          sizeof(session::Entry) + 32,
          [who = entry->character(),
           connection = entry->connection()](bool start) {
            if (!start) return;
            try {
              DisconnectCommunity(who, connection);
            } catch (
                const std::exception&) { /* 数据库恢复后过期订阅由租期回收。 */
            }
          });
  out->set_code(accepted ? session::Outcome::READY : session::Outcome::RETRY);
  return grpc::Status::OK;
}

PublicPlayer::PublicPlayer(GameWorker& worker, std::string instance,
                           bool assets_enabled)
    : m_worker(worker),
      m_instance(std::move(instance)),
      m_assetsEnabled(assets_enabled) {}

grpc::Status PublicPlayer::select(grpc::ServerContext* context,
                                  const session::Entry& entry,
                                  session::Outcome& out) {
  auto value = std::make_shared<session::Outcome>();
  auto task = [who = Identity(entry), value, assets = m_assetsEnabled,
               instance = m_instance]() mutable {
    who.m_playerInstance = instance;
    const auto epoch = SelectPlayer(who);
    if (epoch && assets &&
        !ActivateAssetOwner(who.m_account, who.m_character, epoch, instance)) {
      value->set_code(session::Outcome::RETRY);
      return;
    }
    value->set_code(epoch ? session::Outcome::READY
                          : session::Outcome::REJECTED);
    value->mutable_route()->set_session_epoch(epoch);
  };
  const auto code =
      m_worker.runPlayerJob(entry.character(), std::move(task),
                            entry.ByteSizeLong() + 256, Deadline(*context));
  if (code == AdmissionCode::Ready) out = *value;
  if (code == AdmissionCode::Retry) out.set_code(session::Outcome::RETRY);
  return grpc::Status::OK;
}

grpc::Status PublicPlayer::authorize(grpc::ServerContext* context,
                                     const session::PublicCall& input,
                                     session::Outcome& out,
                                     business::Reply* claim) {
  auto value = std::make_shared<business::Reply>();
  auto job = [who = Identity(input.identity()), epoch = input.session_epoch(),
              command = input.request().season(), value, instance = m_instance,
              assets = m_assetsEnabled, claiming = claim != nullptr]() mutable {
    who.m_playerInstance = instance;
    value->set_code(business::Reply::REJECTED);
    const Id current_epoch = epoch ? CurrentPlayerEpoch(who, epoch) : 0;
    if (!current_epoch) return;
    if (claiming) {
      if (command.command() != season::SeasonRequest::CLAIM_MAIL || !assets)
        return;
      const auto owner = ActivateAssetOwner(who.m_account, who.m_character,
                                            current_epoch, instance);
      if (!owner) return;
      *value->mutable_season() =
          SeasonClaim(command, who.m_account, who.m_character, current_epoch,
                      instance, owner);
    }
    value->set_code(business::Reply::DONE);
  };
  const auto code =
      m_worker.runPlayerJob(input.identity().character(), std::move(job),
                            input.ByteSizeLong() + 256, Deadline(*context));
  if (code == AdmissionCode::Ready) {
    out.set_code(value->code() == business::Reply::DONE
                     ? session::Outcome::READY
                     : session::Outcome::REJECTED);
    if (claim) *claim = *value;
  } else if (code == AdmissionCode::Retry) {
    out.set_code(session::Outcome::RETRY);
    if (claim) claim->set_code(business::Reply::BUSY);
  }
  if (claim) claim->set_request_id(input.request().request_id());
  return grpc::Status::OK;
}
}  // namespace pop
