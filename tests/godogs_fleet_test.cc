// 双车场景只在本用例装配。沿用正式行驶输入、车身物理、区域回收与保存入口。
#include <algorithm>
#include <cmath>
#include <cstring>
#include <future>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "engine/scene/map_simulation.h"
#include "engine/script/space_rules.h"
#include "godogs/vehicle_scene.h"

namespace pop::haul {
namespace {

// 保留正式人物中驾驶和座位发布读取的字段。
struct Rider {
  EntityBinding m_binding{};  // 当前生命和会话。
  Position m_position{};      // 本步脚底位置。
  Id m_inputSeq = 0;          // 已采纳的控制序号。
  Id m_actionId = 0;          // 最近座位动作。
  FootState m_foot{};         // 舱内座次和车身快照。
  yard::Motion m_motion{};    // 输入状态。
};

// 发布后本地空间索引与乘员同步更新。
struct Frame {
  std::map<Id, Rider> m_actors;  // 四名乘员。
  SpatialGrid m_grid{2.f};       // 与正式地图相同的格宽。

  // 使用车辆发布后的座次和位姿。
  void place(Rider rider) {
    m_grid.upsert(rider.m_binding.m_entity, rider.m_position);
    m_actors.insert_or_assign(rider.m_binding.m_entity, std::move(rider));
  }
};

// 失败时报告具体没有发生的玩家结果。
void Expect(bool observed, const char* message) {
  if (!observed) throw std::runtime_error(message);
  std::cout << "ok\t" << message << '\n';
}

// 顺序由用例指定，求解使用原 RegionSimulation，结果仍由 RegionStep 逐车核验。
class Reordered final : public RegionPort {
 public:
  // 两辆车同属一区，特意使返回区域号相同，不能只按区域号匹配。
  explicit Reordered(const char* path) : m_solver(path, 2) {
    m_config.m_owners = {0};
    g_regions = this;
  }
  ~Reordered() override { g_regions = nullptr; }

  const RegionConfig& config() const override { return m_config; }
  const std::string& origin() const override { return m_origin; }
  bool tracing() const override { return true; }
  void trace(RegionTrace event) override {
    m_accepted.push_back(event.m_entity);
  }
  std::future<region::Layout> balance(region::Load) override { return {}; }

  // 每辆车保留原请求和同一步的返回权。
  std::future<region::Result> send(unsigned, region::Batch batch,
                                   TimePoint) override {
    const Id id = batch.truck().pose().vehicle_id();
    if (!id || m_requests.contains(id))
      throw std::runtime_error("重复提交车辆");
    auto& work = m_requests[id];
    work.m_batch = std::move(batch);
    return work.m_result.get_future();
  }

  // 可选择回送已撤销的许可，核实只有这一辆车使用本地补算。
  void deliver(Id id, bool stale = false) {
    auto work = m_requests.extract(id);
    if (!work) throw std::runtime_error("车辆未进入分区");
    region::Result result;
    m_solver.run(work.mapped().m_batch, result);
    result.set_worker(m_origin);
    auto* pose = result.mutable_truck()->mutable_pose();
    if (stale) pose->set_control_version(pose->control_version() - 1);
    work.mapped().m_result.set_value(std::move(result));
  }

  std::vector<Id> m_accepted;  // 主场实际采纳的区域车辆号。

