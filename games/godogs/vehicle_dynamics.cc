// 短道路的轮胎接触和整车约束。由所属场景的固定步推进，
// Jolt 的进程级注册沿用 SpatialMap::Load，不能重复创建 Factory。
#include "godogs/vehicle_dynamics.h"

#include <Jolt/Jolt.h>

// SDK 的主头必须先于其余 Jolt 头。
#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/OffsetCenterOfMassShape.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/Vehicle/WheeledVehicleController.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

namespace pop::haul {
namespace {

constexpr JPH::ObjectLayer ROAD = 0;   // 铺装、砂砾和路肩。
constexpr JPH::ObjectLayer SOLID = 1;  // 护栏和在场行人。
constexpr JPH::ObjectLayer BODY = 2;   // 动态车身。
constexpr JPH::ObjectLayer TIRE = 3;   // 仅限轮胎探测。
constexpr float STEER_ANGLE = 32.0f;   // 静止打满方向时的转角，度。
constexpr float DT = TICK_STEP.count() * .001f;

// 路面和障碍不相互作用。轮胎只采样路面，不把护栏和行人当作坡道。
class Layers final : public JPH::BroadPhaseLayerInterface,
                     public JPH::ObjectLayerPairFilter,
                     public JPH::ObjectVsBroadPhaseLayerFilter {
 public:
  // 单车现场将固定环境和活动体分开。
  JPH::uint GetNumBroadPhaseLayers() const override { return 2; }
  // 行人的运动由角色模拟更新。
  JPH::BroadPhaseLayer GetBroadPhaseLayer(
      JPH::ObjectLayer layer) const override {
    return JPH::BroadPhaseLayer(layer == BODY ? 1 : 0);
  }
#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
  // 提供 Jolt 可选探针要求的层名。
  const char* GetBroadPhaseLayerName(
      JPH::BroadPhaseLayer layer) const override {
    return layer == JPH::BroadPhaseLayer(1) ? "Vehicle" : "Road";
  }
#endif
  // 查询层只允许车轮向道路投射。
  bool ShouldCollide(JPH::ObjectLayer a, JPH::ObjectLayer b) const override {
    if (a == TIRE || b == TIRE) return a == ROAD || b == ROAD;
    return a == BODY || b == BODY;
  }
};

// 将道路世界坐标或车辆局部坐标送入 Jolt，单位均为米。
JPH::Vec3 Vector(Position p) { return {p.m_x, p.m_y, p.m_z}; }

// Jolt 双精或单精版本统一输出米制浮点数。
template <class V>
Position Point(V p) {
  return {float(p.GetX()), float(p.GetY()), float(p.GetZ())};
}

// 一段连续的单面四边形。坡面法线向上，侧挡板法线向场内。
void Quad(JPH::TriangleList& list, JPH::Vec3 a, JPH::Vec3 b, JPH::Vec3 c,
          JPH::Vec3 d) {
  list.emplace_back(a, b, c);
  list.emplace_back(a, c, d);
}

// 从中心向两侧分别取护栏内沿和车道边。
std::array<JPH::Vec3, 4> Edges(const Section& section) {
  const auto c = Vector(section.m_center);
  const auto lane = JPH::Vec3::sAxisX() * section.m_half;
  const auto edge = lane + JPH::Vec3::sAxisX() * section.m_shoulder;
  return {c - edge, c - lane, c + lane, c + edge};
}

}  // namespace

Road::Road(const char* path, Id version) {
  std::ifstream source(path);
  std::string line;
  float width = 0, length = 0;
  size_t wheels = 0, seats = 0, doors = 0;
  bool spawn = false;
  while (std::getline(source, line)) {
    std::istringstream row(line);
    std::string kind;
    if (!(row >> kind) || kind.starts_with("#")) continue;
    if (kind == "map") {
      Id id = 0;
      row >> id >> width >> length;
      if (id != version || id != 2 || width <= 0 || length <= 0)
        throw std::invalid_argument("road and spatial map versions differ");
    } else if (kind == "cross") {
      Section s;
      auto& p = s.m_center;
      row >> p.m_x >> p.m_y >> p.m_z >> s.m_half >> s.m_shoulder >>
          s.m_material;
      if ((!m_sections.empty() && p.m_z <= m_sections.back().m_center.m_z) ||
          s.m_half <= 0 || s.m_shoulder <= 0 ||
          p.m_x - s.m_half - s.m_shoulder < 0 ||
          p.m_x + s.m_half + s.m_shoulder > width ||
          (s.m_material != 1 && s.m_material != 2))
        throw std::invalid_argument("invalid road cross section");
      m_sections.push_back(s);
    } else if (kind == "park") {
      auto& p = m_bays.emplace_back();
      row >> p.m_x >> p.m_z >> p.m_half >> p.m_length;
    } else if (kind == "spawn") {
      row >> m_start.m_x >> m_start.m_z >> m_yaw;
      spawn = true;
    } else if (kind == "body") {
      row >> m_width >> m_height >> m_length >> m_lift;
    } else if (kind == "tire") {
      row >> m_radius >> m_tread;
    } else if (kind == "wheel" || kind == "seat" || kind == "door") {
      auto& p = kind == "wheel"  ? m_wheels.at(wheels++)
                : kind == "seat" ? m_seats.at(seats++)
                                 : m_doors.at(doors++);
      row >> p.m_x >> p.m_y >> p.m_z;
    }
    if (!row) throw std::invalid_argument("malformed road entry: " + kind);
  }
  if (!spawn || m_sections.size() < 2 || m_sections.front().m_center.m_z != 0 ||
      m_sections.back().m_center.m_z != length || m_bays.empty() ||
      m_radius <= 0 || m_tread <= 0 || m_width <= 0 || m_height <= 0 ||
      m_lift <= 0 || m_length <= 0 || wheels != 4 || seats != 4 || doors != 4 ||
      !walkable(m_start, m_width * .5f))
    throw std::invalid_argument("incomplete road or truck configuration");
  m_start.m_y = section(m_start.m_z).m_center.m_y + m_lift;
  if (const auto* path = std::getenv("GODOGS_MARKET")) {
    std::ifstream sites(path);
    int site = 0;
    Position p{};
    while (sites >> site >> p.m_x >> p.m_z) {
      p.m_y = section(p.m_z).m_center.m_y;
      if (site != static_cast<int>(m_stands.size()) + 1 ||
          !walkable(p, .7f))
        throw std::invalid_argument("invalid market stand");
      m_stands.emplace(site, p);
    }
    if (m_stands.empty() || !sites.eof())
      throw std::invalid_argument("missing market stand");
  }
}

Section Road::section(float z) const {
  const auto end = std::upper_bound(
      m_sections.begin(), m_sections.end(), z,
      [](float value, const Section& s) { return value < s.m_center.m_z; });
  if (end == m_sections.begin()) return m_sections.front();
  if (end == m_sections.end()) return m_sections.back();
  const auto& a = *(end - 1);
  const auto& b = *end;
  const float t = (z - a.m_center.m_z) / (b.m_center.m_z - a.m_center.m_z);
  return {{std::lerp(a.m_center.m_x, b.m_center.m_x, t),
           std::lerp(a.m_center.m_y, b.m_center.m_y, t), z},
          std::lerp(a.m_half, b.m_half, t),
          std::lerp(a.m_shoulder, b.m_shoulder, t),
          a.m_material};
}

bool Road::walkable(Position p, float radius) const {
  if (p.m_z < radius || p.m_z > m_sections.back().m_center.m_z - radius)
    return false;
  for (const auto& [_, at] : m_stands) {
    const float dx = std::max(0.f, std::abs(p.m_x - at.m_x) - .40f);
    const float dz = std::max(0.f, std::abs(p.m_z - at.m_z) - .55f);
    if (std::hypot(dx, dz) < radius) return false;
  }
  const auto s = section(p.m_z);
  return std::abs(p.m_x - s.m_center.m_x) + radius <= s.m_half + s.m_shoulder;
}

// 在当前模拟线程同步求解，避免为每辆车另建线程池。
struct Truck::Dynamics {
  Layers m_layers;                           // 生命周期覆盖整个物理世界。
  JPH::JobSystemSingleThreaded m_jobs{512};  // 本场独立的约束任务。
  JPH::TempAllocatorImpl m_temp{4 << 20};    // 单车及道路的内部步临时空间。
  JPH::PhysicsSystem m_physics;              // 动态状态按 Space 隔离。
  JPH::Body* m_body = nullptr;               // 世界持有的动态车身。
  JPH::Ref<JPH::VehicleConstraint> m_car;    // 四轮与防倾杆约束。
  std::map<Id, JPH::BodyID> m_walkers;       // 仅未占座且未受保护的角色。
  float m_turn = 0;                          // 渐进转向意图。

