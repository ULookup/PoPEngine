// Platform 执行角色持久读写与控制授权。Worker 的后台执行器持有原请求并等待
// 完成队列通知，场景、角色分片和网络转发线程不访问数据库。
#include "engine/session/character_store.h"

#include <grpcpp/grpcpp.h>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "character_store.grpc.pb.h"
#include "engine/session/character_world.h"
#include "engine/session/platform_rpc.h"
#include "services/admission/store.h"
#include "services/assets/assets.h"
#include "services/season/season.h"
#include "storage/session_mysql.h"
#include "storage/tables/account_character.h"
#include "storage/world_query.h"

namespace pop {
namespace {

// 身份由受信的角色服务构造。重连和原单恢复不能丢失匹配预约。
session::CharacterIdentity Identify(const AdmissionRequest& request,
                                    Id epoch = 0) {
  session::CharacterIdentity result;
  auto* entry = result.mutable_entry();
  entry->set_account(request.m_account);
  entry->set_character(request.m_character);
  entry->set_request(request.m_request);
  entry->set_space(request.m_space);
  entry->set_connection(request.m_connection);
  entry->set_reconnect(request.m_reconnect);
  entry->set_match_id(request.m_match);
  result.set_worker(request.m_playerInstance);
  result.set_session_epoch(epoch);
  return result;
}

// 只使用本次认证通道提供的 Worker 身份和原始连接绑定。
AdmissionRequest Original(const session::Entry& entry,
                          const std::string& worker) {
  return {.m_account = entry.account(),
          .m_character = entry.character(),
          .m_space = entry.space(),
          .m_request = entry.request(),
          .m_connection = entry.connection(),
          .m_reconnect = entry.reconnect(),
          .m_match = entry.match_id(),
          .m_playerInstance = worker};
}

// 主写库分配选角代次前校验账号目录。
Id SelectStoredPlayer(const AdmissionRequest& request) {
  if (!request.m_account || !request.m_character || !request.m_request ||
      request.m_connection.size() != 32) {
    return 0;
  }
  {
    auto db = OpenSessionMysql("POP_AUTH_MYSQL_");
    if (!AccountOwnsCharacter(*db, request.m_account, request.m_character)) {
      return 0;
    }
  }
  auto db = OpenSessionMysql("POP_PLAYER_MYSQL_");
  return std::stoull(ExecuteWorldScalar(
      *db, "CALL pop_select_character(?,?,?,?,?)",
      {std::to_string(request.m_account), std::to_string(request.m_character),
       std::to_string(request.m_request), request.m_connection,
       request.m_playerInstance}));
}

// 核对会话、连接和当前角色写权所在实例。
Id StoredEpoch(const AdmissionRequest& request, Id epoch) {
  auto db = OpenSessionMysql("POP_PLAYER_MYSQL_");
  const auto current = ExecuteWorldScalar(
      *db,
      "SELECT IFNULL((SELECT p.session_epoch FROM player_character p JOIN "
      "player_owner_guard g "
      "ON g.character_id=p.character_id AND g.active AND g.owner_instance_id=? "
      "WHERE "
      "p.character_id=? AND p.account_id=? AND (EXISTS(SELECT 1 FROM "
      "player_entry_request e WHERE e.character_id=p.character_id AND "
      "e.session_epoch=p.session_epoch AND e.session_epoch=? AND "
      "e.connection_id=? AND e.state='ACTIVE') OR EXISTS(SELECT 1 FROM "
      "player_selected_binding s WHERE s.character_id=p.character_id AND "
      "s.selected_epoch=? AND s.connection_id=?))),0)",
      {request.m_playerInstance, std::to_string(request.m_character),
       std::to_string(request.m_account), std::to_string(epoch),
       request.m_connection, std::to_string(epoch), request.m_connection});
  return std::stoull(current);
}

// 仅在持久后台执行单步事务。预约和绑定期间不占用数据库连接或行锁。
void AdvanceEntry(const session::EntryChange& input,
                  session::EntryProgress& out) {
  const auto& source = input.identity();
  const auto request = Original(source.entry(), source.worker());
  if (!ValidAdmission(request) || source.worker().empty())
    throw std::invalid_argument("invalid player entry");
  std::string_view op;
  switch (input.phase()) {
    case session::EntryChange::BEGIN: {
      auto account_db = OpenSessionMysql("POP_AUTH_MYSQL_");
      if (!AccountOwnsCharacter(*account_db, request.m_account,
                                request.m_character)) {
        out.set_code(session::Outcome::REJECTED);
        out.set_reason("character_forbidden");
        return;
      }
      op = "begin";
      break;
    }
    case session::EntryChange::FINISH:
      op = "finish";
      break;
    case session::EntryChange::CANCEL:
      op = "cancel";
      break;
    default:
      throw std::invalid_argument("invalid admission step");
  }

  auto db = OpenSessionMysql("POP_PLAYER_MYSQL_");
  const auto row = YAML::Load(ExecuteWorldScalar(
      *db, "CALL pop_player_entry_v3(?,?,?,?,?,?,?,?,?,?)",
      {op, std::to_string(request.m_account),
       std::to_string(request.m_character), std::to_string(request.m_space),
       std::to_string(request.m_request), request.m_connection,
       request.m_reconnect ? "1" : "0", input.reason(),
       std::to_string(request.m_match), request.m_playerInstance}));
  out.set_session_epoch(row["epoch"].as<Id>());
  if (row["code"].as<std::string>() == "resume") {
    auto* previous = out.mutable_previous();
    previous->CopyFrom(source.entry());
    previous->set_request(row["previous_request"].as<Id>());
    previous->set_space(row["previous_space"].as<Id>());
    previous->set_match_id(row["previous_match"].as<Id>());
    previous->set_connection(row["previous_connection"].as<std::string>());
    previous->set_reconnect(row["previous_reconnect"].as<unsigned>() != 0);
    out.set_code(session::Outcome::RETRY);
    return;
  }
  const auto result = ReadAdmissionResult(row);
  out.set_reason(result.m_reason);
  switch (result.m_code) {
    case AdmissionCode::Ready:
      out.set_code(session::Outcome::READY);
      break;
    case AdmissionCode::Retry:
      out.set_code(session::Outcome::RETRY);
      break;
    case AdmissionCode::Rejected:
      out.set_code(session::Outcome::REJECTED);
      break;
    case AdmissionCode::Unknown:
      out.set_code(session::Outcome::UNKNOWN);
      break;
  }
}

// 绑定前从权威席位读取准入状态。异常重连永远不覆盖现有实体姿态。
void CheckSeat(const session::SeatQuery& input, session::SeatStatus& out) {
  const auto& in = input.seat().entry();
  const auto& route = input.seat().route();
  auto db = OpenWorldConnection();
  const auto valid = ExecuteWorldScalar(
      *db,
      "SELECT EXISTS(SELECT 1 FROM admission_seat s WHERE s.character_id=? "
      "AND s.account_id=? AND s.space_id=? AND s.request_id=? AND "
      "s.connection_id=? "
      "AND s.session_epoch=? AND s.worker_instance_id=? AND s.owner_epoch=? "
      "AND s.state IN ('RESERVED','ACTIVE') AND NOT EXISTS "
      "(SELECT 1 FROM avatar_transfer t WHERE "
      "t.active_character=s.character_id))",
      {std::to_string(in.character()), std::to_string(in.account()),
       std::to_string(in.space()), std::to_string(in.request()),
       in.connection(), std::to_string(route.session_epoch()), route.instance(),
       std::to_string(route.epoch())});
  if (valid != "1") return;
  if (input.restore_stance() && !in.reconnect()) {
    const auto saved = YAML::Load(ExecuteWorldScalar(
        *db,
        "SELECT (SELECT JSON_ARRAY(body_yaw,view_pitch,stance) "
        "FROM godogs_last_position WHERE character_id=? AND space_id=?)",
        {std::to_string(in.character()), std::to_string(in.space())}));
    if (saved.IsSequence()) {
      out.set_yaw(saved[0].as<float>());
      out.set_pitch(saved[1].as<float>());
      out.set_flags(saved[2].as<unsigned>() & 4);
    }
  }
  out.set_valid(true);
}

// 原角色领取凭据与会话绑定一起校验。复用原业务的授权消费与入账事务。
void ClaimAttachment(const session::MailClaim& input, business::Reply& out) {
  out.set_code(business::Reply::REJECTED);
  const auto& id = input.identity();
  if (!id.session_epoch() ||
      input.command().command() != season::SeasonRequest::CLAIM_MAIL)
    return;
  const auto who = Original(id.entry(), id.worker());
  const auto epoch = StoredEpoch(who, id.session_epoch());
  if (!epoch) return;
  const auto owner =
      ActivateAssetOwner(who.m_account, who.m_character, epoch, id.worker());
  if (!owner) return;
  *out.mutable_season() =
      SeasonClaim(input.command(), who.m_account, who.m_character, epoch,
                  id.worker(), owner);
  out.set_code(business::Reply::DONE);
}

// 显式映射管理命令，不依赖运行时 SpaceAction 的数值顺序。
constexpr std::pair<SpaceAction, session::AuthorityQuery::Action> ACTIONS[] = {
    {SpaceAction::Activate, session::AuthorityQuery::ACTIVATE},
    {SpaceAction::Freeze, session::AuthorityQuery::FREEZE},
    {SpaceAction::Resume, session::AuthorityQuery::RESUME},
    {SpaceAction::InspectArrival, session::AuthorityQuery::INSPECT_ARRIVAL},
    {SpaceAction::DepartAvatar, session::AuthorityQuery::DEPART_AVATAR},
    {SpaceAction::ArriveAvatar, session::AuthorityQuery::ARRIVE_AVATAR},
    {SpaceAction::FinishDeparture, session::AuthorityQuery::FINISH_DEPARTURE}};

// 已接管的地图逐页恢复失联席位。场景只能拿到当前页、同一会话的原截止。
void RecoverPresence(const session::AuthorityQuery& input,
                     std::vector<AvatarMember>& members) {
  if (members.empty() || !std::getenv("GODOGS_MINING")) return;
  std::string ids = "[";
  for (const auto& member : members) {
    const auto& b = member.m_binding;
    if (ids.size() > 1) ids += ",";
    ids += "[" + std::to_string(b.m_entity) + "," +
           std::to_string(b.m_sessionEpoch) + "]";
  }
  ids += "]";
  auto db = OpenWorldConnection();
  const auto rows = YAML::Load(ExecuteWorldScalar(
      *db, "CALL pop_world.godogs_takeover_presence(?,?,?,?)",
      {std::to_string(input.space()), input.instance(),
       std::to_string(input.owner_epoch()), ids}));
  if (!rows.IsSequence() || rows.size() > members.size())
    throw std::runtime_error("invalid disconnect projection");
  for (const auto& row : rows) {
    const auto who = row[0].as<Id>();
    const auto epoch = row[1].as<Id>();
    const auto until = row[2].as<std::int64_t>();
    const auto found = std::ranges::find_if(members, [&](const auto& member) {
      return member.m_binding.m_entity == who &&
             member.m_binding.m_sessionEpoch == epoch;
    });
    if (found == members.end() || until <= 0 || found->m_lostUntil)
      throw std::runtime_error("invalid disconnect identity");
    found->m_lostUntil = until;
  }
}

// 管理线程拿到显式授权后才能继续。如果查不到持久状态，拒绝本次命令。
void CheckAuthority(const session::AuthorityQuery& input,
                    session::AuthorityPage& out) {
  for (const auto& [action, code] : ACTIONS) {
    if (code != input.action()) continue;
    auto members = character_world::Read({.m_action = action,
                                          .m_space = input.space(),
                                          .m_instance = input.instance(),
                                          .m_epoch = input.owner_epoch(),
                                          .m_operation = input.operation(),
                                          .m_members = input.load_members(),
                                          .m_after = input.after()});
    if (action == SpaceAction::Activate && input.load_members() &&
        input.owner_epoch() > 1)
      RecoverPresence(input, members);
    for (const auto& member : members) {
      auto* row = out.add_members();
      row->set_lost_until_ms(member.m_lostUntil);
      row->set_character(member.m_binding.m_entity);
      row->set_session_epoch(member.m_binding.m_sessionEpoch);
      row->set_avatar_epoch(member.m_avatarEpoch);
      row->set_x(member.m_position.m_x);
      row->set_y(member.m_position.m_y);
      row->set_z(member.m_position.m_z);
      row->set_carry(member.m_carry);
    }
    out.set_allowed(true);
    return;
  }
  throw std::invalid_argument("unknown authority action");
}

// 只有 Platform 内部存储端点的执行线程访问数据库。未知结果不返回 SQL 细节。
template <class Work>
grpc::Status Store(grpc::ServerContext* ctx, Work work) {
  if (ctx->IsCancelled()) return grpc::Status::CANCELLED;
  try {
    work();
    return grpc::Status::OK;
  } catch (const std::exception&) {
    return {grpc::StatusCode::UNAVAILABLE, "character store result unknown"};
  }
}

// 所有授权均从主写库重新获取。写入超时由原业务身份恢复，不重发新订单。
class CharacterService final : public session::CharacterStore::Service {
 public:
  // 校验账号归属并持久选角。
  grpc::Status Select(grpc::ServerContext* context,
                      const session::CharacterIdentity* input,
                      session::CharacterEpoch* out) override {
    return Store(context, [&] {
      out->set_epoch(
          SelectStoredPlayer(Original(input->entry(), input->worker())));
    });
  }

