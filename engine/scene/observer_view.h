// 定义 Scene 已提交的观察视图。网络线程在锁外按可信绑定读取不可变帧。
#pragma once

#include <memory>
#include <optional>
#include <vector>

#include "engine/core/types.h"
#include "godogs/foot_state.h"

namespace pop {

namespace wire {
class CombatEvent;
}

// 本阶段单次可见采样和每条观察连接都以实体为块限制工作量。
inline constexpr int MAX_OBSERVER_BLOCKS = 256;
// 流式接口以相同快照分多页发送可见集合，每个观察者设独立工作预算。
inline constexpr int MAX_STREAM_ENTITIES = 8192;

// 一个观察者在某个已发布 Tick 能看到的实体位姿，坐标以米计。
struct VisibleEntity {
  Id m_entity;      // 场内实体标识。
  Id m_generation;  // 区分复用同一标识的不同生命周期。
  float m_x;        // 右手系 X 坐标（米）。
  float m_y;        // 右手系高度（米）。
  float m_z;        // 右手系 Z 坐标（米）。
  double m_health = 0;    // 生效步所有战斗效果提交后的生命。
  double m_resource = 0;  // 本人可见的临时战斗资源。
  Id m_lastInputSeq = 0;  // 此位姿已处理的本人连续输入序号。
  bool m_near = false;    // 本人或进入该观察者近距精细同步半径。
  Id m_actionId = 0;      // 最近受理的游戏动作编号，供远景显示动作摘要。
  bool m_distant = false;       // 处于本场观察半径外侧的低频远景带。
  bool m_deathPending = false;  // 致死已经判定，最终死亡与奖励尚待提交。
  FootState m_foot{};  // 公开姿态由同一 Tick 的可见集提供。
};

// 该观察者可能受影响的一次动作。身份随施法者生命周期及其请求号保持稳定。
struct ThreatNotice {
  Id m_source;            // 发起动作的实体标识。
  Id m_sourceGeneration;  // 施法实体生命周期。
  Id m_request;           // 此生命周期中的动作请求号。
  Tick m_impactTick;      // 按当前轨迹估计的可能生效步。
  Id m_actionId;          // 游戏规则包的动作编号。
  Tick m_createdTick;     // 本观察者首次进入威胁范围的步。

  // 发布帧在预警内容不变时可复用只读索引。
  bool operator==(const ThreatNotice&) const = default;
};

// 来自同一 Space、同一 Tick 的可见集合，包含观察者自身。
struct ObserverView {
  Tick m_tick;                            // 最近一次提交的场景 Tick。
  std::vector<VisibleEntity> m_entities;  // 按稳定实体标识排列。
  bool m_busy = false;  // 首步尚未发布或查询超预算时，观察者须保留原状态。
  std::vector<ThreatNotice> m_threats{};  // 本人仍可收到的近期预警。
  bool m_threatOverflow = false;          // 本步预警超过单次发送预算。
  // 仅此观察者、此绑定可读取。事件在 Scene 提交后不可修改。
  std::vector<std::shared_ptr<const wire::CombatEvent>> m_combatEvents{};
};

// 发布后的空间索引与实体状态，读者可持有至本次查询结束。
class ObservationFrame {
 public:
  // 最后一名读者释放后销毁只读数据。
  virtual ~ObservationFrame() = default;

  // 按观察者身份筛选；绑定已失效或从未安装时返回空值。
  virtual std::optional<ObserverView> observe(
      EntityBinding binding, Tick tick,
      std::size_t max_entities = MAX_OBSERVER_BLOCKS) const = 0;
};

}  // namespace pop
