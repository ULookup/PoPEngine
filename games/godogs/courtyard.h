// 院落地图 v1 的徒步与工作台规则。仅在 Scene 所属的有序执行域运行。
// 本地预测采用同一套米制坐标，客户端不能提交结果坐标或交互耗时。
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numbers>
#include <span>
#include <stdexcept>
#include <type_traits>

#include "engine/runtime/mailbox.h"
#include "engine/scene/combat_action.h"
#include "engine/spatial/spatial_map.h"
#include "godogs/foot_state.h"
#include "realtime.pb.h"

namespace pop::yard {

constexpr float STEP = TICK_STEP.count() / 1000.0f;
constexpr float DEG = std::numbers::pi_v<float> / 180;
constexpr float RADIUS = .30f;
constexpr unsigned DURATION = 1500;  // 操作台耗时，毫秒。

// 不向观察者发送的当前输入和空中运动状态，随绑定重建。
struct Motion {
  float m_view = 0;             // 最近一次观察方向。
  float m_velocity = 0;         // 垂直速度，米/秒。
  bool m_jump = false;          // 按住同一次跳跃不连续起跳。
  Id m_request = 0;             // 本次绑定中的动作水位。
  Id m_command = 0;             // 上次动作类型。
  Id m_target = 0;              // 上次动作目标。
  Id m_permission = 0;          // 已受理座位请求中的许可版本。
  CombatReceipt m_receipt{};    // 幂等重试返回原步结果。

