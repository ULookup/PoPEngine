// 院落徒步的最小发布状态与可信会话事件，单位为米、度、毫秒。
#pragma once

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string_view>

#include "engine/core/types.h"

namespace pop {

namespace wire {
class VehiclePose;
}

// 仅显式装配的开发现场启用，不改变原样例的消息或规则。
inline bool FootEnabled() {
  static const bool enabled = [] {
    const auto* value = std::getenv("GODOGS_FOOT_V1");
    return value && std::string_view(value) == "1";
  }();
  return enabled;
}

// 只允许网关从实际认证、连接及基线事件构造，不能作为客户端输入。
enum class Presence : unsigned {
  Query,       // 认证后查询本人位置及离场结果。
  Lost,        // 原连接失效，取消所有持续控制。
  Resume,      // 本人已装基线，在当前步解除保护。
  Expire,      // 首次截止已到，场景保存位置。
  Leave,       // 玩家正式离开。
  Remove,      // 已持久化，再清理实体及可见集。
  Mining,      // 当前角色可靠作业请求。
  Transfer,    // 开发服触发单车与乘员的共同交接。
  Skill        // 已认证玩家的技能起手、反制或完成，仅在内部 RPC 标记。
};

// 从兼容客户端的操作号识别实时技能。快照、查单和通用取消仍按原作业处理。
inline constexpr bool IsSkillOp(int op) {
  return op == 30 || op == 31 || (op >= 40 && op <= 45) || op == 50 || op == 51;
}

// 这两种内部事件共用既有请求和回执编码，不能被误送到角色生命周期处理。
inline constexpr bool IsGameplayEvent(Presence event) {
  return event == Presence::Mining || event == Presence::Skill;
}

// 随权威位姿一起发布。对其他观察者省略断线截止。
struct FootState {
  float m_yaw = 0;               // 身体方向，0 度为世界 +Z。
  float m_pitch = 0;             // 观察俯仰角。
  unsigned m_flags = 0;          // 走、跑、蹲、空中、移动。
  unsigned m_control = 0;        // 0 正常，1 留场，2 保护，4 离场准备。
  std::int64_t m_deadline = 0;   // 本次中断的绝对截止，Unix 毫秒。
  Id m_target = 0;               // 正在操作或刚完成的台面目标。
  unsigned m_progress = 0;       // 当前动作进度，毫秒。
  unsigned m_interaction = 0;    // 0 无，1 执行中，2 完成，3 中断。
  unsigned m_mapVersion = 1;     // 对应的碰撞和高程资源。
  unsigned m_seat = 0;           // 0 徒步，1 至 4 按车辆座位表。
  std::shared_ptr<const wire::VehiclePose> m_vehicle{};  // 同一步共享的快照。

  // 同步内容未变时沿用已发布的观察帧。
  bool operator==(const FootState&) const = default;
};

}  // namespace pop
