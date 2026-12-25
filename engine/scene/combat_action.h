// 定义从已授权连接投递给 Scene 的离散战斗意图。时间使用 Worker 单调时钟。
#pragma once

#include "engine/core/types.h"

namespace pop {

// 发起者由可信路由填入，动作编号与可用目标由当前 Space 的游戏规则解释。
struct CombatAction {
  EntityBinding m_binding;  // 发起实体的生命周期和本次控制会话。
  Id m_ownerEpoch;          // 路由指向的 Space 承载代次。
  Id m_requestId;           // 实体生命周期内递增，重试沿用原号和参数。
  Id m_actionId;            // 游戏版本化规则包定义的动作标识。
  Id m_target;              // 显式目标实体标识，零表示无目标。
  Id m_targetGeneration;    // 防止已复用实体标识的目标受到旧动作影响。
  float m_aimX;             // 世界坐标系 X 方向分量。
  float m_aimZ;             // 世界坐标系 Z 方向分量。
  TimePoint m_validUntil;   // 到此刻仍未受理即过期。
  Tick m_commandTick = 0;   // 网络请求声明的目标模拟步。
  unsigned m_commandMs = 0; // 目标步内的毫秒偏移。
  TimePoint m_due{};        // 本次实际分配的移动截止点。
};

}  // namespace pop