  // 角色运动和重试缓存相同才可复用读帧。
  bool operator==(const Motion& other) const {
    return m_view == other.m_view && m_velocity == other.m_velocity &&
           m_jump == other.m_jump && m_request == other.m_request &&
           m_command == other.m_command && m_target == other.m_target &&
           m_permission == other.m_permission &&
           m_receipt.m_result == other.m_receipt.m_result &&
           m_receipt.m_tick == other.m_receipt.m_tick;
  }
};

// 只有当前资源版本、有限方向和受支持按键可以进入 Tick。
inline bool Decode(std::span<const std::byte> data, wire::FootInput& in,
                   Id version = 1) {
  return in.ParseFromArray(data.data(), data.size()) &&
         in.map_version() == version && in.flags() < (version == 2 ? 32u : 16u) &&
         std::abs(in.throttle()) <= 1 && std::abs(in.steer()) <= 1 &&
         in.brake() >= 0 && in.brake() <= 1 &&
         std::abs(in.x()) <= 1.001f && std::abs(in.z()) <= 1.001f &&
         std::isfinite(in.yaw()) && std::abs(in.pitch()) <= 90;
}

// 四级台阶的最后一级与地面齐平。
inline float Ramp(float z) {
  if (z < 2 || z >= 8.5f) return 0;
  if (z < 5) return (z - 2) * (.8f / 3);
  if (z < 7) return .8f;
  return z < 7.5f ? .6f : z < 8 ? .4f : .2f;
}

// 坡台以脚底中心采样。
inline float Ground(float x, float z) {
  return x >= 10 && x <= 14 ? Ramp(z) : 0;
}

// 检测胶囊水平投影与矩形边界的最近距离。
inline bool Touch(float x, float z, float left, float right, float low,
                  float high) {
  return std::hypot(x - std::clamp(x, left, right),
                    z - std::clamp(z, low, high)) < RADIUS - .00001f;
}

// 角色阻挡、坡台侧壁和净空共同决定本步可达性。保护只属于重连中的本人。
template <class Actors>
bool Allowed(const Actors& actors, Id id, Position p,
             float diameter = 2 * RADIUS) {
  const auto [x, y, z] = p;
  if (x < RADIUS || x > 16 - RADIUS || z < RADIUS || z > 12 - RADIUS ||
      Touch(x,z,6,8,4,8) || Touch(x,z,6,7.3f,9.4f,9.8f) ||
      Touch(x,z,8.7f,10,9.4f,9.8f) || Touch(x,z,2,4,9,10))
    return false;
  if ((x < 10 || x > 14) && x > 9.7f && x < 14.3f &&
      Ramp(z) > .25f && y < Ramp(z))
    return false;
  if (y > .5501f && Touch(x,z,7.3f,8.7f,9.4f,9.8f))
    return false;
  for (const auto& [other, actor] : actors) {
    if (id == other || actor.m_foot.m_control >= 2) continue;
    const auto& at = actor.m_position;
    if (std::hypot(x - at.m_x, z - at.m_z) < diameter - .00001f)
      return false;
  }
  return true;
}

// 保护结束前找最近的同侧合法站位，预先排除被他人占用的原坐标。
template <class Actors>
Position Standing(const Actors& actors, Id id, Position from,
                  float diameter = 2 * RADIUS) {
  from.m_y = Ground(from.m_x, from.m_z);
  if (Allowed(actors, id, from, diameter)) return from;
  for (int ring = 1; ring <= 12; ++ring) {
    for (int i = 0; i < 16; ++i) {
      const float x = from.m_x + .16f * ring * std::sin(i * 22.5f * DEG);
      const float z = from.m_z + .16f * ring * std::cos(i * 22.5f * DEG);
      const Position at{x, Ground(x, z), z};
      if (Allowed(actors, id, at, diameter) && std::abs(at.m_y - from.m_y) <= .25f)
        return at;
    }
  }
  throw std::runtime_error("no nearby standing room");
}

// 工作台的目标身份与动作分开，后续可用场景定义替换。
inline bool Reach(Position p, Id target, float angle, float& facing) {
  if (target != 100 && target != 101) return false;
  const float dx = (target == 100 ? 2.5f : 3.5f) - p.m_x;
  const float dz = 9 - p.m_z;
  const auto distance = std::hypot(dx, dz);
  // 两个操作面朝院内。桌面背板和桌体自身阻挡穿透交互。
  if (p.m_z > 9.001f || distance > 2.2f) return false;
  facing = std::atan2(dx, dz) / DEG;
  return std::abs(std::remainder(facing - angle, 360.0f)) <= 65.01f;
}

// 唯一的中断入口，保留目标以便玩家区分完成和取消。
inline void Cancel(FootState& state) {
  if (state.m_interaction == 1) state.m_interaction = 3;
}

// 逐步处理水平移动、跳落与进行中的限时动作。Lua 仍提供慢跑的步长上限。
template <class Actor, class Actors, class Terrain = std::nullptr_t>
void Advance(Actor& a, const Actors& actors, const ControlInput* input,
             float jog_step, Terrain terrain = nullptr, bool carrying = false,
             float cap = 99.f, bool allow_sprint = true, bool can_jump = true) {
  auto& f = a.m_foot;
  if (f.m_control) return;
  auto& m = a.m_motion;
  auto& p = a.m_position;
  wire::FootInput in;
  const auto height = [&](float x, float z) {
    if constexpr (std::is_same_v<Terrain, std::nullptr_t>) return Ground(x, z);
    else return terrain->ground(z);
  };
  if (input && Decode(input->m_state, in, f.m_mapVersion)) {
    m.m_view = std::remainder(in.yaw(), 360.0f);
    f.m_pitch = in.pitch();
    a.m_inputSeq = input->m_seq;
  } else {
    in.set_flags(f.m_flags & 5);
  }
  if (!allow_sprint) in.set_flags(in.flags() & ~2u);
  if (!can_jump) in.set_flags(in.flags() & ~8u);
  if (carrying) in.set_flags(1);  // 双手抱箱只能步行。
  const auto x = in.x();
  const auto z = in.z();
  const float n = std::hypot(x,z);
  const bool sprintHeld = (in.flags() & 2) != 0;
  const bool crouch = !sprintHeld && !(f.m_flags & 8) && (in.flags() & 4);
  const bool sprint = sprintHeld && n > .001f;
  const bool walk = !crouch && !sprint && (in.flags() & 1);
  const float speed = crouch ? 1.15f : sprint ? 5.5f :
                      walk ? 1.75f : jog_step / STEP;
  const bool jump = in.flags() & 8;
  if (jump && !m.m_jump && !(f.m_flags & 8) && !crouch)
    m.m_velocity = 4.8f;
  m.m_jump = jump;
  const auto origin = p;
  bool airborne = (f.m_flags & 8) || m.m_velocity > 0;
  if (airborne) {
    p.m_y += m.m_velocity * STEP - 6 * STEP * STEP;
    m.m_velocity -= 12 * STEP;
    if (std::is_same_v<Terrain, std::nullptr_t> &&
        p.m_y > .55f && Touch(p.m_x,p.m_z,7.3f,8.7f,9.4f,9.8f)) {
      p.m_y = .55f;
      m.m_velocity = std::min(0.0f, m.m_velocity);
    }
  }
  if (n > .001f) {
    const float scale = std::min(speed, cap) * STEP / std::max(1.0f, n);
    auto move = [&](float dx, float dz) {
      Position next{p.m_x + dx, p.m_y, p.m_z + dz};
      const float floor = height(next.m_x, next.m_z);
      if (!airborne && std::abs(floor - p.m_y) > .25f) return false;
      if (airborne && floor > p.m_y + .25f) return false;
      if constexpr (std::is_same_v<Terrain, std::nullptr_t>) {
        if (!Allowed(actors, a.m_binding.m_entity, next)) return false;
      } else if (!terrain->allowed(actors, a.m_binding.m_entity, next)) {
        return false;
      }
      p = next;
      return true;
    };
    if (!move(x * scale, z * scale)) {
      move(x * scale, 0);
      move(0, z * scale);
    }
    f.m_yaw = std::atan2(x,z) / DEG;
  }
  const float ground = height(p.m_x, p.m_z);
  if (!airborne || p.m_y <= ground + .0001f) {
    p.m_y = ground;
    m.m_velocity = 0;
    airborne = false;
  }
  f.m_flags = (crouch ? 4 : sprint ? 2 : walk ? 1 : 0) |
              (airborne ? 8 : 0) |
              ((p.m_x != origin.m_x || p.m_z != origin.m_z) ? 16 : 0);
  if (f.m_interaction == 1) {
    float facing = 0;
    if (n > .001f || airborne || !Reach(p, f.m_target, m.m_view, facing)) {
      Cancel(f);
    } else {
      f.m_yaw = facing;
      f.m_progress += TICK_STEP.count();
      if (f.m_progress >= DURATION) f.m_interaction = 2;
    }
  }
}

// 开始与取消均用可靠通道。一次动作幂等，最终完成由后续 Tick 决定。
template <class Actor>
CombatReceipt Action(Actor& a, const CombatAction& action, Tick tick,
                     TimePoint now) {
  auto& m = a.m_motion;
  auto& f = a.m_foot;
  if (action.m_requestId == m.m_request && m.m_target == action.m_target &&
      action.m_actionId == m.m_command && action.m_targetGeneration == 1)
    return m.m_receipt;
  if (action.m_requestId <= m.m_request || f.m_control)
    return {InputResult::Stale, tick};
  if (action.m_validUntil <= now) return {InputResult::Expired, tick};
  m.m_request = action.m_requestId;
  m.m_target = action.m_target;
  m.m_command = action.m_actionId;
  m.m_receipt = {InputResult::Invalid, tick};
  if (action.m_targetGeneration != 1) return m.m_receipt;
  if (action.m_actionId == 1002 && f.m_interaction == 1 &&
      action.m_target == f.m_target) {
    Cancel(f);
  } else if (action.m_actionId == 1001 && f.m_interaction != 1 &&
             !(f.m_flags & (8 | 16))) {
    const float view = std::hypot(action.m_aimX, action.m_aimZ) > .001f
        ? std::atan2(action.m_aimX, action.m_aimZ) / DEG : m.m_view;
    float facing = 0;
    if (!Reach(a.m_position, action.m_target, view, facing)) return m.m_receipt;
    m.m_view = view;
    f.m_yaw = facing;
    f.m_target = action.m_target;
    f.m_progress = 0;
    f.m_interaction = 1;
  } else {
    return m.m_receipt;
  }
  a.m_actionId = action.m_actionId;
  return m.m_receipt = {InputResult::Applied, tick};
}

}  // namespace pop::yard
