// 在角色分片锁定单个角色的会话水位，跨进程步骤携带原请求身份并可恢复。
#include <exception>
#include <stdexcept>
#include <string_view>

#include "services/admission/admission.h"
#include "services/admission/store.h"
#include "storage/session_mysql.h"
#include "storage/tables/account_character.h"
#include "storage/world_query.h"

namespace pop {

bool ValidAdmission(const AdmissionRequest& request) {
  return !(request.m_reconnect && request.m_match) &&
         request.m_account && request.m_character && request.m_space &&
         request.m_request && request.m_connection.size() == 32 &&
         request.m_connection.find_first_not_of("0123456789abcdef") ==
             std::string::npos;
}

AdmissionOutcome ReadAdmissionResult(const YAML::Node& value) {
  const auto code = value["code"].as<std::string>();
  const auto reason = value["reason"].as<std::string>();
  if (code == "ready") return {AdmissionCode::Ready, reason};
  if (code == "rejected") return {AdmissionCode::Rejected, reason};
  if (code == "retry") return {AdmissionCode::Retry, reason};
  throw std::runtime_error("invalid admission store reply");
}

namespace {

// 每次调用独占短事务连接，等待 Control 或 Scene 前释放数据库连接和行锁。
YAML::Node PlayerStep(std::string_view op, const AdmissionRequest& request,
                      std::string_view reason = {}) {
  auto db = OpenSessionMysql("POP_PLAYER_MYSQL_");
  return YAML::Load(ExecuteWorldScalar(
      *db, "CALL pop_player_entry_v3(?,?,?,?,?,?,?,?,?,?)",
      {op, std::to_string(request.m_account),
       std::to_string(request.m_character), std::to_string(request.m_space),
       std::to_string(request.m_request), request.m_connection,
       request.m_reconnect ? "1" : "0", reason, std::to_string(request.m_match),
       request.m_playerInstance}));
}

// 对角色分片已受理的单个原请求运行到终态或可重试边界。各子步骤均幂等。
AdmissionOutcome Drive(const AdmissionRequest& request, Id epoch,
                       const AdmissionCall& reserve,
                       const AdmissionCall& attach, const AdmissionCall& finish,
                       const AdmissionCall& cancel) {
  AdmissionRoute identity{.m_binding = {.m_entity = request.m_character,
                                        .m_generation = 1,
                                        .m_sessionEpoch = epoch}};
  auto seat = reserve(request, identity);
  if (seat.m_code == AdmissionCode::Rejected) {
    return ReadAdmissionResult(PlayerStep("cancel", request, seat.m_reason));
  }
  if (seat.m_code != AdmissionCode::Ready) return seat;
  if (seat.m_route.m_binding != identity.m_binding ||
      !seat.m_route.m_ownerEpoch || seat.m_route.m_instance.empty()) {
    return {AdmissionCode::Unknown, "invalid_reservation_result"};
  }

  auto placed = attach(request, seat.m_route);
  if (placed.m_code == AdmissionCode::Rejected) {
    const auto released = cancel(request, seat.m_route);
    if (released.m_code != AdmissionCode::Ready) return released;
    return ReadAdmissionResult(PlayerStep("cancel", request, placed.m_reason));
  }
  if (placed.m_code != AdmissionCode::Ready) return placed;
  if (placed.m_route.m_binding != identity.m_binding ||
      placed.m_route.m_instance != seat.m_route.m_instance ||
      placed.m_route.m_ownerEpoch != seat.m_route.m_ownerEpoch ||
      !placed.m_route.m_tick) {
    return {AdmissionCode::Unknown, "invalid_attach_result"};
  }

  auto occupied = finish(request, placed.m_route);
  if (occupied.m_code != AdmissionCode::Ready) return occupied;
  occupied.m_route.m_durableEffects = placed.m_route.m_durableEffects;
  const auto done = ReadAdmissionResult(PlayerStep("finish", request));
  return done.m_code == AdmissionCode::Ready ? occupied : done;
}

}  // namespace

Id SelectPlayer(const AdmissionRequest& request) {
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

Id CurrentPlayerEpoch(const AdmissionRequest& request, Id epoch) {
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

AdmissionOutcome EnterPlayer(const AdmissionRequest& request,
                             const AdmissionCall& reserve,
                             const AdmissionCall& attach,
                             const AdmissionCall& finish,
                             const AdmissionCall& cancel) {
  if (!ValidAdmission(request)) {
    return {AdmissionCode::Rejected, "invalid_admission"};
  }
  try {
    {
      auto account_db = OpenSessionMysql("POP_AUTH_MYSQL_");
      if (!AccountOwnsCharacter(*account_db, request.m_account,
                                request.m_character)) {
        return {AdmissionCode::Rejected, "character_forbidden"};
      }
    }
    auto step = PlayerStep("begin", request);
    if (step["code"].as<std::string>() == "resume") {
      auto previous = request;
      previous.m_request = step["previous_request"].as<Id>();
      previous.m_space = step["previous_space"].as<Id>();
      previous.m_match = step["previous_match"].as<Id>();
      previous.m_connection = step["previous_connection"].as<std::string>();
      previous.m_reconnect = step["previous_reconnect"].as<unsigned>() != 0;
      const auto prior = Drive(previous, step["epoch"].as<Id>(), reserve,
                               attach, finish, cancel);
      if (prior.m_code == AdmissionCode::Unknown ||
          prior.m_code == AdmissionCode::Retry) {
        return {AdmissionCode::Retry, "previous_admission_pending"};
      }
      step = PlayerStep("begin", request);
      if (step["code"].as<std::string>() == "resume") {
        return {AdmissionCode::Retry, "previous_admission_pending"};
      }
    }
    const auto started = ReadAdmissionResult(step);
    if (started.m_code != AdmissionCode::Ready) return started;
    return Drive(request, step["epoch"].as<Id>(), reserve, attach, finish,
                 cancel);
  } catch (const std::exception&) {
    return {AdmissionCode::Unknown, "query_original_admission"};
  }
}

}  // namespace pop
