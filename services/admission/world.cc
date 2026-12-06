// Control 在世界分片短事务中复核任期和实际承载，只为同一角色预留一个席位。
#include <exception>
#include <string_view>

#include "services/admission/admission.h"
#include "services/admission/store.h"
#include "storage/world_query.h"
#include "tools/cluster/world_store.h"

namespace pop {
namespace {

// 绑定原始请求、会话和承载代次，读取可按同一身份重试的持久进度。
AdmissionOutcome SeatStep(std::string_view op, const std::string& holder,
                          const AdmissionRequest& request,
                          const AdmissionRoute& route, Id candidate_revision) {
  if (!ValidAdmission(request) || !route.m_binding.valid() ||
      route.m_binding.m_entity != request.m_character ||
      route.m_binding.m_generation != 1 || holder.empty()) {
    return {AdmissionCode::Rejected, "invalid_reservation"};
  }
  if (!candidate_revision) return {AdmissionCode::Retry, "control_fenced"};
  try {
    auto db = OpenWorldConnection();
    const auto candidate = std::to_string(candidate_revision);
    const auto term = ExecuteWorldScalar(
        *db,
        "SELECT COALESCE((SELECT control_term FROM control_guard WHERE "
        "shard_id=1 AND holder_instance_id=? AND candidate_revision=? "
        "AND expires_at>SYSDATE(6)),0)",
        {holder, candidate});
    if (term == "0") return {AdmissionCode::Retry, "control_fenced"};
    const auto value = YAML::Load(ExecuteWorldScalar(
        *db, "CALL pop_world_admission_v2(?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
        {op, holder, std::to_string(request.m_account),
         std::to_string(request.m_character), std::to_string(request.m_space),
         std::to_string(request.m_request), request.m_connection,
         std::to_string(route.m_binding.m_sessionEpoch), route.m_instance,
         std::to_string(route.m_ownerEpoch), std::to_string(route.m_tick),
         candidate, term, std::to_string(request.m_match)}));
    auto result = ReadAdmissionResult(value);
    if (result.m_code == AdmissionCode::Ready) {
      result.m_route = route;
      result.m_route.m_instance = value["instance"].as<std::string>();
      result.m_route.m_ownerEpoch = value["owner"].as<Id>();
      result.m_route.m_spawn = {.m_x = value["x"].as<float>(),
                                .m_y = value["y"].as<float>(),
                                .m_z = value["z"].as<float>()};
      result.m_route.m_tick = value["tick"].as<Tick>();
    }
    return result;
  } catch (const std::exception&) {
    return {AdmissionCode::Unknown, "query_original_reservation"};
  }
}

}  // namespace

AdmissionOutcome ReserveSeat(const std::string& holder,
                             const AdmissionRequest& request,
                             const AdmissionRoute& route,
                             Id candidate_revision) {
  return SeatStep("reserve", holder, request, route, candidate_revision);
}

AdmissionOutcome FinishSeat(const std::string& holder,
                            const AdmissionRequest& request,
                            const AdmissionRoute& route, bool cancel,
                            Id candidate_revision) {
  return SeatStep(cancel ? "cancel" : "finish", holder, request, route,
                  candidate_revision);
}

}  // namespace pop
