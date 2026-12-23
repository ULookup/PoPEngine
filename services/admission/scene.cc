// 在受信业务线程投递绑定，Scene 只执行本地 Tick，回执确认后返回已发布的水位。
#include <chrono>
#include <future>
#include <utility>

#include "engine/session/character_store.h"
#include "services/admission/admission.h"
#include "services/admission/store.h"
#include "services/game_worker.h"
#include "tools/cluster/activation_guard.h"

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
  BindEntity binding{.m_binding = route.m_binding,
                     .m_reply = {},
                     .m_ownerEpoch = route.m_ownerEpoch,
                     .m_spawn = route.m_spawn};
  // 重绑沿用在场姿态。此调用只占用 Attach 业务线程，角色锁覆盖校验和投递。
  auto* stance =
      FootEnabled() && !request.m_reconnect ? &binding.m_stance : nullptr;
  if (!PlatformVerifySeat(request, route, stance))
    return {AdmissionCode::Retry, "scene_seat_changed"};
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