  // 从选角或已入场连接复核当前会话。
  grpc::Status Current(grpc::ServerContext* context,
                       const session::CharacterIdentity* input,
                       session::CharacterEpoch* out) override {
    return Store(context, [&] {
      out->set_epoch(StoredEpoch(Original(input->entry(), input->worker()),
                                 input->session_epoch()));
    });
  }

  // 基于原角色代次和实例激活资产写权。
  grpc::Status Activate(grpc::ServerContext* context,
                        const session::CharacterIdentity* input,
                        session::CharacterEpoch* out) override {
    return Store(context, [&] {
      out->set_epoch(ActivateAssetOwner(
          input->entry().account(), input->entry().character(),
          input->session_epoch(), input->worker()));
    });
  }

  // 仅处理已分流的个人附件领取。
  grpc::Status Claim(grpc::ServerContext* context,
                     const session::MailClaim* input,
                     business::Reply* out) override {
    return Store(context, [&] { ClaimAttachment(*input, *out); });
  }

  // 入场的角色侧存储步骤。
  grpc::Status Advance(grpc::ServerContext* context,
                       const session::EntryChange* input,
                       session::EntryProgress* out) override {
    return Store(context, [&] { AdvanceEntry(*input, *out); });
  }

  // 场景侧安装实体前的席位复核。
  grpc::Status VerifySeat(grpc::ServerContext* context,
                          const session::SeatQuery* input,
                          session::SeatStatus* out) override {
    return Store(context, [&] { CheckSeat(*input, *out); });
  }

