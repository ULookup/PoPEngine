// 定义 Scene
// 只读阶段的本机并行接口。调用返回前所有分段已完成，输入仍由分片持有。
#pragma once

#include <cstddef>
#include <functional>

#include "engine/core/types.h"

namespace pop {

// 一份阶段快照的任务归属，只在当前同步的阶段屏障内有效。
struct QueryPhase {
  SpaceId m_space;  // 读取的权威 Space。
  Tick m_tick;      // 当前模拟步。
  Id m_resource;    // 启动本次计算的几何资源版本。
};

// 分段领取索引，任务只读阶段数据并写对应下标的独占结果。
using PhaseQuery = std::function<void(std::size_t)>;

// Worker 提供的有界计算入口；独立模拟可在当前线程执行同一逻辑。
class PhaseQueries {
 public:
  // 计算池由 Worker 持有，晚于所服务的 Scene 退出。
  virtual ~PhaseQueries() = default;
  // 计算 count 项。不会在返回后继续访问 query 或其借用的数据。
  virtual void run(QueryPhase phase, std::size_t count, const PhaseQuery& query,
                   PhaseMetrics& metrics) = 0;
};

// 多核和单线程各自执行相同的只读回调，调用者在返回后才合并结果。
inline void RunPhase(PhaseQueries* pool, QueryPhase phase, std::size_t count,
                     const PhaseQuery& query, PhaseMetrics& metrics) {
  if (pool && count > 1) {
    pool->run(phase, count, query, metrics);
  } else {
    for (std::size_t i = 0; i < count; ++i) query(i);
  }
}

}  // namespace pop
