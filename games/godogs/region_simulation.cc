// 基于区域只读快照推进道路上的徒步和车辆。步行阶段仅修改本批次的
// 阻挡索引，车辆阶段以场景确认的上一状态号决定是否保留 Jolt 约束。
#include "godogs/region_simulation.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <map>
#include <random>
#include <span>
#include <stdexcept>

#include "engine/runtime/mailbox.h"
#include "godogs/courtyard.h"
#include "godogs/foot_state.h"

namespace pop::haul {
namespace {

// 进程启动时随机选择序号起点，避免重启后从相同编号开始。
// 每个完成的物理步单独取号，即使同一帧重算也不沿用上一次的编号。
Id NextState() {
  static std::atomic<Id> s_next{[] {
    std::random_device device;
    return std::uniform_int_distribution<Id>{}(device);
  }()};
  Id id = 0;
  while (!id) id = s_next.fetch_add(1, std::memory_order_relaxed);
  return id;
}

// 步行核只需要实体绑定、运动和操作台状态，动作回执留在场景。
struct WalkerState {
  EntityBinding m_binding{};  // 实体、生命周期和会话代次。
  Position m_position{};      // 当前脚底坐标，米。
  FootState m_foot{};         // 姿态与操作台进度。
  yard::Motion m_motion{};    // 视角、竖直速度和跳跃按键边沿。
  Id m_inputSeq = 0;          // 已采纳的控制序号。

  // 从步前快照建立可供原徒步规则直接更新的角色。
  explicit WalkerState(const region::Body& body)
      : m_binding{.m_entity = body.id(),
                  .m_generation = body.generation(),
                  .m_sessionEpoch = body.session()},
        m_position{body.x(), body.y(), body.z()},
        m_inputSeq(body.seq()) {
    m_foot.m_mapVersion = 2;
    m_foot.m_yaw = body.yaw();
    m_foot.m_pitch = body.pitch();
    m_foot.m_flags = body.flags();
    m_foot.m_interaction = body.interaction();
    m_foot.m_target = body.target();
    m_foot.m_progress = body.progress();
    m_motion.m_view = body.view();
    m_motion.m_velocity = body.velocity();
    m_motion.m_jump = body.jump();
  }

  // 输出完整的运动结果，供场景按原绑定复核。
  void write(region::Body& body) const {
    body.set_id(m_binding.m_entity);
    body.set_generation(m_binding.m_generation);
    body.set_session(m_binding.m_sessionEpoch);
    body.set_x(m_position.m_x);
    body.set_y(m_position.m_y);
    body.set_z(m_position.m_z);
    body.set_seq(m_inputSeq);
    body.set_yaw(m_foot.m_yaw);
    body.set_pitch(m_foot.m_pitch);
    body.set_flags(m_foot.m_flags);
    body.set_interaction(m_foot.m_interaction);
    body.set_target(m_foot.m_target);
    body.set_progress(m_foot.m_progress);
    body.set_view(m_motion.m_view);
    body.set_velocity(m_motion.m_velocity);
    body.set_jump(m_motion.m_jump);
  }
};

// 徒步阶段按区域筛选阻挡角色，车辆阶段接收场景内所有可参与碰撞的徒步者。
std::map<Id, Position> Blockers(const region::Batch& in) {
  std::map<Id, Position> actors;
  for (const auto& p : in.blockers()) {
    if (!p.id() || !std::isfinite(p.x()) || !std::isfinite(p.y()) ||
        !std::isfinite(p.z()))
      throw std::invalid_argument("invalid region blocker");
    actors.emplace(p.id(), Position{p.x(), p.y(), p.z()});
  }
  return actors;
}

// 区域内按场景下发顺序更新已移动角色的位置，邻区阻挡物只读。
struct Terrain {
  const Road& m_road;                    // 与场景一致的路面和车身边界。
  const region::Batch& m_in;             // 车辆与预约占地的步前快照。
  SpatialGrid m_grid{2 * yard::RADIUS};  // 水平胶囊的候选索引。

  // 与场景相同的横截面高程，单位为米。
  float ground(float z) const { return m_road.section(z).m_center.m_y; }

