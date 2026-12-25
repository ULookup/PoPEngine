// 定义 Scene 已提交的观察视图。网络线程在锁外按可信绑定读取不可变帧。
#pragma once

#include <deque>
#include <memory>
#include <optional>
#include <vector>

#include "engine/core/types.h"
#include "engine/scene/combat_feed.h"
#include "godogs/foot_state.h"

namespace pop {

namespace wire {
class CombatEvent;
}

// 本阶段单次可见采样和每条观察连接都以实体为块限制工作量。
inline constexpr int MAX_OBSERVER_BLOCKS = 256;
// 流式接口以相同快照分多页发送可见集合，每个观察者设独立工作预算。
inline constexpr int MAX_STREAM_ENTITIES = 8192;

// 由唯一场景写入线程确定。版本只在同一场景、同一承载代次内比较。
struct PublicationStamp {
  Id m_ownerEpoch = 0;           // 活动承载代次，冻结或待命时为零。
  Id m_stateVersion = 0;         // 每次发布递增，包括无事件和同一步多次发布。
  std::int64_t m_logicalMs = 0;  // 本次发布的场景逻辑时刻，单位为单调毫秒。
};

// 进入视野或重新绑定后恢复当前动作。仅含场景公开信息，时间均为逻辑毫秒。
struct CombatMotionState {
  Id m_rootId = 0;              // 与起手事件同号，无活动动作时为零。
  std::int64_t m_startMs = 0;   // 起手时刻。
  std::int64_t m_nextMs = 0;    // 首段时刻，蓄势动作实际释放后更新。
  std::int64_t m_secondMs = 0;  // 后段时刻，单段动作为零。
  std::int64_t m_endMs = 0;     // 当前收势结束时刻。
  float m_dirX = 0;             // 公开朝向 X 分量。
  float m_dirZ = 0;             // 公开朝向 Z 分量。
  float m_aimPitch = 0;         // 瞄准俯仰角。
  int m_combo = 0;              // 连段或闪避分支。
  int m_handKind = 0;           // 当前武器种类。
  bool m_focused = false;       // 纵击或瞄准状态。
  bool m_charging = false;      // 仍在等待玩家松手。
  bool operator==(const CombatMotionState&) const = default;
};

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
  Id m_lifeId = 0;      // 已安装的角色生命代次，独立于实体代次。
  bool m_dead = false;  // 本次生命的死亡状态，独立于持久提交进度。
  CombatMotionState m_motionState{};  // 当前动作在本次发布时的重建信息。
  std::int64_t m_staggerUntilMs = 0;  // 失衡独立于当前动作，结束时清零。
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

// 每个观察者独立编号。共同可见的事件共享不可变内容，私有字段由场景隔离。
struct CombatHistory {
  Id m_first = 1;  // 队首对应的接收序号，移除旧记录时递增。
  std::deque<std::shared_ptr<const wire::CombatEvent>> m_events;  // 按提交顺序。
};

class ObservationFrame;

// 当前交付来源。仅在生成一页或登记时短暂取帧，不向等待额度保存快照。
struct CombatSource {
  std::shared_ptr<CombatFeed> m_feed;              // 不持有全场可见帧。
  std::shared_ptr<const ObservationFrame> m_frame;  // 有缺口时按需读取历史。
  Tick m_tick = 0;                               // 当前提交步。
  Id m_stateVersion = 0;         // 读取该通道时的场景发布版本。
  std::int64_t m_logicalMs = 0;  // 当前读帧对应的场景逻辑毫秒。
  Id m_throughEvent = 0;         // 当前读帧包含的本绑定末条接收序号。
};

// 来自同一 Space、同一 Tick 的可见集合，包含观察者自身。
struct ObserverView {
  Tick m_tick;                            // 最近一次提交的场景 Tick。
  std::vector<VisibleEntity> m_entities;  // 按稳定实体标识排列。
  bool m_busy = false;  // 首步尚未发布或查询超预算时，观察者须保留原状态。
  std::vector<ThreatNotice> m_threats{};  // 本人仍可收到的近期预警。
  bool m_threatOverflow = false;          // 本步预警超过单次发送预算。
  // 仅此观察者、此绑定可读取。事件在 Scene 提交后不可修改。
  std::shared_ptr<const CombatHistory> m_combatEvents{};
  Id m_stateVersion = 0;         // 本帧发布版本，供同场同代次的读者排序。
  std::int64_t m_logicalMs = 0;  // 场景逻辑毫秒，与采样或发包时间无关。
  Id m_throughEvent = 0;         // 本帧已包含的该绑定末条接收序号。
};

// 发布后的空间索引与实体状态，读者可持有至本次查询结束。
class ObservationFrame {
 public:
  // 最后一名读者释放后销毁只读数据。
  virtual ~ObservationFrame() = default;

  // 异步观察回送前核对当前绑定，无需重新计算整份视野。
  virtual bool matches(EntityBinding binding) const = 0;

  // 只返回该观察者绑定对应的战斗通道，免做空间查询。
  virtual CombatSource combatSource(EntityBinding binding, Tick tick) const = 0;

  // 显式查询或首发缺口才构造短历史，不在热路径复制全部引用。
  virtual std::shared_ptr<const CombatHistory> combatHistory(
      EntityBinding binding) const = 0;

  // 仅分片线程在公开整帧后调用。读者只接触已发布的事件。
  virtual void publishCombat(Tick tick,
                             const CombatFeedLimits& limits) const = 0;

  // 按观察者身份筛选；绑定已失效或从未安装时返回空值。
  virtual std::optional<ObserverView> observe(
      EntityBinding binding, Tick tick,
      std::size_t max_entities = MAX_OBSERVER_BLOCKS) const = 0;
};

}  // namespace pop