  // 每种地表单独分配摩擦系数。网格均在世界原点下构建。
  void surface(const JPH::TriangleList& faces, JPH::ObjectLayer layer,
               float friction) {
    if (faces.empty()) return;
    const auto mesh = JPH::MeshShapeSettings(faces).Create();
    if (mesh.HasError()) throw std::runtime_error(mesh.GetError().c_str());
    JPH::BodyCreationSettings settings(mesh.Get(), JPH::RVec3::sZero(),
                                       JPH::Quat::sIdentity(),
                                       JPH::EMotionType::Static, layer);
    settings.mFriction = friction;
    if (m_physics.GetBodyInterface()
            .CreateAndAddBody(settings, JPH::EActivation::DontActivate)
            .IsInvalid())
      throw std::runtime_error("road body allocation failed");
  }

  // 高程和弯道使用准确的共边网格，轮胎能同时接触不同材质。
  void buildRoad(const Road& road) {
    JPH::TriangleList asphalt, gravel, walls;
    const auto up = JPH::Vec3::sAxisY() * 1.6f;
    auto a = Edges(road.m_sections.front());
    Quad(walls, a[0], a[3], a[3] + up, a[0] + up);
    for (size_t i = 1; i < road.m_sections.size(); ++i) {
      const auto b = Edges(road.m_sections[i]);
      auto& lane = road.m_sections[i - 1].m_material == 1 ? asphalt : gravel;
      Quad(gravel, a[0], b[0], b[1], a[1]);
      Quad(lane, a[1], b[1], b[2], a[2]);
      Quad(gravel, a[2], b[2], b[3], a[3]);
      Quad(walls, a[0], a[0] + up, b[0] + up, b[0]);
      Quad(walls, a[3], b[3], b[3] + up, a[3] + up);
      a = b;
    }
    Quad(walls, a[3], a[0], a[0] + up, a[3] + up);
    surface(asphalt, ROAD, 1.0f);
    surface(gravel, ROAD, .60f);
    surface(walls, SOLID, .15f);
    // 箱可回收，固定支架在空载和营业期间有相同的碰撞边界。
    for (const auto& [_, at] : road.m_stands) {
      JPH::BodyCreationSettings stand(
          new JPH::BoxShape(JPH::Vec3(.40f, .41f, .55f)),
          Vector(at) + JPH::Vec3(0, .41f, 0), JPH::Quat::sIdentity(),
          JPH::EMotionType::Static, SOLID);
      if (m_physics.GetBodyInterface()
              .CreateAndAddBody(stand, JPH::EActivation::DontActivate)
              .IsInvalid())
        throw std::runtime_error("stand allocation failed");
    }
  }