 private:
  // 使用普通 promise，单个阶段递交一次，丢弃时不会额外等待。
  struct Work {
    region::Batch m_batch;                  // 含完整的驾驶许可、乘员和车仓。
    std::promise<region::Result> m_result;  // 仅由此处手动安排返回次序。
  };
  const std::string m_origin = "00000000-0000-0000-0000-000000000701";
  RegionConfig m_config;          // 固定为一个测试区。
  RegionSimulation m_solver;      // 真实分区执行器。
  std::map<Id, Work> m_requests;  // 当步未返回的两份输入。
};

// 按真实控制消息编码并从正式移动入口提交，不能越过许可校验。
wire::FootInput DriveMessage(const wire::VehiclePose& pose, float power) {
  wire::FootInput input;
  input.set_map_version(2);
  input.set_vehicle_id(pose.vehicle_id());
  input.set_control_version(pose.control_version());
  input.set_throttle(power);
  return input;
}

// 从绑定人物获得正在驾驶的车辆，序号在同一角色上单调递增。
void Feed(VehicleScene& scene, Frame& frame, Id id, Id seq,
          const wire::FootInput& in) {
  auto& actor = frame.m_actors.at(id);
  const auto data = in.SerializeAsString();
  ControlInput input{actor.m_binding, seq, Bytes(data.size()),
                     Clock::now() + Milliseconds(100)};
  std::memcpy(input.m_state.data(), data.data(), data.size());
  scene.advance(actor, frame.m_actors, &input, .275f, frame.m_grid);
}

// 获取本次发布中人物实际看到的车身。
const wire::VehiclePose& View(const Frame& f, Id id) {
  const auto& foot = f.m_actors.at(id).m_foot;
  if (!foot.m_vehicle) throw std::runtime_error("未发布乘员车身");
  return *foot.m_vehicle;
}

// 验证额外快照被拒绝后，两辆原车保持完整。
bool Rejected(VehicleScene& scene, const Frame& frame, wire::VehiclePose car) {
  try {
    scene.install(car.SerializeAsString(), frame.m_actors, false, true);
  } catch (const std::invalid_argument&) {
    return true;
  }
  return false;
}

// 以默认车提取真实车轮、传动和底盘，再模拟两车分别载人后从同一份存档恢复。
void Exercise(const char* path) {
  Frame f;
  for (Id id : {501, 502, 503, 504}) f.place(Rider{{id, 1, 1}});
  VehicleScene factory(101, path, 2, true);
  wire::VehiclePose a;
  Expect(a.ParseFromString(factory.snapshot()) && a.vehicle_id() == 701 &&
             a.cargo_id() == 801,
         "默认提车仅有 701 及 801 车仓");
  auto b = a;
  a.set_x(a.x() - 3.f);
  a.set_driver_id(501);
  a.set_occupants(0, 501);
  a.set_occupants(1, 503);
  b.set_x(b.x() + 3.f);
  b.set_vehicle_id(702);
  b.set_cargo_id(802);
  b.set_driver_id(502);
  b.set_occupants(0, 502);
  b.set_occupants(1, 504);
  VehicleScene scene(101, path, 2, false);
  scene.install(a.SerializeAsString(), f.m_actors, false);
  scene.install(b.SerializeAsString(), f.m_actors, false, true);
  scene.publish(f);
  Expect(scene.seat(501) == 1 && scene.seat(502) == 1 && scene.seat(503) == 2 &&
             scene.seat(504) == 2 && View(f, 503).vehicle_id() == 701 &&
             View(f, 504).vehicle_id() == 702 &&
             std::abs(f.m_actors.at(503).m_position.m_x -
                      f.m_actors.at(504).m_position.m_x) > 5.f,
         "同场两个驾驶位和两个副驾位各自跟随本车");
  auto duplicate = b;
  duplicate.set_vehicle_id(703);
  duplicate.set_cargo_id(803);
  Expect(Rejected(scene, f, duplicate), "同一乘员不得在两车重复占座");
  for (int i = 0; i < 4; ++i) duplicate.set_occupants(i, 0);
  duplicate.set_driver_id(0);
  duplicate.set_cargo_id(802);
  Expect(Rejected(scene, f, duplicate), "不同车辆不得复用副车车仓");
  duplicate.set_cargo_id(801);
  Expect(Rejected(scene, f, duplicate), "副车不得复用默认车仓");
  duplicate.set_cargo_id(803);
  duplicate.set_vehicle_id(702);
  Expect(Rejected(scene, f, duplicate), "重复车号不能替换已装载车辆");

  const auto left = DriveMessage(View(f, 501), 1.f);
  const auto right = DriveMessage(View(f, 502), -.6f);
  Expect(!scene.permits(502, left) && !scene.permits(503, left) &&
             scene.permits(501, left) && scene.permits(502, right),
         "驾驶许可同时核验车辆、驾驶人和版本");
  for (Id tick = 1; tick <= 28; ++tick) {
    Feed(scene, f, 501, tick, left);
    Feed(scene, f, 502, tick, right);
    scene.step(f.m_actors);
    scene.applyVehicle();
    scene.publish(f);
  }
  const auto one = View(f, 501);
  const auto two = View(f, 502);
  std::cout << "drive\t701\t" << a.z() << '\t' << one.z() << '\t' << one.speed()
            << "\n"
            << "drive\t702\t" << b.z() << '\t' << two.z() << '\t' << two.speed()
            << '\n';
  Expect(one.z() > a.z() && two.z() < b.z() && one.cargo_id() == 801 &&
             two.cargo_id() == 802,
         "28 个物理步双车同时反向驾驶，各自车仓和乘员不变");
  scene.revokeDriver(501);
  Feed(scene, f, 501, 29, left);
  Feed(scene, f, 502, 29, right);
  scene.step(f.m_actors);
  scene.applyVehicle();
  scene.publish(f);
  Expect(f.m_actors.at(501).m_inputSeq == 28 &&
             f.m_actors.at(502).m_inputSeq == 29 && !scene.permits(501, left) &&
             scene.permits(502, right) &&
             View(f, 501).control_version() == one.control_version() + 1 &&
             View(f, 502).control_version() == two.control_version(),
         "仅撤销 501 的驾驶权，拒绝旧版本输入，502 继续驾驶");

  checkpoint::SpaceImage image;
  scene.saveFleet(image);
  checkpoint::SpaceImage copy;
  Expect(copy.ParseFromString(image.SerializeAsString()) &&
             copy.other_vehicles_size() == 1,
         "同一场景检查点同时保存主车和副车");
  VehicleScene resumed(101, path, 2, false);
  resumed.install(copy.vehicle_snapshot(), f.m_actors, false);
  for (const auto& car : copy.other_vehicles())
    resumed.install(car, f.m_actors, false, true);
  const auto savedA = View(f, 501);
  const auto savedB = View(f, 502);
  resumed.publish(f);
  Expect(View(f, 501).z() == savedA.z() && View(f, 502).z() == savedB.z() &&
             View(f, 503).cargo_id() == 801 && View(f, 504).cargo_id() == 802 &&
             !resumed.permits(501, DriveMessage(savedA, 1)) &&
             !resumed.permits(502, right),
         "恢复后各自位置和车仓连续，恢复前的两份驾驶许可均失效");

  Reordered regions(path);
  for (Tick tick : {30, 31, 32, 33}) {
    const auto previousA = View(f, 501);
    const auto previousB = View(f, 502);
    regions.m_accepted.clear();
    if (!resumed.beginRegions(2, tick, Clock::now()))
      throw std::runtime_error("分区未激活");
    resumed.dispatchRegions(f.m_actors);
    if (!resumed.collectRegions(false))
      throw std::runtime_error("空步行阶段未收齐");
    Feed(resumed, f, 501, tick, DriveMessage(View(f, 501), 1));
    Feed(resumed, f, 502, tick, DriveMessage(View(f, 502), -.6f));
    resumed.step(f.m_actors);
    regions.deliver(702);
    if (tick != 32) regions.deliver(701, tick == 31);
    if (!resumed.collectRegions(tick == 32))
      throw std::runtime_error("车辆结果未收齐");
    resumed.applyVehicle();
    resumed.publish(f);
    const auto& activeA = View(f, 501);
    const auto& activeB = View(f, 502);
    const bool driving =
        activeA.z() > previousA.z() && activeB.z() < previousB.z() &&
        activeA.driver_id() == 501 && activeB.driver_id() == 502;
    if (tick == 30)
      Expect(driving && regions.m_accepted == std::vector<Id>{701, 702},
             "同区 702 先回、701 后回，按车号分别采纳真实求解结果");
    if (tick == 31)
      Expect(driving && regions.m_accepted == std::vector<Id>{702},
             "701 分区许可过期只补算本车，702 的有效回包正常采纳");
    if (tick == 32) {
      // 模拟 701 仍在计算时本场急需提交，随后再送达该过期结果。
      const auto first = activeA.z(), second = activeB.z();
      regions.deliver(701);
      resumed.applyVehicle();
      resumed.publish(f);
      Expect(driving && regions.m_accepted == std::vector<Id>{702} &&
                 View(f, 501).z() == first && View(f, 502).z() == second,
             "急收时只补算尚未回投的 701，迟到结果不重复推进两车");
    }
    if (tick == 33)
      Expect(driving && regions.m_accepted == std::vector<Id>{701, 702},
             "迟到回包没有占用下一步的接收位置，两车重新正常提交");
  }
}

}  // namespace
}  // namespace pop::haul

// 与正常服务端相同，先加载静态地图并保留至最后一辆车销毁。
int main(int argc, char** argv) {
  if (argc != 3) return 2;
  try {
    const auto geometry = pop::SpatialMap::Load(argv[1]);
    pop::haul::Exercise(argv[2]);
    return 0;
  } catch (const std::exception& failure) {
    std::cerr << failure.what() << '\n';
    return 1;
  }
}
