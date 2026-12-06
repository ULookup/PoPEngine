// 定义 Scene 已提交的观察视图。网络线程在锁外按可信绑定读取不可变帧。
#pragma once

#include <optional>
#include <vector>

#include "engine/core/types.h"

namespace pop {

// 本阶段单次可见采样和每条观察连接都以实体为块限制工作量。
inline constexpr int MAX_OBSERVER_BLOCKS = 256;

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
};

// 来自同一 Space、同一 Tick 的可见集合，包含观察者自身。
struct ObserverView {
  Tick m_tick;                            // 最近一次提交的场景 Tick。
  std::vector<VisibleEntity> m_entities;  // 按稳定实体标识排列。
  bool m_busy = false;  // 首步尚未发布或查询超预算时，观察者须保留原状态。
};

// 发布后的空间索引与实体状态，读者可持有至本次查询结束。
class ObservationFrame {
 public:
  // 最后一名读者释放后销毁只读数据。
  virtual ~ObservationFrame() = default;

  // 按观察者身份筛选；绑定已失效或从未安装时返回空值。
  virtual std::optional<ObserverView> observe(EntityBinding binding,
                                              Tick tick) const = 0;
};

}  // namespace pop