  // 道路和底盘的局部坐标以车根为原点。轮胎悬架挂点从轮心反推。
  Dynamics(const Road& road, const Chassis* saved) {
    m_physics.Init(1024, 0, 2048, 1024, m_layers, m_layers, m_layers);
    buildRoad(road);
    auto& bodies = m_physics.GetBodyInterface();
    const auto at = saved ? saved->m_position : road.m_start;
    auto rotation = JPH::Quat::sRotation(JPH::Vec3::sAxisY(),
                                         JPH::DegreesToRadians(road.m_yaw));
    if (saved) {
      const auto& q = saved->m_rotation;
      rotation = JPH::Quat(q[0], q[1], q[2], q[3]).Normalized();
      m_turn = saved->m_steer / STEER_ANGLE;
    }
    const JPH::Vec3 half(road.m_width * .5f, .4f, road.m_length * .5f);
    JPH::ShapeRefC hull = new JPH::OffsetCenterOfMassShape(
        new JPH::BoxShape(half), JPH::Vec3(0, -.22f, 0));
    JPH::BodyCreationSettings chassis(hull, JPH::RVec3(Vector(at)), rotation,
                                      JPH::EMotionType::Dynamic, BODY);
    chassis.mOverrideMassProperties =
        JPH::EOverrideMassProperties::CalculateInertia;
    chassis.mMassPropertiesOverride.mMass = 1850.0f;
    chassis.mMotionQuality = JPH::EMotionQuality::LinearCast;
    chassis.mMaxLinearVelocity = 18.0f;
    chassis.mFriction = .25f;
    if (saved) {
      chassis.mLinearVelocity = Vector(saved->m_velocity);
      chassis.mAngularVelocity = Vector(saved->m_angularVelocity);
    }
    m_body = bodies.CreateBody(chassis);
    if (!m_body) throw std::runtime_error("truck body allocation failed");
    bodies.AddBody(m_body->GetID(), JPH::EActivation::Activate);

    JPH::VehicleConstraintSettings setup;
    setup.mMaxPitchRollAngle = JPH::DegreesToRadians(38.0f);
    for (int i = 0; i < 4; ++i) {
      auto* tire = new JPH::WheelSettingsWV;
      setup.mWheels.push_back(tire);
      tire->mPosition = Vector(road.m_wheels[i]) + JPH::Vec3(0, .40f, 0);
      tire->mRadius = road.m_radius;
      tire->mWidth = road.m_tread;
      tire->mSuspensionMinLength = .24f;
      tire->mSuspensionMaxLength = .454f;
      tire->mSuspensionSpring.mFrequency = 2.1f;
      tire->mSuspensionSpring.mDamping = .78f;
      tire->mInertia = 1.8f;
      tire->mMaxSteerAngle = i < 2 ? JPH::DegreesToRadians(STEER_ANGLE) : 0;
      tire->mMaxHandBrakeTorque = i < 2 ? 0 : 4000;
    }
    auto* drivetrain = new JPH::WheeledVehicleControllerSettings;
    setup.mController = drivetrain;
    drivetrain->mEngine.mMaxTorque = 420;
    drivetrain->mDifferentials.resize(2);
    setup.mAntiRollBars.resize(2);
    for (int axle = 0; axle < 2; ++axle) {
      auto& d = drivetrain->mDifferentials[axle];
      d.mLeftWheel = axle * 2;
      d.mRightWheel = axle * 2 + 1;
      d.mEngineTorqueRatio = .5f;
      auto& bar = setup.mAntiRollBars[axle];
      bar.mLeftWheel = d.mLeftWheel;
      bar.mRightWheel = d.mRightWheel;
    }
    m_car = new JPH::VehicleConstraint(*m_body, setup);
    m_car->SetVehicleCollisionTester(
        new JPH::VehicleCollisionTesterCastSphere(TIRE, .5f * road.m_tread));
    if (saved) {
      for (int i = 0; i < 4; ++i)
        m_car->GetWheel(i)->SetAngularVelocity(saved->m_omega[i]);
      controller().GetEngine().SetCurrentRPM(saved->m_rpm);
      controller().GetTransmission().Set(saved->m_gear, 1);
    }
    m_physics.AddConstraint(m_car);
    m_physics.AddStepListener(m_car);
    m_physics.OptimizeBroadPhase();
  }

