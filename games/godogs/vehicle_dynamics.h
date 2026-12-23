// M2 的米制横截面道路和每辆车独享的 Jolt 世界，由当前执行域独占。
// 物理模块不接触网络协议、会话和交接存储。
#pragma once

#include <array>
#include <map>
#include <memory>
#include <vector>

#include "engine/core/types.h"
#include "engine/spatial/spatial_map.h"

namespace pop::haul {

// 垂直 Z 轴的路面横截面。相邻截面线性连接。
struct Section {
  Position m_center{};   // 轴线位置及高程。
  float m_half = 0;      // 行车道半宽，米。
  float m_shoulder = 0;  // 每侧路肩宽，米。
  int m_material = 0;    // 截面至下一截面的路面类型。
};

// 与世界坐标轴平行的停车位。
struct Bay {
  float m_x = 0;       // 中心 X。
  float m_z = 0;       // 中心 Z。
  float m_half = 0;    // 半宽，米。
  float m_length = 0;  // 半长，米。
};

// 与 Unity 共用的路面、轮轴与座位约定。
struct Road {
  // 装载静态源表，确认与空间烘焙资源版本相同。
  Road(const char* path, Id version);
  // 求脚下路段及实际连续高度。
  Section section(float z) const;
  // 护栏和两端边界内允许站人的地方。
  bool walkable(Position p, float radius) const;

  std::vector<Section> m_sections;     // 从起点到终点的横截面。
  std::map<int, Position> m_stands;     // 现场营业托架，独立于可收回的箱体。
  std::vector<Bay> m_bays;             // 停车区。
  std::array<Position, 4> m_wheels{};  // 左前、右前、左后、右后轮心。
  std::array<Position, 4> m_seats{};   // 同序臀部锚点。
  std::array<Position, 4> m_doors{};   // 同序上下车门点。
  Position m_start{};                  // 初始车根。
  float m_yaw = 0;                     // 初始车头方向，度。
  float m_width = 0;                   // 车身宽度。
  float m_height = 0;                  // 车顶距地高度。
  float m_length = 0;                  // 车身长度。
  float m_lift = 0;                    // 中性悬架时车根距地高度。
  float m_radius = 0;                  // 轮胎半径。
  float m_tread = 0;                   // 轮胎宽度。
};

// 每次物理提交的车体、悬挂和车轮接触数据。
struct Chassis {
  Position m_position{};              // 车根世界坐标。
  Position m_velocity{};              // 质心速度，米每秒。
  Position m_angularVelocity{};       // 世界轴角速度，弧度每秒，跨区恢复用。
  std::array<float, 4> m_rotation{};  // 车身四元数 XYZW。
  std::array<float, 4> m_wheelY{};    // 车根坐标系中各轮悬挂位置。
  std::array<float, 4> m_omega{};     // 各轮角速度，弧度每秒。
  unsigned m_contactMask = 0;         // 四轮接触位。
  float m_speed = 0;                  // 带方向的纵向速度。
  float m_spin = 0;                   // 车身角速度模长，弧度每秒。
  float m_steer = 0;                  // 前轮转角，向右为正，度。
  float m_rpm = 0;                    // 发动机转速。
  int m_gear = 0;                     // 自动变速器挡位。
};

// 仅对当前步有效的执行器指令。
struct Drive {
  float m_power = 0;   // 前进为正、倒车为负。
  float m_turn = 0;    // 右转为正。
  float m_brake = 0;   // 脚刹比例。
  bool m_park = true;  // 驻车制动。
};

// 由场景或其区域执行器独占。创建前须经 SpatialMap 初始化 Jolt。
class Truck {
 public:
  // 新车采用地图中的初始位姿，交接与恢复使用源场的最后有效位姿。
  explicit Truck(const Road& road, const Chassis* saved = nullptr);
  // 先解除约束和步监听再释放物理资源。
  ~Truck();
  // 仅按场景提交或恢复的载荷设置真实车货总质量。
  void payload(float kilograms);

  // 每个 50ms 步提交一次。在场徒步者作为运动学碰撞体。
  Chassis step(const Drive& input, const std::map<Id, Position>& walkers);

 private:
  struct Dynamics;
  std::unique_ptr<Dynamics> m_world;  // 内部独享的物理世界与车体。
};

}  // namespace pop::haul