  // 先检查道路和车辆，再对附近候选进行精确的水平距离判定。
  bool allowed(const std::map<Id, Position>& actors, Id id, Position p) const {
    if (!m_road.walkable(p, yard::RADIUS)) return false;
    if (m_in.has_obstacle() && TouchesTruck(m_road, m_in.obstacle(), p))
      return false;
    if (m_in.has_reservation()) {
      const auto& car = m_in.reservation();
      if (TouchesTruck(m_road, car, p) &&
          std::ranges::find(car.occupants(), id) == car.occupants().end())
        return false;
    }
    // 非空格数不超过角色数，完整访问每格和每个角色至多各计一次。
    const auto nearby =
        m_grid.candidates(p, 2 * yard::RADIUS, 2 * actors.size());
    if (!nearby) throw std::runtime_error("incomplete region collision query");
    for (Id other : *nearby) {
      if (other == id) continue;
      const auto& at = actors.at(other);
      if (std::hypot(p.m_x - at.m_x, p.m_z - at.m_z) < 2 * yard::RADIUS)
        return false;
    }
    return true;
  }
};

// 只计算普通行走与重力。技能产生的附加位移、锁定朝向由所属场景复核。
void Walk(const Road& road, const region::Batch& in, region::Result& out) {
  auto actors = Blockers(in);
  Terrain terrain{road, in};
  for (const auto& [id, p] : actors) terrain.m_grid.upsert(id, p);
  ControlInput input{};
  out.mutable_bodies()->Reserve(in.walkers_size());
  for (const auto& walker : in.walkers()) {
    WalkerState actor(walker.body());
    const bool has_input = !walker.input().empty();
    if (has_input) {
      input.m_binding = actor.m_binding;
      input.m_seq = walker.input_seq();
      const auto bytes = std::as_bytes(std::span(walker.input()));
      input.m_state.assign(bytes.begin(), bytes.end());
    }
    yard::Advance(actor, actors, has_input ? &input : nullptr,
                  walker.jog_step(), &terrain, walker.carrying(), walker.cap(),
                  walker.sprint(), walker.can_jump());
    // 胶囊只在水平面阻挡。静止或原地跳跃不需要改写索引。
    if (actor.m_position.m_x != walker.body().x() ||
        actor.m_position.m_z != walker.body().z()) {
      const auto id = actor.m_binding.m_entity;
      actors.insert_or_assign(id, actor.m_position);
      terrain.m_grid.upsert(id, actor.m_position);
    }
    actor.write(*out.add_bodies());
  }
}

}  // namespace

Chassis DecodeChassis(const wire::VehiclePose& pose, Position angular) {
  if (pose.wheel_omega_size() != 4 || pose.gear() < -1 || pose.gear() > 5)
    throw std::invalid_argument("invalid truck drivetrain snapshot");
  // Jolt 会归一化四元数。零长度或非有限的输入不能进入物理世界。
  const float norm = pose.qx() * pose.qx() + pose.qy() * pose.qy() +
                     pose.qz() * pose.qz() + pose.qw() * pose.qw();
  if (!(norm > 0) || !std::isfinite(norm))
    throw std::invalid_argument("invalid truck orientation");
  for (float value :
       {pose.x(), pose.y(), pose.z(), pose.vx(), pose.vy(), pose.vz(),
        angular.m_x, angular.m_y, angular.m_z, pose.steer(), pose.rpm()})
    if (!std::isfinite(value))
      throw std::invalid_argument("non-finite truck snapshot");
  Chassis s;
  s.m_position = {pose.x(), pose.y(), pose.z()};
  s.m_velocity = {pose.vx(), pose.vy(), pose.vz()};
  s.m_angularVelocity = angular;
  s.m_rotation = {pose.qx(), pose.qy(), pose.qz(), pose.qw()};
  s.m_steer = pose.steer();
  s.m_rpm = pose.rpm();
  s.m_gear = pose.gear();
  s.m_speed = pose.speed();
  s.m_spin = std::hypot(angular.m_x, angular.m_y, angular.m_z);
  s.m_contactMask = pose.contact_mask();
  for (int i = 0; i < 4; ++i) {
    s.m_omega[i] = pose.wheel_omega(i);
    if (!std::isfinite(s.m_omega[i]))
      throw std::invalid_argument("non-finite wheel speed");
    if (pose.wheel_y_size() == 4) s.m_wheelY[i] = pose.wheel_y(i);
  }
  return s;
}

void WriteChassis(const Chassis& s, wire::VehiclePose& pose) {
  pose.set_x(s.m_position.m_x);
  pose.set_y(s.m_position.m_y);
  pose.set_z(s.m_position.m_z);
  pose.set_qx(s.m_rotation[0]);
  pose.set_qy(s.m_rotation[1]);
  pose.set_qz(s.m_rotation[2]);
  pose.set_qw(s.m_rotation[3]);
  pose.set_vx(s.m_velocity.m_x);
  pose.set_vy(s.m_velocity.m_y);
  pose.set_vz(s.m_velocity.m_z);
  pose.set_speed(s.m_speed);
  pose.set_steer(s.m_steer);
  pose.set_rpm(s.m_rpm);
  pose.set_gear(s.m_gear);
  pose.set_contact_mask(s.m_contactMask);
  pose.set_contacts(std::popcount(s.m_contactMask));
  pose.clear_wheel_y();
  pose.clear_wheel_omega();
  for (int i = 0; i < 4; ++i) {
    pose.add_wheel_y(s.m_wheelY[i]);
    pose.add_wheel_omega(s.m_omega[i]);
  }
}

float TruckHeading(const wire::VehiclePose& car) {
  return std::atan2(2 * (car.qx() * car.qz() + car.qw() * car.qy()),
                    1 - 2 * (car.qx() * car.qx() + car.qy() * car.qy()));
}

bool TouchesTruck(const Road& road, const wire::VehiclePose& car, Position p) {
  const float a = TruckHeading(car);
  const float dx = p.m_x - car.x(), dz = p.m_z - car.z();
  const float x = std::cos(a) * dx - std::sin(a) * dz;
  const float z = std::sin(a) * dx + std::cos(a) * dz;
  return yard::Touch(x, z, -.5f * road.m_width, .5f * road.m_width,
                     -.5f * road.m_length, .5f * road.m_length);
}

RegionSimulation::RegionSimulation(const char* road_path, Id resource)
    : m_road(road_path, resource), m_resource(resource) {}

void RegionSimulation::run(const region::Batch& in, region::Result& out) {
  const auto& key = in.key();
  if (key.resource() != m_resource || key.physics() != in.has_truck() ||
      (key.physics() && in.walkers_size()))
    throw std::invalid_argument("invalid region stage or map version");

  *out.mutable_key() = key;
  out.clear_bodies();
  out.clear_truck();
  if (key.physics()) {
    drive(in, *out.mutable_truck());
    return;
  }

  // 先行走后开车。隔了一整步未使用的旧区域车身不再占用物理工作区。
  if (m_truck && key.tick() > m_last.tick() + 1 &&
      key.origin() == m_last.origin() && key.epoch() == m_last.epoch()) {
    m_state = 0;
    m_truck.reset();
  }
  Walk(m_road, in, out);
}

void RegionSimulation::drive(const region::Batch& in,
                             region::TruckResult& out) {
  const auto& key = in.key();
  const auto& step = in.truck();
  const auto& pose = step.pose();
  if (!pose.vehicle_id() || pose.cargo_half() < 0 ||
      !(std::abs(step.power()) <= 1 && std::abs(step.turn()) <= 1 &&
        step.brake() >= 0 && step.brake() <= 1))
    throw std::invalid_argument("invalid truck step");
  const auto actors = Blockers(in);
  const bool resume =
      m_truck && m_state && step.previous() == m_state &&
      key.tick() == m_last.tick() + 1 && key.space() == m_last.space() &&
      key.epoch() == m_last.epoch() && key.region() == m_last.region() &&
      key.revision() == m_last.revision() && key.origin() == m_last.origin() &&
      pose.vehicle_id() == m_vehicle;

  // 物理求解及结果编码可能失败。先让旧号失效，重试只能从已提交快照恢复。
  m_state = 0;
  if (!resume) {
    const auto saved = DecodeChassis(
        pose, {step.angular_x(), step.angular_y(), step.angular_z()});
    m_truck = std::make_unique<Truck>(m_road, &saved);
    m_vehicle = pose.vehicle_id();
    m_cargoHalf = 0;
  }
  if (m_cargoHalf != pose.cargo_half()) {
    m_cargoHalf = pose.cargo_half();
    m_truck->payload(m_cargoHalf * .5f);
  }

  const Drive input{.m_power = step.power(),
                    .m_turn = step.turn(),
                    .m_brake = step.brake(),
                    .m_park = step.park()};
  const auto chassis = m_truck->step(input, actors);
  *out.mutable_pose() = pose;
  WriteChassis(chassis, *out.mutable_pose());
  out.set_spin(chassis.m_spin);
  out.set_angular_x(chassis.m_angularVelocity.m_x);
  out.set_angular_y(chassis.m_angularVelocity.m_y);
  out.set_angular_z(chassis.m_angularVelocity.m_z);
  m_last = key;
  m_state = NextState();
  out.set_state(m_state);
}

}  // namespace pop::haul
