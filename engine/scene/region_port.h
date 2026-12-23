// Scene 按步向区域执行器投递只读意图。单个阶段只接纳本步的一个结果。
#pragma once

#include <future>
#include <string>

#include "engine/core/config.h"
#include "region.pb.h"

namespace pop {

// 仅供演练观察。消息由异步线程写出，禁止在场景线程写文件。
struct RegionTrace {
  region::Key m_key;     // 这一步的权威身份和区域。
  std::string m_worker;  // 真正完成该步计算的进程。
  Id m_entity;           // 角色号或车号。
  float m_x, m_z;        // 提交点世界坐标。
  Id m_seq;              // 角色输入序号或车辆驾驶许可。
  Id m_cargo;            // 车仓编号，徒步为零。
  int m_seats;           // 实际占用座位个数。
};

// 每个场景独占自己的区域放置版本。只有场景有权接受结果。
class RegionPort {
 public:
  virtual ~RegionPort() = default;
  // 不变的初始分区与约定的节点下标。
  virtual const RegionConfig& config() const = 0;
  // 本机启动身份。
  virtual const std::string& origin() const = 0;
  // 投递到指定区域节点，超时或容量不足返回空结果。
  virtual std::future<region::Result> send(unsigned destination,
                                           region::Batch request,
                                           TimePoint deadline) = 0;
  // 向 Control 申请下一个窗口的分配计划。
  virtual std::future<region::Layout> balance(region::Load request) = 0;
  // 生产路径不构造演练记录。
  virtual bool tracing() const = 0;
  // 采集已经采纳的结果。
  virtual void trace(RegionTrace event) = 0;
};

// 进程装配先于 Scene 的构造，回收所有 Scene 后才复位。
inline RegionPort* g_regions = nullptr;

}  // namespace pop