  // 引用只在约束存活期间有效。
  JPH::WheeledVehicleController& controller() {
    return *static_cast<JPH::WheeledVehicleController*>(m_car->GetController());
  }

  // 先摘掉世界持有的回调。
  ~Dynamics() {
    m_physics.RemoveStepListener(m_car);
    m_physics.RemoveConstraint(m_car);
  }

  // 保护期间和已入座的角色不能在原地继续挡车。
  void syncWalkers(const std::map<Id, Position>& walkers) {
    auto& bodies = m_physics.GetBodyInterface();
    std::erase_if(m_walkers, [&](const auto& prior) {
      if (walkers.contains(prior.first)) return false;
      bodies.RemoveBody(prior.second);
      bodies.DestroyBody(prior.second);
      return true;
    });
    for (auto [id, p] : walkers) {
      const JPH::RVec3 at(p.m_x, p.m_y + .85f, p.m_z);
      if (auto it = m_walkers.find(id); it != m_walkers.end()) {
        bodies.SetPositionAndRotationWhenChanged(
            it->second, at, JPH::Quat::sIdentity(),
            JPH::EActivation::DontActivate);
        continue;
      }
      JPH::BodyCreationSettings actor(new JPH::CapsuleShape(.55f, .3f), at,
                                      JPH::Quat::sIdentity(),
                                      JPH::EMotionType::Kinematic, SOLID);
      const auto body =
          bodies.CreateAndAddBody(actor, JPH::EActivation::DontActivate);
      if (!body.IsInvalid()) m_walkers.emplace(id, body);
    }
  }
};

Truck::Truck(const Road& road, const Chassis* saved)
    : m_world(std::make_unique<Dynamics>(road, saved)) {}
Truck::~Truck() = default;

// 保留轮速、接触、动力和车体。缩放质量及惯量后唤醒悬挂。
void Truck::payload(float kilograms) {
  auto& body = *m_world->m_body;
  body.GetMotionProperties()->ScaleToMass(1850.0f + kilograms);
  m_world->m_physics.GetBodyInterface().ActivateBody(body.GetID());
}

Chassis Truck::step(const Drive& input, const std::map<Id, Position>& walkers) {
  auto& world = *m_world;
  world.syncWalkers(walkers);
  auto& control = world.controller();
  const auto& body = *world.m_body;
  const float speed = body.GetLinearVelocity().Length();
  const float target = input.m_turn / (1 + .009f * speed * speed);
  const float rate = DT * (target == 0 ? 3.5f : 2.4f);
  world.m_turn += std::clamp(target - world.m_turn, -rate, rate);
  // Jolt 将面向 +Z 时的 -X 视为右方，游戏约定 +X 为右。
  control.SetDriverInput(input.m_power, -world.m_turn, input.m_brake,
                         input.m_park ? 1.0f : 0.0f);
  if (!input.m_park || world.m_turn != 0 || input.m_power != 0)
    world.m_physics.GetBodyInterface().ActivateBody(body.GetID());
  // 每个 Space 固定步分三个 1/60 秒的接触求解步。
  const auto error =
      world.m_physics.Update(DT, 3, &world.m_temp, &world.m_jobs);
  if (error != JPH::EPhysicsUpdateError::None)
    throw std::runtime_error("truck contact update failed");

  Chassis sample;
  const auto rotation = body.GetRotation();
  sample.m_position = Point(body.GetPosition());
  sample.m_rotation = {rotation.GetX(), rotation.GetY(), rotation.GetZ(),
                       rotation.GetW()};
  sample.m_velocity = Point(body.GetLinearVelocity());
  sample.m_angularVelocity = Point(body.GetAngularVelocity());
  sample.m_speed = body.GetLinearVelocity().Dot(rotation.RotateAxisZ());
  sample.m_spin = body.GetAngularVelocity().Length();
  sample.m_steer = world.m_turn * STEER_ANGLE;
  sample.m_rpm = control.GetEngine().GetCurrentRPM();
  sample.m_gear = control.GetTransmission().GetCurrentGear();
  for (int i = 0; i < 4; ++i) {
    const auto* tire = world.m_car->GetWheel(i);
    if (tire->HasContact()) sample.m_contactMask |= 1u << i;
    sample.m_wheelY[i] =
        tire->GetSettings()->mPosition.GetY() - tire->GetSuspensionLength();
    sample.m_omega[i] = tire->GetAngularVelocity();
  }
  return sample;
}

}  // namespace pop::haul
