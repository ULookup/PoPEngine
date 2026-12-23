// 区域执行器在单个场景分区内独占模拟实例。只接收阶段快照，
// 不持有场景角色、驾驶许可或网络连接。是否采纳结果由场景决定。
#pragma once

#include <memory>

#include "engine/core/types.h"
#include "engine/spatial/spatial_map.h"
#include "godogs/vehicle_dynamics.h"
#include "realtime.pb.h"
#include "region.pb.h"

namespace pop::haul {

// 由已提交的车体快照恢复底盘。静止交接旧存档没有角速度时按零处理。
Chassis DecodeChassis(const wire::VehiclePose& pose, Position angular = {});

// 仅写车身和车轮的物理读数，业务字段及跨步的停稳计数归场景。
void WriteChassis(const Chassis& s, wire::VehiclePose& pose);

// 将车头在水平面上的投影转为偏航角，单位为弧度。
float TruckHeading(const wire::VehiclePose& car);

// 统一场景与区域阶段的车身、预约占地阻挡规则。
bool TouchesTruck(const Road& road, const wire::VehiclePose& car, Position p);

// 同一实例连续计算本分区的步行和车辆阶段。物理世界仅是可丢弃的缓存。
class RegionSimulation {
 public:
  // 载入与场景资源版本一致的道路与车身几何。
  RegionSimulation(const char* road_path, Id resource);

  // 执行一个阶段，结果携带原请求的完整分区、代次和步号。
  void run(const region::Batch& in, region::Result& out);

 private:
  // 仅上一次已被场景采纳的连续物理步可以复用车辆世界。
  void drive(const region::Batch& in, region::TruckResult& out);

  Road m_road;                     // 徒步与车辆共同采样的横截面表。
  Id m_resource;                   // 装载时确认的地图版本。
  std::unique_ptr<Truck> m_truck;  // 本分区最近模拟的单车及 Jolt 约束。
  region::Key m_last;              // 上一物理步所属的场景、分区和版本。
  Id m_vehicle = 0;                // 缓存的车辆标识。
  Id m_state = 0;                  // 最近成功步进的状态号，零表示禁止复用。
  int m_cargoHalf = 0;             // 缓存中的实际载荷，半公斤计。
};

}  // namespace pop::haul
