// 在受信业务线程投递绑定，Scene 只执行本地 Tick，回执确认后返回已发布的水位。
#include <chrono>
#include <future>
#include <utility>

#include "services/admission/admission.h"
#include "services/admission/store.h"
#include "services/game_worker.h"
#include "storage/world_query.h"
#include "tools/cluster/activation_guard.h"
#include "tools/cluster/world_store.h"

namespace pop {

AdmissionOutcome AttachScene(GameWorker& worker, const std::string& instance,
                             const AdmissionRequest& request,
                             const AdmissionRoute& route) {
  if (!ValidAdmission(request) || !route.m_binding.valid() ||
      route.m_binding.m_entity != request.m_character ||
      route.m_binding.m_generation != 1) {
    return {AdmissionCode::Rejected, "invalid_scene_binding"};
  }
  if (!route.m_ownerEpoch || route.m_instance != instance) {
    return {AdmissionCode::Retry, "scene_owner_changed"};
  }
  auto guard = LockAvatarBinding(request.m_character);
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
      {std::to_string(request.m_character), std::to_string(request.m_account),
       std::to_string(request.m_space), std::to_string(request.m_request),
       request.m_connection, std::to_string(route.m_binding.m_sessionEpoch),
       instance, std::to_string(route.m_ownerEpoch)});
  if (valid != "1") return {AdmissionCode::Retry, "scene_seat_changed"};
  BindEntity binding{.m_binding = route.m_binding,
                     .m_reply = {},
                     .m_ownerEpoch = route.m_ownerEpoch,
                     .m_spawn = route.m_spawn};
  auto done = binding.m_reply.get_future();
  if (worker.bindEntity(request.m_space, std::move(binding)) !=
      Admission::Accepted) {
    return {AdmissionCode::Retry, "scene_not_accepting"};
  }
  if (done.wait_for(std::chrono::seconds(2)) != std::future_status::ready) {
    return {AdmissionCode::Unknown, "query_scene_binding"};
  }
  const auto applied = done.get();
  if (applied == RequestStatus::UnknownEntity ||
      applied == RequestStatus::StaleBinding) {
    return {AdmissionCode::Rejected, "scene_binding_refused"};
  }
  if (applied != RequestStatus::Completed) {
    return {AdmissionCode::Retry, "scene_not_accepting"};
  }
  const auto snapshot = worker.snapshot(request.m_space, route.m_ownerEpoch);
  if (!snapshot) return {AdmissionCode::Retry, "scene_owner_changed"};
  auto result = route;
  result.m_tick = snapshot->m_tick;
  result.m_durableEffects = snapshot->m_durableEffects;
  return {AdmissionCode::Ready, {}, result};
}

}  // namespace pop
