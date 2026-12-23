// 一辆车独占驾驶许可、座位、停稳计数和求解器。道路只读，场景负责参与者资格。
#pragma once

#include <map>
#include <memory>
#include <optional>

#include "godogs/region_step.h"

namespace pop::haul {
struct VehicleUnit {
  static constexpr int STOP_TICKS = 5;
  explicit VehicleUnit(const Road& road) : m_road(road) {}
  const Road& m_road;
  bool m_rebuild = false;  // 场景后备求解器是否需要同步到已采纳的车身。
  Position m_angular{};    // 最近已发布车身的角速度，弧度每秒。
  std::optional<Drive> m_pendingDrive;             // 主场景保留本步原始意图。
  std::unique_ptr<Truck> m_truck;                  // 无车时没有动态物理世界。
  wire::VehiclePose m_pose;                        // 本车、仓、座位和交接状态。
  std::optional<wire::VehiclePose> m_reservation;  // 待提交车辆的目标场占地。
  std::optional<Drive> m_input;  // 本步通过驾驶许可核验的意图。
  int m_still = 0;               // 连续满足停稳条件的步数。
  Id m_cargoPending = 0;         // 在途车仓操作的角色。
  bool m_departed = false;       // 迁出后旧库存回包不得重新提车。
  bool m_holdStill = false;      // 停稳装卸期间冻结车辆。

  // 人物是否实际坐在当前这辆车上。
  unsigned seat(Id id) const {
    for (int i = 0; i < m_pose.occupants_size(); ++i)
      if (m_pose.occupants(i) == id) return i + 1;
    return 0;
  }

  // 司机曾失联时清除本次驾驶意图，许可随绑定切换重新颁发。
  void revoke() {
    if (!m_truck) return;
    m_pose.set_control_version(m_pose.control_version() + 1);
    m_input.reset();
  }

  // 交接期间车辆和所有座位同时冻结。
  bool frozen() const { return m_truck && m_pose.transfer_state() == 1; }

  // 同一 50ms 步内，先处理座位动作，再应用唯一的当前驾驶意图。
  void step(const auto& actors, const std::map<Id, Position>& walkers,
            RegionStep* regions) {
    if (!m_truck || frozen() || m_holdStill) {
      m_input.reset();
      return;
    }
    const auto driver = actors.find(m_pose.driver_id());
    const bool lost = driver == actors.end() || driver->second.m_foot.m_control;
    Drive drive = m_input.value_or(Drive{.m_park = m_pose.parked()});
    m_input.reset();
    if (lost) {
      // 取消油门，依靠车轮阻力缓停。坡道上也不让无人车持续溜坡。
      drive = {.m_brake = .30f, .m_park = m_pose.stopped() || m_pose.parked()};
    }
    if ((drive.m_power < 0 && m_pose.speed() > .25f) ||
        (drive.m_power > 0 && m_pose.speed() < -.25f))
      drive.m_brake = 1;
    if (drive.m_park) drive.m_brake = 1;
    if (drive.m_brake > 0 || (drive.m_power < 0 && m_pose.speed() < -7))
      drive.m_power = 0;
    m_pose.set_braking(!drive.m_park && drive.m_brake > .1f);
    m_pose.set_parked(drive.m_park);
    if (regions) {
      regions->drive(m_pose, m_angular, drive, walkers);
      m_pendingDrive = drive;
    } else {
      sample(m_truck->step(drive, walkers));
    }
  }

  // 主场景只接受一次车辆结果。远端失联时从最后已发布的车身补算，保持乘员不变。
  void applyVehicle(RegionStep& regions,
                    const std::map<Id, Position>& walkers) {
    if (!m_pendingDrive) return;
    auto pending = std::move(*m_pendingDrive);
    m_pendingDrive.reset();
    if (auto accepted = regions.truck(m_pose)) {
      sample(*accepted);
      m_rebuild = true;
      return;
    }
    if (m_rebuild) {
      auto prior = DecodeChassis(m_pose, m_angular);
      m_truck = std::make_unique<Truck>(m_road, &prior);
      m_truck->payload(m_pose.cargo_half() * .5f);
      m_rebuild = false;
    }
    sample(m_truck->step(pending, walkers));
  }

  // 俯仰和翻滚也作用于座位和车门。用四元数旋转车根局部向量。
  Position world(Position p) const {
    const float x = m_pose.qx(), y = m_pose.qy(), z = m_pose.qz(),
                w = m_pose.qw();
    const float tx = 2 * (y * p.m_z - z * p.m_y);
    const float ty = 2 * (z * p.m_x - x * p.m_z);
    const float tz = 2 * (x * p.m_y - y * p.m_x);
    return {m_pose.x() + p.m_x + w * tx + y * tz - z * ty,
            m_pose.y() + p.m_y + w * ty + z * tx - x * tz,
            m_pose.z() + p.m_z + w * tz + x * ty - y * tx};
  }

  // 当前偏航，弧度。
  float yaw() const { return TruckHeading(m_pose); }

  // 停靠须整车四角位于同一个停车区内，和是否已停稳独立表达。
  bool inBay() const {
    for (const auto& bay : m_road.m_bays) {
      bool inside = true;
      for (float x : {-.5f, .5f}) {
        for (float z : {-.5f, .5f}) {
          const auto corner =
              world({x * m_road.m_width, 0, z * m_road.m_length});
          inside &= std::abs(corner.m_x - bay.m_x) <= bay.m_half &&
                    std::abs(corner.m_z - bay.m_z) <= bay.m_length;
        }
      }
      if (inside) return true;
    }
    return false;
  }

  // 只有多轮接地、整车线速度和角速度都连续足够低时才允许换位。
  void sample(const Chassis& s) {
    WriteChassis(s, m_pose);
    m_angular = s.m_angularVelocity;
    const float speed = std::hypot(m_pose.vx(), m_pose.vy(), m_pose.vz());
    m_still = speed < .25f && s.m_spin < .15f && m_pose.contacts() >= 3
                  ? std::min(STOP_TICKS, m_still + 1)
                  : 0;
    m_pose.set_stopped(m_still == STOP_TICKS);
    m_pose.set_in_bay(inBay());
  }
};
}  // namespace pop::haul
