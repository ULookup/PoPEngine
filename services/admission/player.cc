// 在角色分片锁定单个角色的会话水位，跨进程步骤携带原请求身份并可恢复。
#include <exception>
#include <stdexcept>

#include "engine/session/character_store.h"
#include "services/admission/admission.h"
#include "services/admission/store.h"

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
    return PlatformPlayerStep(EntryPhase::Cancel, request, seat.m_reason)
        .m_outcome;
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
    return PlatformPlayerStep(EntryPhase::Cancel, request, placed.m_reason)
        .m_outcome;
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
  const auto done = PlatformPlayerStep(EntryPhase::Finish, request).m_outcome;
  return done.m_code == AdmissionCode::Ready ? occupied : done;
}

}  // namespace

AdmissionOutcome EnterPlayer(const AdmissionRequest& request,
                             const AdmissionCall& reserve,
                             const AdmissionCall& attach,
                             const AdmissionCall& finish,
                             const AdmissionCall& cancel) {
  if (!ValidAdmission(request)) {
    return {AdmissionCode::Rejected, "invalid_admission"};
  }
  try {
    auto step = PlatformPlayerStep(EntryPhase::Begin, request);
    if (step.m_previous) {
      const auto prior = Drive(*step.m_previous, step.m_epoch, reserve, attach,
                               finish, cancel);
      if (prior.m_code == AdmissionCode::Unknown ||
          prior.m_code == AdmissionCode::Retry) {
        return {AdmissionCode::Retry, "previous_admission_pending"};
      }
      step = PlatformPlayerStep(EntryPhase::Begin, request);
      if (step.m_previous) {
        return {AdmissionCode::Retry, "previous_admission_pending"};
      }
    }
    const auto& started = step.m_outcome;
    if (started.m_code != AdmissionCode::Ready) return started;
    return Drive(request, step.m_epoch, reserve, attach, finish, cancel);
  } catch (const std::exception&) {
    return {AdmissionCode::Unknown, "query_original_admission"};
  }
}

}  // namespace pop