  // 场景管理命令的持久授权和成员分页。
  grpc::Status Authority(grpc::ServerContext* context,
                         const session::AuthorityQuery* input,
                         session::AuthorityPage* out) override {
    return Store(context, [&] { CheckAuthority(*input, *out); });
  }
};

}  // namespace

std::unique_ptr<grpc::Service> MakeCharacterStore() {
  return std::make_unique<CharacterService>();
}

Id SelectPlayer(const AdmissionRequest& request) {
  const auto input = Identify(request);
  auto stub = session::CharacterStore::NewStub(PlatformChannel());
  const auto result = AwaitPlatform<session::CharacterEpoch>(
      [&](auto* ctx, auto* cq) { return stub->AsyncSelect(ctx, input, cq); });
  return result.epoch();
}

Id CurrentPlayerEpoch(const AdmissionRequest& request, Id epoch) {
  const auto input = Identify(request, epoch);
  auto stub = session::CharacterStore::NewStub(PlatformChannel());
  const auto result = AwaitPlatform<session::CharacterEpoch>(
      [&](auto* ctx, auto* cq) { return stub->AsyncCurrent(ctx, input, cq); });
  return result.epoch();
}

Id PlatformActivateAssetOwner(Id account, Id character, Id session_epoch,
                              const std::string& instance) {
  session::CharacterIdentity input;
  input.mutable_entry()->set_account(account);
  input.mutable_entry()->set_character(character);
  input.set_worker(instance);
  input.set_session_epoch(session_epoch);
  auto stub = session::CharacterStore::NewStub(PlatformChannel());
  const auto result = AwaitPlatform<session::CharacterEpoch>(
      [&](auto* ctx, auto* cq) { return stub->AsyncActivate(ctx, input, cq); });
  return result.epoch();
}

business::Reply PlatformClaimMail(const AdmissionRequest& request, Id epoch,
                                  const season::SeasonRequest& command) {
  session::MailClaim input;
  *input.mutable_identity() = Identify(request, epoch);
  *input.mutable_command() = command;
  auto stub = session::CharacterStore::NewStub(PlatformChannel());
  return AwaitPlatform<business::Reply>(
      [&](auto* ctx, auto* cq) { return stub->AsyncClaim(ctx, input, cq); });
}

PlayerProgress PlatformPlayerStep(EntryPhase phase,
                                  const AdmissionRequest& request,
                                  const std::string& reason) {
  session::EntryChange input;
  *input.mutable_identity() = Identify(request);
  input.set_reason(reason);
  switch (phase) {
    case EntryPhase::Begin:
      input.set_phase(session::EntryChange::BEGIN);
      break;
    case EntryPhase::Finish:
      input.set_phase(session::EntryChange::FINISH);
      break;
    case EntryPhase::Cancel:
      input.set_phase(session::EntryChange::CANCEL);
      break;
  }
  auto stub = session::CharacterStore::NewStub(PlatformChannel());
  const auto reply = AwaitPlatform<session::EntryProgress>(
      [&](auto* ctx, auto* cq) { return stub->AsyncAdvance(ctx, input, cq); });
  PlayerProgress result;
  result.m_epoch = reply.session_epoch();
  result.m_outcome.m_reason = reply.reason();
  if (reply.has_previous())
    result.m_previous = Original(reply.previous(), request.m_playerInstance);
  switch (reply.code()) {
    case session::Outcome::READY:
      result.m_outcome.m_code = AdmissionCode::Ready;
      break;
    case session::Outcome::REJECTED:
      result.m_outcome.m_code = AdmissionCode::Rejected;
      break;
    case session::Outcome::RETRY:
      result.m_outcome.m_code = AdmissionCode::Retry;
      break;
    default:
      result.m_outcome.m_code = AdmissionCode::Unknown;
      break;
  }
  return result;
}

bool PlatformVerifySeat(const AdmissionRequest& request,
                        const AdmissionRoute& route, FootState* stance) {
  session::SeatQuery input;
  auto* seat = input.mutable_seat();
  *seat->mutable_entry() = Identify(request).entry();
  seat->mutable_route()->set_instance(route.m_instance);
  seat->mutable_route()->set_epoch(route.m_ownerEpoch);
  seat->mutable_route()->set_session_epoch(route.m_binding.m_sessionEpoch);
  input.set_restore_stance(stance != nullptr);
  auto stub = session::CharacterStore::NewStub(PlatformChannel());
  const auto result =
      AwaitPlatform<session::SeatStatus>([&](auto* ctx, auto* cq) {
        return stub->AsyncVerifySeat(ctx, input, cq);
      });
  if (!result.valid()) return false;
  if (stance) {
    stance->m_yaw = result.yaw();
    stance->m_pitch = result.pitch();
    stance->m_flags = result.flags() & 4;
  }
  return true;
}

std::vector<AvatarMember> PlatformAuthority(const AuthorityRead& query) {
  session::AuthorityQuery input;
  for (const auto& [action, code] : ACTIONS) {
    if (action == query.m_action) input.set_action(code);
  }
  if (input.action() == session::AuthorityQuery::INVALID)
    throw std::invalid_argument("unknown authority action");
  input.set_space(query.m_space);
  input.set_instance(query.m_instance);
  input.set_owner_epoch(query.m_epoch);
  input.set_operation(query.m_operation);
  input.set_load_members(query.m_members);
  input.set_after(query.m_after);
  auto stub = session::CharacterStore::NewStub(PlatformChannel());
  const auto result =
      AwaitPlatform<session::AuthorityPage>([&](auto* ctx, auto* cq) {
        return stub->AsyncAuthority(ctx, input, cq);
      });
  if (!result.allowed() ||
      static_cast<std::size_t>(result.members_size()) > AUTHORITY_PAGE_SIZE)
    throw std::runtime_error("authority not confirmed");
  std::vector<AvatarMember> members;
  members.reserve(result.members_size());
  for (const auto& row : result.members()) {
    AvatarMember member{
        .m_binding = {.m_entity = row.character(),
                      .m_generation = 1,
                      .m_sessionEpoch = row.session_epoch()},
        .m_position = {.m_x = row.x(), .m_y = row.y(), .m_z = row.z()},
        .m_avatarEpoch = row.avatar_epoch(),
        .m_carry = row.carry(),
        .m_lostUntil = row.lost_until_ms()};
    if (!member.m_binding.valid() || !member.m_avatarEpoch ||
        member.m_carry.size() > 4096)
      throw std::runtime_error("invalid recovery member");
    members.push_back(std::move(member));
  }
  return members;
}

}  // namespace pop
