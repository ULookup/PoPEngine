// 场景车辆的座位、驾驶权、输入失效和控制切换。只有所属 Scene 可写。
// 车身、乘员、独立实物仓作为一个对象交接，客户端不能提供位姿或占座结果。
#pragma once

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <fstream>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/scene/observer_view.h"
#include "engine/scene/scene_trace.h"
#include "godogs/combat.h"
#include "godogs/combat_delivery.h"
#include "godogs/courtyard.h"
#include "godogs/escort.h"
#include "godogs/hunt.h"
#include "godogs/inventory_reader.h"
#include "godogs/region_step.h"
#include "godogs/vehicle_unit.h"
#include "realtime.pb.h"
#include "space_checkpoint.pb.h"

namespace pop::haul {

// 原有提车、装卸、跨场接口继续定位 701，不增加地图投放。
class VehicleScene {
 public:
  // 先创建道路查询数据。只有首场在新局开始时提车。
  VehicleScene(SpaceId space, const char* path, Id version, bool spawn)
      : m_road(path, version), m_space(space) {
    if (auto* sites = std::getenv("GODOGS_MINING")) {
      // 首次请求不做动作表和位移资源的文件读取。
      MoveGeometry(40,4,false);
      SwordTravel{}.begin(4,40,false,1,false);
      std::ifstream source(sites);
      std::string name;
      Position at{};
      while (source >> name >> at.m_x >> at.m_z) m_sites[name] = at;
      for (auto key : {"tool", "dealer", "delivery", "mine"})
        if (!m_sites.contains(key)) throw std::invalid_argument("missing site");
    }
    if (spawn) collect();
  }

  // 提车只安装同一份已归属车仓。车行在出生泊位有人时拒绝新出车。
  void collect() {
    m_regions.resetVehicle(VEHICLE);
    m_delivery.m_rebuild = false;
    m_delivery.m_truck = std::make_unique<Truck>(m_road);
    m_delivery.m_pose.set_vehicle_id(VEHICLE);
    m_delivery.m_pose.set_cargo_id(CARGO);
    m_delivery.m_pose.set_space_id(m_space);
    m_delivery.m_pose.set_control_version(1);
    for (int i = 0; i < 4; ++i) m_delivery.m_pose.add_occupants(0);
    m_delivery.m_pose.set_parked(true);
    m_delivery.sample(m_delivery.m_truck->step({}, {}));
  }

  // 源场给定冻结清单，目标场按同一个交接号预留整车占地。
  bool accepts(const std::string& raw, const auto& actors) {
    wire::VehiclePose car;
    if (m_delivery.m_truck || !car.ParseFromString(raw) ||
        car.vehicle_id() != VEHICLE || !car.transfer_id() ||
        car.transfer_state() != 1 || car.destination() != m_space ||
        (m_delivery.m_reservation &&
         m_delivery.m_reservation->transfer_id() != car.transfer_id()) ||
        !m_road.walkable({car.x(), car.y(), car.z()}, 0))
      return false;
    for (const auto& [id, actor] : actors)
      if (actor.m_foot.m_control < 2 && touches(car, actor.m_position))
        return false;
    m_delivery.m_reservation = std::move(car);
    return true;
  }

  // 从本场首次安装生命起同时开放移动、可被选中和起手。
  // 已死亡仍有有效生命代次，需要发布死亡、允许复活。
  bool combatReady(Id id) const {
    auto it = m_jobs.find(id);
    return m_sites.empty() ||
           (it != m_jobs.end() && it->second.m_view.life_id());
  }

  // 调度器把同一批输入与到期动作绑定到同一场景毫秒和最近合并步。
  void setSceneTime(TimePoint now, Tick tick) {
    m_sceneTime = now;
    m_sceneTick = tick;
  }

  // 一名角色最多一个当前动作和一个后续选择，取消立即清掉对应时点。
  TimePoint nextCombatTime() const {
    auto next = TimePoint::max();
    for (const auto& [id, job] : m_jobs)
      next = std::min(next, nextActionTime(job));
    for (const auto& [id, warning] : m_warnings)
      next = std::min(next, warning.m_due);
    return next;
  }

  // 此刻的移动和输入已合并。唤醒阶段不执行按移动步计的体力恢复。
  void advanceCombat(auto& frame, CombatSpace& combat, SpaceRules& rules,
                     bool allow, bool movement, PublicationStamp publication) {
    // 固定步位移已随徒步结果提交。只有真正到期的接触需要在步间
    // 统一采样所有在途曲线，旁人的输入不能插入额外碰撞采样。
    const bool sample = !movement && allow &&
        (std::ranges::any_of(m_jobs, [&](const auto& row) {
           return contactDue(row.second);
         }) || std::ranges::any_of(m_warnings, [&](const auto& row) {
           return row.second.m_due <= m_sceneTime;
         }));
    for (auto& [id, actor] : frame.m_actors) {
      auto it = m_jobs.find(id);
      if (it == m_jobs.end() || !combatReady(id)) continue;
      auto& job = it->second;
      if (sample) sampleMotion(frame, actor, job);
      syncCombat(combat, actor);
      updateAction(frame, actor, job, allow);
    }
    if (movement && allow) resolveHunt(frame, combat);
    auto* trace = SceneTrace::s_current;
    if (trace) trace->m_contactsBegin = Clock::now();
    settleContacts(frame, combat, allow);
    if (trace) trace->m_contactsDone = Clock::now();
    for (auto& [id, job] : m_jobs) {
      if (!frame.m_actors.contains(id)) continue;
      startBuffered(frame, job, combat, rules, allow);
      syncCombat(combat, frame.m_actors.at(id));
    }
    const auto before = m_commitSeq;
    if (trace) trace->m_dispatchBegin = Clock::now();
    dispatchEvents(frame, publication, trace);
    if (trace) {
      trace->m_dispatchDone = Clock::now();
      if (m_commitSeq > before) {
        trace->m_firstCommit = before + 1;
        trace->m_lastCommit = m_commitSeq;
      }
    }
  }

  // 与已发布观察帧相同的单车快照。无车时返回空串。
  std::string snapshot() const {
    return m_delivery.m_truck ? m_delivery.m_pose.SerializeAsString()
                              : std::string{};
  }

  unsigned seat(Id id) const {
    const auto* car = aboard(id);
    return car ? car->seat(id) : 0;
  }

  bool frozen(Id id = 0) const {
    const auto* car = id ? aboard(id) : &m_delivery;
    return car && car->frozen();
  }

  // 同一场景可以有多名司机。绑定失效时只撤销本人所驾车辆。
  void revokeDriver(Id id) {
    for (auto& [key, car] : m_fleet)
      if (car.m_pose.driver_id() == id && !car.frozen()) car.revoke();
  }

  void saveFleet(auto& image) const {
    image.set_vehicle_snapshot(snapshot());
    for (const auto& [key, car] : m_fleet)
      if (key != VEHICLE && car.m_truck)
        image.add_other_vehicles(car.m_pose.SerializeAsString());
  }

  // 只使用同一份米制横截面表采样脚底高度。
  float ground(float z) const { return m_road.section(z).m_center.m_y; }

  // 同一水平胶囊不能穿过护栏、车体或其他未保护徒步者。
  bool allowed(const auto& actors, Id id, Position p,
               const SpatialGrid* grid = nullptr) const {
    if (!m_road.walkable(p, yard::RADIUS)) return false;
    if (occupied(p)) return false;
    if (m_delivery.m_reservation && touches(*m_delivery.m_reservation, p) &&
        std::ranges::find(m_delivery.m_reservation->occupants(), id) ==
            m_delivery.m_reservation->occupants().end())
      return false;
    const auto blocks = [&](Id other, const auto& actor) {
      if (id == other || actor.m_foot.m_control >= 2 || !combatReady(other) || seat(other) ||
          fallen(other))
        return false;
      const auto& at = actor.m_position;
      return std::hypot(p.m_x - at.m_x, p.m_z - at.m_z) < 2 * yard::RADIUS;
    };
    if (grid) {
      // 索引与刚提交的位姿同步。候选不完整时仍按原规则精确复核。
      if (auto nearby =
              grid->candidates(p, 2 * yard::RADIUS, 2 * actors.size())) {
        for (Id other : *nearby)
          if (blocks(other, actors.at(other))) return false;
        return true;
      }
    }
    for (const auto& [other, actor] : actors)
      if (blocks(other, actor)) return false;
    return true;
  }

  // 仅在原落点附近解开重叠。车上重连沿当前座位恢复。
  Position standing(const auto& actors, Id id, Position at) const {
    if (const auto* car = aboard(id))
      return car->world(m_road.m_seats[car->seat(id) - 1]);
    return nearbyGround(actors, id, at);
  }

  // 为徒步恢复及离场存档选点。向外逐圈查找，脚底不能落到车体或护栏里。
  Position nearbyGround(const auto& actors, Id id, Position at) const {
    at.m_y = ground(at.m_z);
    if (allowed(actors, id, at)) return at;
    for (int ring = 1; ring <= 40; ++ring) {
      for (int i = 0; i < 24; ++i) {
        const float z = at.m_z + .16f * ring * std::cos(i * 15 * yard::DEG);
        Position p{at.m_x + .16f * ring * std::sin(i * 15 * yard::DEG),
                   ground(z), z};
        if (allowed(actors, id, p)) return p;
      }
    }
    throw std::runtime_error("no legal standing room near truck");
  }

  // 在输入排队和真正施加时各判断一次。已排队的旧输入不能在换驾后复活。
  bool permits(Id id, const wire::FootInput& input) const {
    if (!combatReady(id)) return false;
    if (input.vehicle_id() == 0)
      return !seat(id) && !input.control_version() && !input.throttle() &&
             !input.steer() && !input.brake() && !input.park();
    auto it = m_fleet.find(input.vehicle_id());
    if (it == m_fleet.end()) return false;
    const auto& car = it->second;
    return car.m_truck && !car.frozen() &&
           input.control_version() == car.m_pose.control_version() &&
           car.m_pose.driver_id() == id;
  }

  // 只在启用了区域模拟的活动步收集输入。所有控制权仍由本场景校验。
  bool beginRegions(Id epoch, Tick tick, TimePoint now) {
    m_worldEpoch = epoch;
    m_distributed = m_regions.begin(m_space, epoch, tick, now);
    return m_distributed;
  }

  // 固定本步的移动资格。载具乘员由车根统一选区。
  void regionInput(const auto& actor, const ControlInput* input, float jog) {
    const Id id = actor.m_binding.m_entity;
    if (!combatReady(id) || actor.m_foot.m_control || seat(id) || fallen(id)) return;
    wire::FootInput in;
    if (input && (!yard::Decode(input->m_state, in, 2) || !permits(id, in))) {
      input = nullptr;
      in.Clear();
    }
    const auto it = m_jobs.find(id);
    const bool carrying = it != m_jobs.end() && it->second.m_view.carrying();
    auto limits = it == m_jobs.end()
                      ? MotionLimits{}
                      : movementLimits(it->second, in, m_regions.now());
    m_regions.enqueue(actor, input, jog, carrying, limits);
  }

  // 只有本来参与胶囊阻挡的角色用作区域邻居。
  void dispatchRegions(const auto& actors) {
    for (const auto& [id, a] : actors)
      if (combatReady(id) && a.m_foot.m_control < 2 && !seat(id) && !fallen(id))
        m_regions.block(id, a.m_position);
    m_regions.dispatch(
        m_delivery.m_truck ? &m_delivery.m_pose : nullptr,
        m_delivery.m_reservation ? &*m_delivery.m_reservation : nullptr);
  }
  // 每次只尝试收取已就绪的结果。
  bool collectRegions(bool urgent) { return m_regions.collect(urgent); }

  // 分区间有交叉移动时仍由场景按固定的角色顺序处理碰撞冲突。
  void walk(auto& actor, const auto& actors, const ControlInput* input,
            float jog, bool carrying, const SpatialGrid& grid,
            MotionLimits limits = {}) {
    if (m_distributed && m_regions.apply(actor, input, [&](Position p) {
          return allowed(actors, actor.m_binding.m_entity, p, &grid);
        }))
      return;
    yard::Advance(actor, actors, input, jog, this, carrying, limits.m_cap,
                  limits.m_sprint, limits.m_jump);
  }

  // 角色移动仍用院落的运动规则。座位上的人只接受驾驶意图。
  void advance(auto& actor, const auto& actors, const ControlInput* input,
               float jog_step, const SpatialGrid& grid) {
    if (actor.m_foot.m_control) return;
    const auto id = actor.m_binding.m_entity;
    if (!combatReady(id)) return;
    if (fallen(id)) {
      actor.m_foot.m_flags = 0;
      actor.m_motion.m_velocity = 0;
      actor.m_position.m_y = ground(actor.m_position.m_z);
      if (input) actor.m_inputSeq = input->m_seq;
      return;
    }
    wire::FootInput in;
    if (input && (!yard::Decode(input->m_state, in, 2) || !permits(id, in)))
      input = nullptr;
    if (!seat(id)) {
      const auto it = m_jobs.find(id);
      const bool carrying = it != m_jobs.end() && it->second.m_view.carrying();
      if (it != m_jobs.end())
        advanceCombat(actor, actors, it->second, input, in, jog_step, grid);
      else
        walk(actor, actors, input, jog_step, carrying, grid);
      // 锁定只改变朝向，接触目标仍由现场重新选取。
      if (input && (in.flags() & 16) && !carrying)
        actor.m_foot.m_yaw = actor.m_motion.m_view;
      if (it != m_jobs.end() &&
          (it->second.m_view.attacking() || it->second.m_view.combat_op() == 31)) {
        const auto& v = it->second.m_view;
        actor.m_foot.m_yaw = std::atan2(v.dir_x(), v.dir_z()) / yard::DEG;
        return;
      }
      if (it != m_jobs.end() && it->second.m_view.picking()) {
        const auto at = m_road.m_stands.at(it->second.m_view.market_site());
        actor.m_foot.m_yaw = std::atan2(at.m_x - actor.m_position.m_x,
                                        at.m_z - actor.m_position.m_z) / yard::DEG;
        return;
      }
      // 持镐静止时朝向观察方向，挥动时转向判定通过的锚点。
      if (!carrying && it != m_jobs.end() && it->second.m_view.hand_kind() &&
          !(actor.m_foot.m_flags & (8 | 16))) {
        const auto& v = it->second.m_view;
        actor.m_foot.m_yaw = v.mining() ?
            std::atan2(v.hit_x() - actor.m_position.m_x,
                       m_sites.at("mine").m_z + .43f - actor.m_position.m_z) / yard::DEG
            : actor.m_motion.m_view;
      }
    } else if (input && in.vehicle_id()) {
      actor.m_inputSeq = input->m_seq;
      m_fleet.at(in.vehicle_id()).m_input =
          Drive{in.throttle(), in.steer(), in.brake(), in.park()};
    }
  }

  // 同一请求重试返回相同结果。目标版本只在首次执行时用于裁决。
  CombatReceipt action(auto& actor, const auto& actors, const CombatAction& a,
                       Tick tick, TimePoint now) {
    auto& mem = actor.m_motion;
    if (a.m_requestId == mem.m_request && a.m_actionId == mem.m_command &&
        a.m_target == mem.m_target && a.m_targetGeneration == mem.m_permission)
      return mem.m_receipt;
    if (a.m_requestId <= mem.m_request || actor.m_foot.m_control)
      return {InputResult::Stale, tick};
    if (a.m_validUntil <= now) return {InputResult::Expired, tick};
    mem.m_request = a.m_requestId;
    mem.m_target = a.m_target;
    mem.m_command = a.m_actionId;
    mem.m_permission = a.m_targetGeneration;
    mem.m_receipt = {InputResult::Invalid, tick};
    auto itCar = m_fleet.find(a.m_target);
    if (itCar == m_fleet.end())
      return mem.m_receipt = {InputResult::Stale, tick};
    auto& car = itCar->second;
    if (!car.m_truck || a.m_targetGeneration != car.m_pose.control_version())
      return mem.m_receipt = {InputResult::Stale, tick};
    if (car.frozen() || !car.m_pose.stopped() || (actor.m_foot.m_flags & 8))
      return mem.m_receipt;
    const Id id = actor.m_binding.m_entity;
    if (fallen(id) || car.m_cargoPending) return mem.m_receipt;
    if (auto it = m_jobs.find(id); it != m_jobs.end()) {
      auto& job = it->second;
      if (job.m_view.attacking() || job.m_view.combat_op() == 31 ||
          job.m_view.combat_op()==43 ||
          job.m_combat.m_buffs.active(CombatBuff::Stagger, now)) return mem.m_receipt;
      job.m_view.set_guarding(false);
    }
    const unsigned from = seat(id);
    if (from && !car.seat(id)) return mem.m_receipt;
    if (a.m_actionId >= 2005 && a.m_actionId <= 2009) {
      if (!from || !leave(actor, actors, a.m_actionId - 2005))
        return mem.m_receipt;
    } else {
      if (a.m_actionId < 2001 || a.m_actionId > 2004) return mem.m_receipt;
      const unsigned index = a.m_actionId - 2001;
      if (car.m_pose.occupants(index)) return mem.m_receipt;
      if (!from) {
        if (!m_sites.empty() &&
            ((car.m_pose.locked() && id != car.m_pose.owner_id()) ||
             !m_jobs.contains(id) || m_jobs.at(id).m_view.carrying() ||
             m_jobs.at(id).m_pending || car.m_cargoPending))
          return mem.m_receipt;
        const auto& p = actor.m_position;
        const auto& door = m_road.m_doors[index];
        const auto d = car.world(door);
        const float side = std::cos(car.yaw()) * (p.m_x - car.m_pose.x()) -
                           std::sin(car.yaw()) * (p.m_z - car.m_pose.z());
        if (side * door.m_x <= 0 ||
            std::hypot(p.m_x - d.m_x, p.m_z - d.m_z) > 2.0f ||
            !m_road.walkable(d, yard::RADIUS))
          return mem.m_receipt;
      }
      if (from) vacate(id);
      car.m_pose.set_occupants(index, id);
      if (index == 0) {
        car.m_pose.set_driver_id(id);
        car.revoke();
      }
      actor.m_foot.m_seat = index + 1;
      actor.m_foot.m_flags = 0;
      actor.m_position = car.world(m_road.m_seats[index]);
    }
    actor.m_actionId = a.m_actionId;
    mem.m_jump = false;
    mem.m_velocity = 0;
    return mem.m_receipt = {InputResult::Applied, tick};
  }

  // 0 自动择门，1~4 指定单一出口。指定出口受阻时保留原位。
  bool leave(auto& actor, const auto& actors, unsigned door = 0) {
    const auto id = actor.m_binding.m_entity;
    const unsigned from = seat(id);
    if (!from) return true;
    const auto* car = aboard(id);
    if (car->frozen()) return false;
    for (unsigned change : {0u, 2u, 1u, 3u}) {
      const auto index = (from - 1) ^ change;
      if (door && door != index + 1) continue;
      auto p = car->world(m_road.m_doors[index]);
      p.m_y = ground(p.m_z);
      if (!allowed(actors, id, p)) continue;
      vacate(id);
      actor.m_foot.m_seat = 0;
      actor.m_position = p;
      return true;
    }
    return false;
  }

  // 正式退出和留场到期必须释放座位。四门被堵时保存车旁最近合法点。
  // 仅可信会话事件能走此分支，普通下车不能借它越过堵门角色。
  bool leaveWorld(auto& actor, const auto& actors) {
    const Id id = actor.m_binding.m_entity;
    const bool involved = m_escort.contract(id) || m_hunt.hunter() == id;
    std::optional<CombatSlot> slot;
    if (involved) {
      if (!m_worldReady || !m_worldEpoch) return false;
      slot.emplace();
      if (!*slot) return false;
    }
    if (!leave(actor, actors)) {
      if (frozen(id)) return false;
      actor.m_position = nearbyGround(actors, id, actor.m_position);
      vacate(id);
      actor.m_foot.m_seat = 0;
    }
    if (involved) {
      const Id at = UnixMillis();
      EscortChanges changes;
      const auto deadline = actor.m_foot.m_deadline;
      m_escort.end(id, deadline > 0 && Id(deadline) <= at ? 2 : 1, 0, actors,
                   m_jobs, at, changes);
      m_hunt.end(id, at, false);
      publishWorld(*slot, at, changes);
    }
    return true;
  }

  // 正式离场、迁出或到期后，旧驾驶意图也必须一起失效。
  void vacate(Id id) {
    for (auto& [key, car] : m_fleet)
      if (const auto from = car.seat(id)) {
        car.m_pose.set_occupants(from - 1, 0);
        if (from == 1) {
          car.m_pose.set_driver_id(0);
          car.m_pose.set_driver_control(0);
          car.revoke();
        }
      }
  }

  // 每个物理步只收集一次徒步快照，补算沿用同一快照。
  void step(const auto& actors) {
    if (!m_sites.empty()) updateJobs(actors);
    m_walkers.clear();
    if (m_fleet.size() == 1 && !m_delivery.m_truck) return;
    for (const auto& [id, actor] : actors)
      if (combatReady(id) && !seat(id) && actor.m_foot.m_control < 2)
        m_walkers.emplace(id, actor.m_position);
    for (auto& [id, car] : m_fleet)
      car.step(actors, m_walkers, m_distributed ? &m_regions : nullptr);
  }

  void applyVehicle() {
    for (auto& [id, car] : m_fleet) car.applyVehicle(m_regions, m_walkers);
    m_walkers.clear();
  }

  // 由场景归属而非任意在线玩家担保世界事件。没有玩家轮询仍可处理计时。
  void publishWorld(CombatSlot& slot, Id instant, const EscortChanges& changes,
                    const std::string& events = "[]",
                    const std::string& grants = {},
                    const std::string& victims = {},
                    CombatGroup* group = nullptr,
                    const std::string& bounty = {}) {
    // 事件号独立递增，同一毫秒内的多个合同不能推进另一个合同的履约时钟。
    m_lastHunt = std::max(instant, m_lastHunt + 1);
    wire::MiningRequest request;
    request.set_op(-2);
    request.set_request_id(m_lastHunt * 100 + 99);
    wire::MiningReply reply;
    reply.set_space_id(m_space);
    reply.set_op(request.op());
    reply.set_ok(1);
    reply.set_request_id(request.request_id());
    reply.set_market_time_ms(instant);
    reply.set_scene_facts(
        "{\"world\":1,\"instant\":" + std::to_string(instant) +
        ",\"hunt\":" + events + changes.facts() +
        (group ? bounty : m_hunt.decision()) +
        ",\"practice\":[" + grants + "],\"actors\":[" + victims + "]}");
    slot.publish(m_space, m_worldEpoch, 0, 0, 0, request, reply, group);
  }

  // 只使用车辆、乘员和步行者已经合并的同一步位姿。
  void resolveHunt(auto& frame, CombatSpace&) {
    if (!m_worldReady || !m_worldEpoch) return;
    const auto now = m_sceneTime;
    // 预留仅覆盖这一份合同或这一只怪物的结果。普通受击无需访问交付队列。
    std::optional<CombatSlot> slot;
    const auto reserve = [&](bool growth = false) {
      slot.emplace(growth);
      return static_cast<bool>(*slot);
    };
    // 此时才有已激活的新代次。每个缺席者独立保留到拿到可靠名额，
    // 最晚的回投也只能终止激活时明确核对过的那份合同或委托。
    while (!m_exits.empty()) {
      const auto& item = m_exits.back();
      const bool trip = item.m_contract &&
                        item.m_contract == m_escort.contract(item.m_person);
      const bool order =
          item.m_order && item.m_order == m_hunt.activeOrder(item.m_person);
      if (trip || order) {
        if (!reserve()) break;
        EscortChanges changes;
        if (trip)
          m_escort.end(item.m_person, item.m_reason, 0, frame.m_actors, m_jobs,
                       item.m_at, changes);
        if (order) m_hunt.end(item.m_person, item.m_at, item.m_reason == 3);
        publishWorld(*slot, item.m_at, changes);
        slot.reset();
      }
      m_exits.pop_back();
    }
    const Id instant = UnixMillis();
    m_escort.step(frame.m_actors, m_jobs, instant, reserve,
                  [&](const EscortChanges& trip) {
                    publishWorld(*slot, instant, trip);
                    slot.reset();
                  });
    // 复用本步已提交的车身、乘员和行人的空间索引。每个非空格与每个实体至多
    // 访问一次，宽阶段只筛候选，命中边界仍按原有距离、高差与遮挡规则精判。
    const auto nearby = [&](Position center, float radius) {
      auto candidates =
          frame.grid().candidates(center, radius, 2 * frame.m_actors.size());
      if (!candidates) throw std::logic_error("incomplete hunt query");
      return std::move(*candidates);
    };
    const auto visible = [&](Position a, Position b) {
      return unobstructed(a, b);
    };
    const auto seated = [&](Id person) { return seat(person) != 0; };
    m_hunt.tick(frame.m_actors, m_jobs, visible, seated, nearby, now,
                [&](const wire::Beast& beast, bool ranged, TimePoint due) {
                  return warn(beast, ranged, due);
                });
    m_hunt.facts(instant, frame.m_actors, m_jobs, reserve, nearby,
                 [&](const std::string& events) {
                   publishWorld(*slot, instant, {}, events);
                   slot.reset();
                 });
  }

  // 让车身与乘员从同一次发布帧进入同一条观察链路。
  void publish(auto& frame) {
    std::map<Id, std::shared_ptr<const wire::VehiclePose>> views;
    for (auto& [key, car] : m_fleet) {
      if (!car.m_truck) continue;
      auto& pose = car.m_pose;
      const auto it = frame.m_actors.find(pose.driver_id());
      pose.set_driver_control(
          it == frame.m_actors.end() ? 0 : it->second.m_foot.m_control);
      views.emplace(key, std::make_shared<const wire::VehiclePose>(pose));
    }
    for (auto& [id, actor] : frame.m_actors) {
      auto& f = actor.m_foot;
      f.m_mapVersion = 2;
      // 单车观察协议优先本车，徒步时显示最近车辆，距离相同按车辆号。
      const auto* car = aboard(id);
      f.m_seat = car ? car->seat(id) : 0;
      if (!car && !views.empty()) {
        const auto distance = [&](const auto& entry) {
          return std::hypot(entry.second->x() - actor.m_position.m_x,
                            entry.second->z() - actor.m_position.m_z);
        };
        car = &m_fleet.at(std::ranges::min_element(views, {}, distance)->first);
      }
      f.m_vehicle = car ? views.at(car->m_pose.vehicle_id()) : nullptr;
      if (!f.m_seat) continue;
      f.m_yaw = car->yaw() / yard::DEG;
      f.m_flags = 0;
      actor.m_position = car->world(m_road.m_seats[f.m_seat - 1]);
      frame.place(actor);
    }
  }

  // 换绑或失联也可在下一次战斗推进前发布，直接带入当前生命的公开字段。
  void publishLife(auto& actor, bool sync_resource = false) const {
    actor.m_motionState = {};
    actor.m_staggerUntilMs = 0;
    const auto it = m_jobs.find(actor.m_binding.m_entity);
    if (it == m_jobs.end() || !it->second.m_view.life_id()) return;
    const auto& job = it->second;
    const auto& view = job.m_view;
    const auto& c = job.m_combat;
    if (sync_resource) actor.m_resource = static_cast<int>(c.m_attributes.m_stamina);
    actor.m_lifeId = view.life_id();
    actor.m_dead = view.dead();
    if (!actor.m_dead && c.staggerEnd() > m_sceneTime)
      actor.m_staggerUntilMs = SceneMillis(c.staggerEnd());
    actor.m_actionId = 0;
    const auto& intent = job.m_intent;
    if (view.dead() || actor.m_foot.m_control || !view.combat_op() ||
        view.combat_op() != intent.op() || view.life_id() != intent.life_id() ||
        actor.m_binding.m_sessionEpoch != job.m_intentSession ||
        !c.m_skill.matches(actor.m_binding, view.life_id(), intent.request_id()) ||
        (!view.attacking() && m_sceneTime >= job.m_nextStrike))
      return;
    actor.m_actionId = view.combat_op();
    auto& state = actor.m_motionState;
    state.m_rootId = intent.contract_id() ? intent.contract_id() : intent.request_id();
    state.m_startMs = SceneMillis(c.m_begin);
    state.m_nextMs = SceneMillis(job.m_firstDue);
    if (c.m_move.m_second)
      state.m_secondMs = SceneMillis(c.m_begin + Milliseconds(c.m_move.m_second));
    state.m_endMs = SceneMillis(job.m_nextStrike);
    state.m_dirX = view.dir_x();
    state.m_dirZ = view.dir_z();
    state.m_aimPitch = view.aim_pitch();
    state.m_combo = view.combo();
    state.m_handKind = view.hand_kind();
    state.m_focused = view.focused();
    state.m_charging = Held(job) && view.attacking() && !job.m_release.request_id();
  }

  // 战斗索引持有生命。位姿和体力由本 Scene 的各项活动提交到相同的角色。
  void syncCombat(CombatSpace& combat, auto& actor) const {
    publishLife(actor, true);
    actor.m_health = combat.syncActor(actor.m_binding, actor.m_position, actor.m_resource);
  }

  // 只冻结全体可控、已停稳的整车。重复请求返回原冻结数据。
  std::string freeze(Id transfer, SpaceId destination, const auto& actors) {
    if (frozen() && m_delivery.m_pose.transfer_id() == transfer &&
        m_delivery.m_pose.destination() == destination)
      return snapshot();
    const auto epoch = std::chrono::duration_cast<Milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    // 当前阶段禁止按旧单车调度带走仍有履约关系或正在交锋的成员。
    if (m_delivery.m_truck) {
      for (auto member : m_delivery.m_pose.occupants()) {
        const auto it = m_jobs.find(member);
        if (member && it != m_jobs.end() &&
            (m_escort.team(member) ||
             it->second.m_pvp > static_cast<Id>(epoch)))
          throw std::invalid_argument("escort or contact still active");
      }
    }
    if (!m_delivery.m_truck || m_delivery.m_cargoPending || !transfer ||
        !destination || destination == m_space ||
        !m_delivery.m_pose.driver_id() || frozen() ||
        !m_delivery.m_pose.stopped())
      throw std::invalid_argument("vehicle must be stopped with driver");
    for (auto id : m_delivery.m_pose.occupants())
      if (id && (!actors.contains(id) || actors.at(id).m_foot.m_control))
        throw std::invalid_argument("passenger is not controllable");
    m_delivery.revoke();
    m_delivery.m_pose.set_transfer_id(transfer);
    m_delivery.m_pose.set_destination(destination);
    m_delivery.m_pose.set_transfer_state(1);
    m_delivery.m_pose.set_parked(true);
    return snapshot();
  }

  // 操作号一致才可回滚或移除源车。目标接管不共享源场物理对象。
  void finish(Id transfer, bool remove) {
    if (!m_delivery.m_truck) {
      if (m_delivery.m_reservation &&
          m_delivery.m_reservation->transfer_id() == transfer)
        m_delivery.m_reservation.reset();
      return;
    }
    if (m_delivery.m_pose.transfer_id() != transfer || !frozen()) {
      if (!remove && m_delivery.m_pose.transfer_id() == transfer &&
          m_delivery.m_pose.transfer_state() == 3)
        return;
      throw std::invalid_argument("stale vehicle transfer");
    }
    if (remove) {
      m_delivery.m_pose.Clear();
      m_delivery.m_departed = true;
      m_delivery.m_truck.reset();
    } else {
      m_delivery.revoke();
      m_delivery.m_pose.set_transfer_state(3);
    }
  }

  // 装配交接或本场存档。在成功创建新的 Jolt 车身之前不碰已有场景。
  void install(const std::string& bytes, const auto& actors, bool arrival,
               bool additional = false) {
    wire::VehiclePose car;
    if (!car.ParseFromString(bytes) || !car.vehicle_id() || !car.cargo_id() ||
        (additional
             ? (arrival || m_fleet.contains(car.vehicle_id()) ||
                car.cargo_id() == CARGO || car.transfer_state() == 1)
             : (car.vehicle_id() != VEHICLE || car.cargo_id() != CARGO)) ||
        car.cargo_half() < 0 || car.cargo_kg() != (car.cargo_half() + 1) / 2 ||
        ((car.cargo_count() > 0) != (car.cargo_kg() > 0)) ||
        (car.cargo_count() && (!car.owner_id() || !car.cargo_version())) ||
        !car.control_version() || car.occupants_size() != 4 ||
        car.wheel_omega_size() != 4 || car.driver_id() != car.occupants(0) ||
        car.gear() < -1 || car.gear() > 5 ||
        !m_road.walkable({car.x(), car.y(), car.z()}, 0))
      throw std::invalid_argument("invalid truck snapshot");
    if (additional) {
      for (const auto& [id, other] : m_fleet)
        if (other.m_pose.cargo_id() == car.cargo_id())
          throw std::invalid_argument("duplicate vehicle cargo");
    }
    if (arrival && m_delivery.m_truck &&
        m_delivery.m_pose.transfer_id() == car.transfer_id() &&
        m_delivery.m_pose.transfer_state() == 2)
      return;
    if (arrival
            ? (m_delivery.m_truck || !car.transfer_id() ||
               car.destination() != m_space ||
               (m_delivery.m_reservation &&
                m_delivery.m_reservation->transfer_id() != car.transfer_id()) ||
               car.transfer_state() != 1 || !car.stopped())
            : car.space_id() != m_space)
      throw std::invalid_argument("incorrect vehicle destination");
    std::set<Id> members;
    for (auto id : car.occupants())
      if (id &&
          (!members.insert(id).second || !actors.contains(id) || seat(id)))
        throw std::invalid_argument("invalid vehicle members");
    if (arrival) {
      for (const auto& [id, actor] : actors)
        if (!members.contains(id) && actor.m_foot.m_control < 2 &&
            touches(car, actor.m_position))
          throw std::invalid_argument("vehicle destination occupied");
      car.set_transfer_state(2);
      car.set_space_id(m_space);
      car.set_driver_control(0);
    }
    Chassis s = DecodeChassis(car);
    auto truck = std::make_unique<Truck>(m_road, &s);
    truck->payload(car.cargo_half() * .5f);
    auto& unit = m_fleet.try_emplace(car.vehicle_id(), m_road).first->second;
    m_regions.resetVehicle(car.vehicle_id());
    unit.m_angular = {};
    unit.m_rebuild = false;
    unit.m_truck = std::move(truck);
    unit.m_reservation.reset();
    unit.m_departed = false;
    unit.m_pose = std::move(car);
    unit.m_still = unit.m_pose.stopped() ? VehicleUnit::STOP_TICKS : 0;
    unit.revoke();
  }

  // 暂存的接管镜像只含生命，无动作或限时状态。首次业务装载前不开放新技能。
  std::string exportState(Id id) const {
    const auto it = m_jobs.find(id);
    if (it == m_jobs.end()) return {};
    const auto& job = it->second;
    if (!job.m_view.life_id())
      return job.m_restore ? job.m_restore->SerializeAsString() : std::string{};
    checkpoint::GodogsState state;
    state.set_character(id);
    state.set_life(job.m_view.life_id());
    state.set_hp(job.m_view.hp());
    state.set_healed_total(job.m_healedTotal);
    state.set_saved_ms(UnixMillis());
    return state.SerializeAsString();
  }

  void importState(Id id, const std::string& bytes) {
    auto& job = m_jobs[id];
    if (job.m_view.life_id()) throw std::logic_error("cannot replace active actor");
    job.m_restore = ParseState(id, bytes);
  }

  // 同一检查点原子保留兽群与合同状态，包括尚未核对旧代的恢复窗口。
  void saveHunt(checkpoint::SpaceImage& image) const {
    m_hunt.save(image);
    auto* world = image.mutable_godogs_world();
    m_escort.save(*world);
    world->set_last_event_ms(m_lastHunt);
  }

  // 可靠日志可能晚于检查点，恢复后第一次装载再核对已提交的终态。
  void restoreHunt(const checkpoint::SpaceImage& image) {
    m_hunt.restore(image);
    m_escort.install(image.godogs_world());
    m_lastHunt = image.godogs_world().last_event_ms();
    m_worldReady = false;
    const auto& data = image.godogs_world().recovery_json();
    if (!data.empty()) loadWorld(data);
  }

  // 首代开场没有角色或检查点也立即装载。接管时以已恢复的现场为准，
  // 只有权威成员名单完成核对以后，缺席才可解释为真正离场。
  void activateWorld(const std::string& data, const auto& actors,
                     bool reconciled = false) {
    if (!m_worldReady) {
      if (data.empty() && m_sites.empty()) return;
      loadWorld(data);
    }
    const auto at = UnixMillis();
    const auto inspect = [&](Id person, Id contract) {
      const auto it = actors.find(person);
      const bool absent = it == actors.end();
      const bool down = m_recoveredDeaths.contains(person);
      if (!down && (absent ? !reconciled : it->second.m_foot.m_control != 4))
        return;
      m_exits.push_back(
          {person, contract, m_hunt.activeOrder(person), at, down ? 3 : 1});
    };
    m_escort.visitMembers(inspect);
    const auto hunter = m_hunt.hunter();
    if (hunter && !m_escort.contract(hunter)) inspect(hunter, 0);
    m_recoveredDeaths.clear();
    // 先处理死亡，不能因同队雇主也缺席而先把已死亡护卫算成正常随行。
    std::stable_partition(m_exits.begin(), m_exits.end(),
                          [](const auto& exit) { return exit.m_reason != 3; });
  }

  // 所有新场和已有场景均从同一个内部视图取代次，不等待任何玩家刷新。
  void loadWorld(const std::string& data) {
    const auto root = YAML::Load(data);
    if (root["ok"].as<int>(0) != 1 || root["pending"].as<int>(1) ||
        !root["animals"].IsSequence() || !root["escort"].IsSequence())
      throw std::invalid_argument("Godogs recovery incomplete");
    checkpoint::GodogsWorld current;
    ReadWorld(root, current);
    wire::MiningReply state;
    std::set<int> kinds;
    for (const auto& animal : root["animals"]) {
      auto* row = state.add_beasts();
      ReadInventory(animal, *row);
      if (row->kind() < 1 || row->kind() > 4 ||
          !kinds.insert(row->kind()).second ||
          row->entity_id() != 900000000 + m_space * 10 + row->kind())
        throw std::invalid_argument("invalid Godogs encounter");
    }
    if (kinds.size() != 4)
      throw std::invalid_argument("missing Godogs encounter");
    if (const auto down = root["downed"])
      for (const auto& member : down) m_recoveredDeaths.insert(member.as<Id>());
    m_hunt.recover(current, state);
    m_escort.recover(current);
    m_lastHunt = std::max(m_lastHunt, current.last_event_ms());
    m_worldReady = true;
  }

  // 移除实体或更换实体代次时立即丢弃旧场景状态，同步解除该角色的车仓占用。
  // 同代换连接只调用 interrupt，不能借重连恢复体力、冷却或清除失衡。
  void discardActor(Id id) {
    if (!m_jobs.contains(id)) return;
    release(id);
    m_jobs.erase(id);
  }

  // 移动、失联和转场都会使连续作业失效。原号重放不能复用已失去的时间。
  void interrupt(Id id, const char* reason = "动作已中断，请重新开始",
                 Id source = 0) {
    if (auto it = m_jobs.find(id); it != m_jobs.end()) {
      auto& job = it->second;
      abandonBuffered(job, reason, source);
      if (job.m_intent.request_id()) {
        if (job.m_view.attacking() || job.m_view.combat_op() == 31 ||
            job.m_view.combat_op() == 43)
          abortCurrent(job, reason, source);
        closeAction(job);
      }
      if (job.m_request) job.m_cancelled = job.m_request;
      job.m_request = 0;
      job.m_combat.m_skill.cancel();
      job.m_combat.clearProtection();
      job.m_view.set_mining(false);
      job.m_view.set_picking(false);
      if (job.m_view.attacking()) {
        job.m_view.clear_combat_op();
        job.m_combat.m_forwardSteps=0;
        job.m_combat.m_sword = {};
        job.m_nextStrike=m_sceneTime;
      }
      job.m_view.set_attacking(false);
      job.m_view.set_claiming(false);
      job.m_view.set_guarding(false);
      // 收势仍沿用起手时的纵横标记，直至动作播完。
      if (job.m_view.combat_op() != 30 && job.m_view.combat_op() != 40 &&
          job.m_view.combat_op() != 41)
        job.m_view.clear_focused();
      if (job.m_view.combat_op()==43 || job.m_view.combat_op()==31) {
        job.m_combat.m_forwardSteps=0;
        job.m_view.clear_combat_op();
      }
    }
  }

  // 仅当前绑定可读取同一角色上一次成功安装的私人视图。位置、攻击、生命和时点
  // 从当前 Scene 构造。缓存中没有曾被过滤的货物，靠近时仍需后台刷新补齐。
  std::string cached(EntityBinding who, const auto& frame, const wire::MiningRequest& req) const {
    wire::MiningReply out;
    out.set_request_id(req.request_id());
    const auto found = m_jobs.find(who.m_entity);
    const auto& actor = frame.m_actors.at(who.m_entity);
    if (actor.m_binding != who || actor.m_foot.m_control || found == m_jobs.end())
      return out.SerializeAsString();
    const auto& job = found->second;
    if (!job.m_inventory || job.m_reader != who ||
        job.m_inventory->life_id() != job.m_view.life_id()) return out.SerializeAsString();
    out = *job.m_inventory;
    out.set_request_id(req.request_id());
    out.clear_scene_facts();
    decltype(job.m_targets) ignored;
    filterNearby(out, job.m_view, who.m_entity, actor.m_position, ignored);
    projectVitals(out, job, actor.m_position, m_sceneTime);
    appendActors(out, frame, who, job);
    return out.SerializeAsString();
  }

  // 后台查询仅更新已有视图的非战斗部分，不能释放写请求或推进攻击。
  std::string preview(EntityBinding who, const auto& frame, const wire::MiningRequest& req,
                      const std::string& state) {
    wire::MiningReply miss, proof;
    miss.set_request_id(req.request_id());
    const Id id = who.m_entity;
    const auto& actors = frame.m_actors;
    const auto found = actors.find(id);
    if (!who.valid() || req.op()!=0 || !req.request_id() || found==actors.end() ||
        found->second.m_binding!=who || found->second.m_foot.m_control ||
        !m_jobs.contains(id) || !state.starts_with("view") ||
        !proof.ParseFromArray(state.data()+4,state.size()-4) || proof.ok()!=1 ||
        proof.request_id()!=req.request_id() || proof.space_id()!=m_space ||
        !proof.market_time_ms() || proof.scene_facts().empty())
      return miss.SerializeAsString();

    auto& job = m_jobs.at(id);
    const auto& view = job.m_view;
    const auto now = m_sceneTime;
    if (!job.m_inventory || job.m_reader != who || job.m_pending ||
        job.m_claimPending || job.m_refreshLoadout || job.m_refreshSupplies ||
        !m_worldReady || job.m_registration ||
        job.m_seenAt > proof.market_time_ms() ||
        view.life_id() != proof.life_id())
      return miss.SerializeAsString();
    const auto& saved = *job.m_inventory;
    if (saved.scene_facts() != proof.scene_facts() ||
        saved.life_id() != proof.life_id() ||
        (saved.hp() == 0) != (proof.hp() == 0) ||
        (proof.hp() == 0 && saved.held_id()) ||
        saved.receipt_id() != proof.receipt_id() ||
        saved.price_version() != proof.price_version() ||
        saved.cargo_version() != proof.cargo_version() ||
        saved.owner_id() != proof.owner_id() ||
        saved.vehicle_space_id() != proof.vehicle_space_id() ||
        saved.locked() != proof.locked() || saved.mastery_size() != 4 ||
        proof.mastery_size() != 4 ||
        !std::equal(saved.mastery().begin(), saved.mastery().end(),
                    proof.mastery().begin()))
      return miss.SerializeAsString();

    // 单独保留该角色业务版本。即使投影滞后，也不能反向安装旧生命和装备内弹量。
    auto out = saved;
    out.set_request_id(req.request_id());
    out.set_market_time_ms(proof.market_time_ms());
    out.set_mine_left(proof.mine_left());
    out.set_mine_wait_ms(proof.mine_wait_ms());
    out.set_hunt_status(proof.hunt_status());
    out.set_hunt_id(proof.hunt_id());
    out.set_hunt_until(proof.hunt_until());
    out.set_hunt_ready(proof.hunt_ready());
    out.set_hunt_note(proof.hunt_note());
    out.set_bounty(proof.bounty());
    out.mutable_beasts()->Swap(proof.mutable_beasts());
    out.mutable_market_boxes()->Swap(proof.mutable_market_boxes());
    const auto p = found->second.m_position;
    if (!currentRemains(p,!view.dead() && !seat(id),saved,proof,out)) return miss.SerializeAsString();
    decltype(job.m_targets) targets;
    filterNearby(out,view,id,p,targets);
    if (targets!=job.m_targets) return miss.SerializeAsString();
    job.m_seenAt = proof.market_time_ms();
    remember(job,who,out);
    out.clear_scene_facts();
    projectVitals(out,job,p,now);
    appendActors(out,frame,who,job);
    return out.SerializeAsString();
  }

  // 资格请求没有持久结果。已决定操作只合入权威实物数量和可见动作。
  std::string applyCommand(EntityBinding who, auto& frame,
                           const wire::MiningRequest& req, const std::string& state,
                           CombatSpace& combat, SpaceRules& rules, Id account, Id epoch) {
    wire::MiningReply out;
    const auto& actors = frame.m_actors;
    const Id id = who.m_entity;
    const auto& actor = actors.at(id);
    if (actor.m_binding != who || actor.m_foot.m_control)
      throw std::invalid_argument("not controllable");
    auto& job = m_jobs[id];
    auto& view = job.m_view;
    if (account) job.m_account = account;
    job.m_epoch = epoch;
    view.set_entity_id(id);
    const auto op = req.op();
    int affected = 0;
    const bool skill = IsSkillOp(op);
    if (skill)
      return skillIntent(frame, actor, job, req, combat, rules);
    // 原单查询在资格阶段前命中，旧号永远不再执行合同动作。
    wire::MiningReply old_order;
    const bool replay = state.empty() && op >= 37 && op <= 39 &&
                        RecallCombat(id, req, old_order);
    const bool registration = op == 35 || op == 36 || op == 48;
    // 登记是否首次成功由资产原单明确返回。历史索引的近似命中不能用来拒绝登记。
    const bool retry_registration =
        registration && state.empty() && job.m_registration &&
        job.m_registration->SerializeAsString() == req.SerializeAsString();
    const bool reconcile =
        retry_registration || (job.m_registration && (op == 0 || op == 11));
    if (!skill && state.empty() && op && op != 11 && op != 12)
      RememberBusinessId(id,req.request_id());
    const auto now = m_sceneTime;
    const auto p = actor.m_position;
    const auto near = [&](const char* site) {
      return Within(p, m_sites.at(site), 3);
    };
    const auto progress = [&] { fillProgress(out,job,now); };
    if (state.empty()) {
      out.set_request_id(req.request_id());
      out.set_space_id(m_space);
      out.set_op(op);
      bool valid = !seat(id) && !(actor.m_foot.m_flags & (8 | 16));
      const bool stopped =
          m_delivery.m_truck && !frozen() && m_delivery.m_pose.stopped();
      // 只有 Scene 能产生位置、接触和在场事实。客户端只提交意图及看到的代次。
      const auto finish = [&] { return out.SerializeAsString(); };
      const auto facts = [&] {
        if (skill || op == 12) return;
        std::string row =
            "{\"life\":" + std::to_string(req.life_id()) +
            ",\"contract\":" + std::to_string(req.contract_id()) +
            ",\"remains\":" + std::to_string(req.remains_id()) +
            ",\"x\":" + std::to_string(p.m_x) +
            ",\"z\":" + std::to_string(p.m_z) +
            ",\"qty\":" + std::to_string(req.qty()) +
            ",\"kind\":" + std::to_string(req.kind()) +
            ",\"pvp_until\":" + std::to_string(job.m_pvp) +
            ",\"actual\":" + std::to_string(affected) +
            ",\"instant\":" + std::to_string(UnixMillis()) +
            ",\"reconcile\":" + (reconcile ? "1" : "0") +
            ",\"world\":1,\"bootstrap\":" + (m_worldReady ? "0" : "1") +
            ",\"hits\":[],\"actors\":[],\"hunt\":[]}";
        out.set_scene_facts(std::move(row));
      };
      // 实时回执沿用当前库存投影。只有已确认的资产记录才能改变可用余额。
      const auto receipt_view = [&](const wire::MiningReply& receipt) {
        wire::MiningReply current;
        if (!current.ParseFromString(cached(who, frame, req)))
          throw std::logic_error("invalid escort view");
        current.set_request_id(req.request_id());
        current.set_op(op);
        current.set_ok(1);
        current.set_space_id(m_space);
        current.set_receipt_id(receipt.receipt_id());
        current.set_receipt_op(op);
        current.set_receipt_qty(receipt.receipt_qty());
        current.set_receipt_at_ms(receipt.receipt_at_ms());
        current.clear_receipt_paid();
        current.clear_receipt_price();
        current.clear_receipt_items();
        current.clear_receipt_prices();
        current.clear_receipt_box();
        current.clear_receipt_cargo();
        current.clear_receipt_owner();
        current.clear_receipt_goods_owner();
        current.clear_receipt_since_ms();
        current.clear_receipt_version();
        current.set_receipt_balance(current.balance());
        current.set_scene_facts("escort");
        return current.SerializeAsString();
      };
      if (replay) {
        if (old_order.ok() == 1 && old_order.receipt_id())
          return receipt_view(old_order);
        affected = old_order.receipt_qty();
        out.set_ok(old_order.ok());
        out.set_reason(old_order.reason());
        facts();
        return out.SerializeAsString();
      }
      if (op == 0 || op == 11) {
        facts();
        out.set_ok(1);
        return out.SerializeAsString();
      }
      const bool live = view.life_id() && req.life_id() == view.life_id() && !view.dead();
      if (!live && op != 12 && op != 32) {
        valid = false;
        facts();
        out.set_reason("生命状态已变化，请等待同步");
        return finish();
      }
      if ((view.attacking() && op != view.combat_op() && op != 12 && op!=31) ||
          (view.combat_op() == 31 && op != 31) ||
          (view.combat_op()==43 && op!=43 && op!=31 && op!=12) ||
          (job.m_combat.m_buffs.active(CombatBuff::Stagger, now) && op!=12 && op!=31 && op!=32)) {
        valid=false;
        out.set_reason("当前动作尚未结束");
        facts();
        return finish();
      }
      switch (op) {
        case 32:
          valid = view.dead() && req.life_id() == view.life_id();
          if (!valid) out.set_reason("当前生命无需复活");
          break;
        case 33:
          valid &= !view.carrying();
          if (!valid) out.set_reason("请空手在遗物旁站稳");
          break;
        case 34: {
          valid &= !job.m_claimPending && !view.carrying() &&
                   !view.hand_kind() && !(actor.m_foot.m_flags & 4) &&
                   canClaim(id, p, req.target_owner(), req.target_version());
          if (valid && !req.finish() && !job.m_request && !job.m_pending &&
              req.request_id() != job.m_cancelled) {
            job.m_request = req.request_id();
            job.m_claimVersion = req.target_version();
            job.m_claimOwner = req.target_owner();
            job.m_started = now;
            job.m_swingDuration = CLAIM_MS;
            view.set_claiming(true);
            view.set_guarding(false);
            view.set_combat_id(job.m_request);
          }
          valid &= view.claiming() && job.m_request == req.request_id() &&
                   req.target_version() == job.m_claimVersion && req.target_owner() == job.m_claimOwner;
          if (valid && (!req.finish() || now - job.m_started < Milliseconds(CLAIM_MS))) {
            out.set_ok(2);
            out.set_reason("正在夺车");
            progress();
            return out.SerializeAsString();
          }
          if (job.m_request == req.request_id()) interrupt(id);
          if (!valid) out.set_reason("夺车已中断，请空手在野外空驾驶位的车门旁站稳");
          break;
        }
        case 35:
        case 36:
          valid = !frozen() && m_worldReady;
          if (valid && op == 36 && !retry_registration &&
              !m_escort.recruiting(req.contract_id(), UnixMillis())) {
            valid = false;
            out.set_reason("护送名额已变化，请刷新");
          }
          break;
        case 37:
        case 38:
        case 39: {
          valid = !frozen() && m_worldReady && m_worldEpoch;
          if (!valid) break;
          CombatSlot slot;
          if (!slot) {
            valid = false;
            out.set_reason("护送记录暂不可用，请稍后重试");
            break;
          }
          EscortChanges changes;
          const Id at = UnixMillis();
          affected =
              m_escort.command(id, req, actors, m_jobs, at, changes, out);
          valid = affected > 0;
          if (valid) {
            // 直接按原角色请求号提交，不产生另一张世界单。重发沿用热缓存或原单。
            wire::MiningReply receipt;
            receipt.set_space_id(m_space);
            receipt.set_request_id(req.request_id());
            receipt.set_op(op);
            receipt.set_ok(1);
            receipt.set_market_time_ms(at);
            receipt.set_receipt_id(req.request_id());
            receipt.set_receipt_op(op);
            receipt.set_receipt_at_ms(at);
            receipt.set_receipt_qty(affected);
            receipt.set_scene_facts(
                "{\"world\":1,\"instant\":" + std::to_string(at) +
                ",\"life\":" + std::to_string(req.life_id()) +
                ",\"contract\":" + std::to_string(req.contract_id()) +
                ",\"remains\":" + std::to_string(req.remains_id()) +
                ",\"actual\":" + std::to_string(affected) + changes.facts() +
                ",\"practice\":[],\"hunt\":[],\"hits\":[],\"actors\":[]}");
            slot.publish(m_space, job.m_epoch, job.m_account, id,
                         actor.m_binding.m_sessionEpoch, req, receipt);
            return receipt_view(receipt);
          }
          break;
        }
        case 1: case 15: case 19: case 46: case 47: case 48:
          valid &= near("tool") && !view.carrying();
          break;
        case 16: case 17: case 18:
          valid = !seat(id) && !(actor.m_foot.m_flags & 8) && !view.carrying();
          break;
        case 2: valid &= near("dealer"); break;
        case 3:
          valid &= near("dealer") && !m_delivery.m_truck &&
                   !m_delivery.m_reservation;
          for (const auto& [other, a] : actors) {
            if (a.m_foot.m_control < 2 &&
                std::abs(a.m_position.m_x - m_road.m_start.m_x) < .5f*m_road.m_width + yard::RADIUS &&
                std::abs(a.m_position.m_z - m_road.m_start.m_z) < .5f*m_road.m_length + yard::RADIUS)
              valid = false;
          }
          break;
        case 4:
          valid &= !view.carrying() && !(actor.m_foot.m_flags & 4) &&
                   view.hand_kind()<=3 && job.m_tool && req.tool_id() == job.m_tool && req.slot() == job.m_slot &&
                   req.qty() == 1 &&
                   req.request_id() != job.m_cancelled &&
                   reaches(actor, req.hit_x(), req.hit_y());
          // 失效、已完成或换场后的收镐只能查询原决定，不能由收镐创建新作业。
          if (valid && !req.finish() && !job.m_request) {
            job.m_request = req.request_id();
            job.m_started = now;
            job.m_swingDuration = job.m_duration;
            view.set_hit_x(req.hit_x());
            view.set_hit_y(req.hit_y());
            view.set_swing_id(req.request_id());
            view.set_mining(true);
          }
          valid &= view.mining() && job.m_request == req.request_id() &&
                   req.hit_x() == view.hit_x() && req.hit_y() == view.hit_y();
          if (valid && (!req.finish() || now - job.m_started < Milliseconds(job.m_swingDuration))) {
            out.set_ok(2);
            out.set_reason("正在挥镐");
            progress();
            return out.SerializeAsString();
          }
          if (job.m_request == req.request_id()) interrupt(id);
          break;
        case 5:
        case 6: break;
        case 7:
        case 8:
          valid &= stopped && Within(p, m_delivery.world({0, 0, -2.78f}), 3);
          break;
        case 9: valid &= near("delivery"); break;
        case 10:
          valid &= near("delivery") && stopped &&
                   Within({m_delivery.m_pose.x(), 0, m_delivery.m_pose.z()},
                          m_road.m_start, 8);
          break;
        case 12:
          if (job.m_intent.request_id() || job.m_buffer.request_id()) {
            out.set_reason("作业取消不能撤回战斗动作");
            return out.SerializeAsString();
          }
          valid = !job.m_request || job.m_request == req.request_id();
          if (valid) interrupt(id);
          out.set_reason(valid ? "作业已停止" : "作业已变化");
          progress();
          break;
        case 13:
        case 14:
          valid = m_delivery.m_truck && !frozen();
          break;
        case 21: case 22: case 23: case 24:
        case 25: case 26: case 27: case 28: {
          const auto site = req.site_id();
          valid &= m_road.m_stands.contains(site) && reachable(p, site);
          if (!valid) {
            out.set_reason("请在箱旁站稳，确认车身没有挡住操作位置");
            if (op == 25 && job.m_request == req.request_id()) interrupt(id);
            break;
          }
          const auto at = m_road.m_stands.at(site);
          if (op != 21 && view.carrying()) {
            valid = false;
            out.set_reason("请先放下手中的周转箱");
            break;
          }
          if (op == 21 && m_delivery.m_truck) {
            for (const auto& door : m_road.m_doors)
              if (Within(at, m_delivery.world(door), 1.1f)) valid = false;
            if (!valid) out.set_reason("车门挡住了托架，请挪车");
          }
          if (op == 24) {
            valid = stopped &&
                    req.target_cargo() == m_delivery.m_pose.cargo_id() &&
                    Within(at, m_delivery.world({0, 0, -2.78f}), 8.f);
            if (!valid) out.set_reason("请将车停稳，车尾距营业箱不超过 8 米");
          }
          if (op != 25) break;
          const auto target = job.m_targets.find(site);
          valid = !view.carrying() && !(actor.m_foot.m_flags & 4) &&
                  req.request_id() != job.m_cancelled &&
                  target != job.m_targets.end() &&
                  target->second == std::pair{req.box_id(), req.placement_id()};
          for (const auto& [other, active] : m_jobs) {
            if (other != id && active.m_view.picking() &&
                active.m_view.market_site() == site) {
              valid = false;
              out.set_reason("有人正在撬锁");
            }
          }
          // 只占用同一把锁，不冻结销售。放置代次与库存版本分开，
          // 其他人先成交一部分时，撬锁可继续争夺余货。
          if (valid && !req.finish() && !job.m_request) {
            job.m_request = req.request_id();
            job.m_started = now;
            job.m_swingDuration = PICK_MS;
            job.m_placement = req.placement_id();
            view.set_market_site(site);
            view.set_picking(true);
            view.set_swing_id(req.request_id());
          }
          valid &= view.picking() && view.market_site() == site &&
                   job.m_placement == req.placement_id() &&
                   job.m_request == req.request_id();
          if (valid && (!req.finish() ||
                        now - job.m_started < Milliseconds(PICK_MS))) {
            out.set_ok(2);
            out.set_reason("正在撬锁");
            progress();
            return out.SerializeAsString();
          }
          if (job.m_request == req.request_id()) interrupt(id);
          if (!valid && out.reason().empty())
            out.set_reason("撬锁已中断或箱子已变化，请到箱旁重新开始");
          break;
        }
        default: valid = false;
      }
      if (op == 3 || op == 7 || op == 8 || op == 10 || op == 13 || op == 14 || op == 24 || op == 34)
        valid &= !m_delivery.m_cargoPending;
      if (!valid && op == 24 && out.reason().empty())
        out.set_reason("车仓正在操作，请刷新后重新确认");
      if (valid && registration && job.m_registration && !retry_registration) {
        valid = false;
        out.set_reason("前次登记正在核对，请先刷新");
      }
      if (valid && op == 34 && m_escort.allied(id, req.target_owner())) {
        // 在夺车决定外发前预留解约事件，车权回执丢失时由下一份资产视图核对。
        job.m_claimEscort.emplace();
        if (!*job.m_claimEscort) {
          job.m_claimEscort.reset();
          valid = false;
          out.set_reason("护送记录暂不可用，请稍后重试");
        }
      }
      if (valid && op != 12) {
        if (op != 4) interrupt(id);
        if (registration && !retry_registration) job.m_registration = req;
        if (op == 34) {
          job.m_claimPending = req.request_id();
          job.m_claimLife = req.life_id();
        }
        job.m_refreshSupplies |= job.m_pendingSupply;
        job.m_pendingSupply = op == 46 ? SupplyMask(req.kind()) : 0;
        job.m_actionBeforeOrder = view.action_id();
        job.m_pending = req.request_id();
        job.m_pendingOp = op;
        job.m_until = now + Milliseconds(4000);
        if (op == 3 || op == 7 || op == 8 || op == 10 || op == 13 || op == 14 || op == 24 || op == 34) {
          m_delivery.m_cargoPending = id;
          m_delivery.m_holdStill = op != 13 && op != 14;
        }
      }
      facts();
      out.set_ok(valid ? 1 : 0);
      return out.SerializeAsString();
    }
    if (!out.ParseFromString(state) || out.request_id()!=req.request_id() || out.op()!=op)
      throw std::invalid_argument("invalid result");
    const bool reserved = op && job.m_pending == req.request_id() && job.m_pendingOp == op;
    const bool new_life = !view.life_id() || out.life_id() > view.life_id();
    const bool loadout = new_life || (reserved && ChangesLoadout(op)) ||
                         (op == 0 && job.m_refreshLoadout);
    const unsigned supplies = op == 0    ? job.m_refreshSupplies
                              : reserved ? job.m_pendingSupply
                                         : 0;
    if (reserved) release(id);
    if (out.space_id() == m_space && out.life_id())
      installWorld(id, req, out, actors);
    if (out.space_id() != m_space || !out.life_id() || out.life_id() < view.life_id() ||
        (!new_life && out.market_time_ms() < job.m_seenAt) ||
        (!new_life && view.dead() != (out.hp() == 0))) {
      // 只返回原单结果，不让迟到的投影成为客户端采纳的背包/角色快照。
      if (reserved && ChangesLoadout(op) && !view.dead()) job.m_refreshLoadout = true;
      if (reserved && !view.dead()) job.m_refreshSupplies |= supplies;
      out.clear_scene_facts();
      out.clear_market_boxes();
      out.clear_remains();
      out.clear_contracts();
      out.clear_actors();
      out.clear_bag_max_slots();
      out.clear_tools();
      if (op == 0) return cached(who, frame, req);
      projectVitals(out, job, p, now);
      return out.SerializeAsString();
    }
    const bool reborn = view.life_id() && new_life;
    job.m_seenAt = out.market_time_ms();
    if (new_life) {
      if (reborn) {
        interrupt(id);
        view.Clear();
        view.set_entity_id(id);
        job.m_combat = {};
        job.m_nextStrike = {};
      }
      const int health = restoredHealth(job, who.m_entity, out);
      combat.beginLife(who, health);
      view.set_life_id(out.life_id());
      view.set_hp(health);
      view.set_dead(health == 0);
      view.set_hit_id(out.last_hit());
      view.set_hit_result(out.received_result());
      view.set_hit_from_x(out.hit_x_cm()*.01f);
      view.set_hit_from_z(out.hit_z_cm()*.01f);
      job.m_pvp = out.pvp_until();
      job.m_healUntil = {};
      if (reborn && !view.dead()) {
        auto restored = actor;
        vacate(id);
        restored.m_position = nearbyGround(actors, id, {25,0,14});
        restored.m_foot.m_seat = 0;
        restored.m_foot.m_flags = 0;
        restored.m_motion = {};
        frame.place(restored);
      }
    }
    // 所有跨角色受击已在所属场景生效。结果行只读，尤其不能从 actors 重放伤害。
    out.clear_actors();
    clockCombat(job,now);
    filterNearby(out,view,id,actors.at(id).m_position,job.m_targets);
    installPractice(job,out);
    remember(job,who,out);
    out.clear_scene_facts();
    if (view.picking()) {
      const auto seen = job.m_targets.find(view.market_site());
      if (seen == job.m_targets.end() ||
          seen->second.second != job.m_placement) interrupt(id);
    }
    // 购买的补给只安装对应库存。在途射击已扣除的装填量、另一种补给
    // 和正在进行的动作均属于现场，不能被这次购买携带的旧视图覆盖。
    if (supplies && !view.dead()) {
      if (supplies & AMMO) job.m_combat.m_spare = out.ammo();
      if (supplies & MEDICINE) job.m_combat.m_medicine = out.medicine();
      job.m_refreshSupplies &= ~supplies;
    }
    if (loadout) {
      job.m_refreshSupplies = 0;
      job.m_refreshLoadout = false;
      installLoadout(job, out);
    } else if (view.hand_kind() >= 4 && out.mastery_size() == 4) {
      job.m_combat.m_attributes.m_mastery = job.m_scores[std::min(view.hand_kind(), 7) - 4];
    }
    projectVitals(out, job, actors.at(id).m_position, now);
    // 业务受理后已出招时，迟到的回执只更新业务字段，不替换动作表现。
    if (out.ok() == 1 && reserved && !view.dead() && !view.combat_op() &&
        job.m_actionBeforeOrder == view.action_id()) {
      int rare = 0;
      if (op == 4)
        for (int i = 1; i < out.receipt_items_size() && i < 4; ++i)
          if (out.receipt_items(i)) rare |= 1 << i;
      view.set_rare_mask(rare);
      view.set_market_site(op >= 21 && m_road.m_stands.contains(req.site_id())
                               ? req.site_id() : 0);
      view.set_action(op);
      view.set_action_id(req.request_id());
    }
    installVehicle(out, job, id, p, frame);
    appendActors(out,frame,who,job);
    return out.SerializeAsString();
  }

 private:
  static constexpr unsigned AMMO = 1;      // 备用弹药，不含已装填部分。
  static constexpr unsigned MEDICINE = 2;  // 随身恢复品。

  // 仅在同一种补给的在途购买与消耗之间建立互斥。
  static unsigned SupplyMask(int kind) {
    return kind == 6 ? AMMO : kind == 7 ? MEDICINE : 0;
  }

  // 涉及手持槽、护甲或搬运姿态的操作才安装整套配装。
  static bool ChangesLoadout(int op) {
    return (op >= 4 && op <= 9) || (op >= 16 && op <= 18) || op == 21 ||
           op == 27 || op == 32 || op == 33;
  }

  void installLoadout(auto& job, const wire::MiningReply& out) {
    auto& view = job.m_view;
    const Id id = view.entity_id();
    view.set_first_kind(0);
    view.set_second_kind(0);
    view.set_hand_kind(0);
    const auto previous_equipped = job.m_combat.m_equipped;
    const auto previous_tool = job.m_tool;
    const auto previous_slot = job.m_slot;
    job.m_tool = 0;
    job.m_slot = 0;
    job.m_duration = 0;
    auto& c=job.m_combat;
    c.m_equipped=0;
    c.m_attributes.m_mastery=0;
    c.m_loaded=0;
    c.m_capacity=0;
    c.m_spare=out.ammo();
    c.m_medicine=out.medicine();
    c.m_attributes.m_armorKind=0;
    for (const auto& tool : out.tools()) {
      if (tool.slot()==4) c.m_attributes.m_armorKind=tool.kind();
      if (tool.slot() == 1) view.set_first_kind(tool.kind());
      if (tool.slot() == 2) view.set_second_kind(tool.kind());
      if (!tool.slot() || tool.slot() != out.active_slot()) continue;
      view.set_hand_kind(tool.kind());
      if (tool.kind()>=4) {
        c.m_equipped=tool.tool_id();
        c.m_loaded=tool.loaded();
        c.m_capacity=tool.capacity();
        job.m_slot=tool.slot();
        if (out.mastery_size()==4)
          c.m_attributes.m_mastery=job.m_scores[std::min(tool.kind(),7)-4];
      } else if (tool.durability() > 0 && tool.swing_ms() > 0) {
        job.m_tool = tool.tool_id();
        job.m_slot = tool.slot();
        job.m_duration = tool.swing_ms();
      }
    }
    view.set_armor_kind(c.m_attributes.m_armorKind);
    if (previous_equipped != c.m_equipped || previous_slot != job.m_slot) {
      if (view.attacking()) interrupt(id);
      c.m_previousCombo = 0;
      c.m_sword.m_curve = nullptr;
    }
    view.set_tool(view.first_kind() || view.second_kind());
    view.set_carrying(out.held_id() > 0);
    if (view.mining() && job.m_request && (!job.m_tool || previous_tool != job.m_tool ||
                          previous_slot != job.m_slot)) interrupt(id);
  }

  void installVehicle(const wire::MiningReply& out, auto& job, Id id, Position p, auto& frame) {
    if (!m_delivery.m_departed && out.vehicle_space_id() == m_space &&
        out.picked_up() && !m_delivery.m_reservation && !frozen() &&
        out.cargo_version() >= m_delivery.m_pose.cargo_version()) {
      if (!m_delivery.m_truck) collect();
      if (m_delivery.m_pose.cargo_half() != out.cargo_half())
        m_delivery.m_truck->payload(out.cargo_half() * .5f);
      m_delivery.m_pose.set_cargo_half(out.cargo_half());
      m_delivery.m_pose.set_cargo_kg(out.cargo_kg());
      m_delivery.m_pose.set_cargo_count(out.cargo_boxes());
      m_delivery.m_pose.set_cargo_version(out.cargo_version());
      m_delivery.m_pose.set_owner_id(out.owner_id());
      m_delivery.m_pose.set_locked(out.locked() != 0);
    }
    // Player 已经成交但第一次安装结果中断时，允许本人下一份快照补齐驾驶位。
    // 此处只处理仍在等决定的本次夺车。永久清除此标记后，旧收据不得重新抢位。
    if (job.m_claimPending && out.life_id()) {
      const bool original = out.receipt_id() == job.m_claimPending && out.receipt_op() == 34;
      const bool changed = out.cargo_version() > job.m_claimVersion;
      if (out.life_id() != job.m_claimLife || !out.hp() || original || changed) {
        const bool acquired = (!original || out.ok() == 1) &&
                              out.owner_id() == id &&
                              out.cargo_version() == job.m_claimVersion + 1;
        if (acquired && job.m_claimEscort &&
            m_escort.allied(id, job.m_claimOwner)) {
          const auto at = UnixMillis();
          EscortChanges changes;
          m_escort.end(id, 4, job.m_claimOwner, frame.m_actors, m_jobs, at,
                       changes);
          if (!changes.empty()) publishWorld(*job.m_claimEscort, at, changes);
        }
        job.m_claimEscort.reset();
        if ((!original || out.ok() == 1) && out.life_id() == job.m_claimLife &&
            out.hp() && out.owner_id() == id &&
            out.cargo_version() == job.m_claimVersion + 1 &&
            m_delivery.m_truck && !m_delivery.m_pose.driver_id() && !seat(id) &&
            m_delivery.m_pose.stopped() &&
            m_delivery.m_pose.cargo_version() == out.cargo_version() &&
            (original ||
             Within(p, m_delivery.world(m_road.m_doors[0]), 2.5f))) {
          m_delivery.m_pose.set_occupants(0, id);
          m_delivery.m_pose.set_driver_id(id);
          m_delivery.revoke();
          publish(frame);
        }
        job.m_claimPending = 0;
      }
    }
  }

  // 操作点间没有静态墙面。车身按同一权威姿态做遮挡判断。
  bool reachable(Position p, int site) const {
    const auto it = m_road.m_stands.find(site);
    if (it == m_road.m_stands.end() || !Within(p, it->second, 2.5f))
      return false;
    if (m_fleet.size() == 1 && !m_delivery.m_truck) return true;
    const auto& at = it->second;
    for (int i = 1; i <= 12; ++i) {
      const float t = i / 12.f;
      if (occupied({std::lerp(p.m_x, at.m_x, t), p.m_y,
                    std::lerp(p.m_z, at.m_z, t)}))
        return false;
    }
    return true;
  }

  // 客户端只选择作业面上的点。肩位与准星有偏移，权威判定使用视向、脚底和车身。
  bool reaches(const auto& actor, float x, float y) const {
    const auto& site = m_sites.at("mine");
    const float z = site.m_z + .43f;
    const auto& p = actor.m_position;
    const float h = y - ground(z);
    const float dx = x - p.m_x, dz = z - p.m_z;
    if (!std::isfinite(x) || !std::isfinite(y) || std::abs(x - site.m_x) > 2.501f ||
        h < 1.079f || h > 2.121f || dz <= 0 || std::hypot(dx, dz) > 1.56f)
      return false;
    const float look = actor.m_motion.m_view * yard::DEG;
    const float along = dx * std::sin(look) + dz * std::cos(look);
    const float side = dx * std::cos(look) - dz * std::sin(look);
    if (along <= 0 || std::abs(side) > .79f || std::cos(look) <= 0 ||
        std::abs(actor.m_foot.m_pitch) > 64.5f ||
        std::abs(h - 1.46f + along * std::tan(actor.m_foot.m_pitch * yard::DEG)) > .55f)
      return false;
    // 矿壁是地块北界，起点与落点都在可达侧。中间唯一可变的大型障碍是车身。
    if (m_fleet.size() > 1 || m_delivery.m_truck) {
      for (int i = 1; i <= 10; ++i)
        if (occupied({p.m_x + dx * i / 10, p.m_y, p.m_z + dz * i / 10}))
          return false;
    }
    return true;
  }

  // 仅保留当前场景的外观、作业和短暂提交窗口。
  struct Job {
    wire::MiningRequest m_intent;   // 起手原单。下压单号从起手号导出。
    wire::MiningRequest m_release;  // 真实松手和释放时指向，不改写起手。
    wire::MiningRequest m_buffer;   // 本角色尚未开始的唯一一次选择。
    wire::MiningRequest m_bufferRelease;  // 在预输入起手前已收到的松手。
    TimePoint m_expires{};          // 预输入首次登记起 300 毫秒的右开截止。
    Id m_acceptOrder = 0;           // 本场共享资源的稳定争用次序。
    Id m_intentSession = 0;         // 下列意图序号所属的控制绑定。
    Id m_highIntent = 0;            // 本绑定已受理或已明确拒绝的最大意图序号。
    std::vector<CombatSlot> m_slots;  // 每个可能需要可靠保存的接触独占一项。
    Position m_lastPosition{};      // 控制变化中断时最后一次已确认的位姿。
    Id m_lastMovement = 0;          // 与位姿对应的实际生效输入序号。
    std::optional<checkpoint::GodogsState> m_restore;  // 待首份业务信息核对的生命快照。
    Id m_healedTotal = 0;              // 本代已消费治疗的累计实际生命增量。
    std::array<int,4> m_scores{};       // 剑、刀、长柄、远程。
    std::array<Id,4> m_practiceAt{};    // 各类最近一次获得熟练度的 Unix 毫秒。
    bool m_firstContact = false;       // 流月整招最多获得一次熟练度。
    TimePoint m_firstDue{};            // 公开首段时刻，换段不重置，蓄势释放后修正。
    Id m_account = 0, m_epoch = 0;  // 仅来自已认证角色的命令上下文。
    TimePoint m_healUntil{};        // 恢复冷却只存在内存，同代重绑延续。
    int m_pendingOp = 0;            // 已获现场资格、尚待业务结果的操作。
    Id m_actionBeforeOrder = 0;     // 资格通过时最近一次已发布的动作号。
    unsigned m_pendingSupply = 0;   // 在途购入的补给种类。
    unsigned m_refreshSupplies = 0;  // 超时或投影落后待核对的种类。
    bool m_refreshLoadout = false;  // 超时后要先恢复同一属性的权威视图。
    EntityBinding m_reader{};
    std::shared_ptr<const wire::MiningReply> m_inventory;
    CombatState m_combat{};       // 短时动作、体力和最近的装备快照。
    wire::MiningActor m_view;     // 同场公开的工具、手持物和动作。
    std::map<int, std::pair<Id, Id>> m_targets;  // 已见的可操作箱号与放置代次。
    TimePoint m_nextStrike{};     // 下一次可起手的场景时点。
    // 预存或接单获准前不参加现场规则，旧回包仅按同一次登记核对。
    std::optional<wire::MiningRequest> m_registration;
    Id m_claimVersion = 0, m_claimOwner = 0, m_seenAt = 0, m_pvp = 0;
    std::optional<CombatSlot>
        m_claimEscort;  // 待夺车结果核对的同合同解约记录。
    Id m_claimPending = 0, m_claimLife = 0;   // 已到生效步，等待同号事务决定。
    Id m_placement = 0;           // 本次撬锁不允许换箱接续。
    TimePoint m_started{};        // 首次通过现场条件的单调时间。
    TimePoint m_until{};          // 异常提交的场景保留截止。
    Id m_request = 0;             // 在采原号。
    Id m_cancelled = 0;           // 最后被取消或已用尽的原号。
    Id m_pending = 0;             // 等待 Player 的实物决定。
    Id m_tool = 0;                // 来自资产快照，只有可用的手持工具能起镐。
    int m_slot = 0;               // 必须使用同一手持槽位完成挥镐。
    int m_duration = 0;           // 工具表中的单次挥镐时间，毫秒。
    int m_swingDuration = 0;      // 起镐时冻结的本次时长，后续快照不会改变。
  };

  // 原单、练习和交战截止共用服务器绝对时间。技能阶段和用药冷却沿用单调时钟。
  static Id UnixMillis() {
    return std::chrono::duration_cast<Milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
  }

  // 停服恢复和跨服移交只接受本角色及原生命的存档。
  static checkpoint::GodogsState ParseState(Id id, const std::string& bytes) {
    checkpoint::GodogsState state;
    if (bytes.empty() || bytes.size() > 128 || !state.ParseFromString(bytes) ||
        state.character() != id || !state.life() || state.hp() < 0 || state.hp() > 100)
      throw std::invalid_argument("invalid Godogs life image");
    return state;
  }

  static Id ReadNumber(std::string_view& value, char separator, int base = 10) {
    const auto next = value.find(separator);
    const auto part = value.substr(0, next);
    Id number = 0;
    const auto parsed = std::from_chars(part.data(), part.data()+part.size(), number, base);
    if (parsed.ec != std::errc{} || parsed.ptr != part.data()+part.size())
      throw std::invalid_argument("invalid Godogs snapshot revision");
    value.remove_prefix(next == std::string_view::npos ? value.size() : next + 1);
    return number;
  }

  // 离线快照只参与首次入场或换代。接管时以最新的同代快照为起点，补上
  // 已可靠消费但晚于该快照的治疗。持久死亡和新一代复活优先于任何旧镜像。
  static int restoredHealth(Job& job, Id id, wire::MiningReply& out) {
    auto& facts = *out.mutable_scene_facts();
    const auto marker = facts.find(":o:");
    if (marker != std::string::npos) {
      std::string_view hex(facts);
      hex.remove_prefix(marker + 3);
      if (hex.size() > 256 || (hex.size() & 1))
        throw std::invalid_argument("bad Godogs offline image");
      std::string bytes;
      while (!hex.empty()) {
        auto pair = hex.substr(0, 2);
        bytes.push_back(static_cast<char>(ReadNumber(pair, ':', 16)));
        hex.remove_prefix(2);
      }
      if (!bytes.empty()) {
        auto offline = ParseState(id, bytes);
        if (offline.life() == out.life_id() &&
            (!job.m_restore || job.m_restore->life() != out.life_id() ||
             offline.saved_ms() > job.m_restore->saved_ms())) job.m_restore = offline;
      }
      facts.resize(marker);
    }
    const auto total = facts.find(":a:");
    job.m_healedTotal = 0;
    if (total != std::string::npos) {
      auto amount = std::string_view(facts).substr(total + 3);
      job.m_healedTotal = ReadNumber(amount, ':');
    }
    auto restore = std::exchange(job.m_restore, std::nullopt);
    if (!out.hp() || !restore || restore->life() != out.life_id()) return out.hp();
    if (!restore->hp()) return 0;
    const Id restored = restore->healed_total();
    const Id pending = job.m_healedTotal > restored ? job.m_healedTotal - restored : 0;
    job.m_healedTotal = std::max(job.m_healedTotal, restored);
    return ChangeAttribute(restore->hp(), static_cast<int>(std::min<Id>(pending,100)),100);
  }

  static void installPractice(Job& job, wire::MiningReply& out) {
    auto& facts = *out.mutable_scene_facts();
    if (const auto off = facts.find(":o:"); off != std::string::npos) facts.resize(off);
    const auto start = facts.find(":t:");
    if (start == std::string::npos || out.mastery_size() != 4) return;
    auto data = std::string_view(facts).substr(start + 3);
    for (int i=0; i<4; ++i) {
      const Id last = ReadNumber(data, i == 3 ? ':' : ',');
      job.m_practiceAt[i] = std::max(job.m_practiceAt[i], last);
      job.m_scores[i] = std::max(job.m_scores[i], out.mastery(i));
    }
  }

  // 通用库存解码覆盖重复名额和标量。单份委托是嵌套消息，显式解码，
  // 使正常接单回投与无人场景激活使用完全相同的角色、代次和时刻。
  static void ReadWorld(const YAML::Node& root,
                        checkpoint::GodogsWorld& state) {
    ReadInventory(root, state);
    if (const auto order = root["bounty"]; order && !order.IsNull()) {
      if (!order.IsMap()) throw std::invalid_argument("invalid Godogs bounty");
      ReadInventory(order, *state.mutable_bounty());
    }
  }

  // 登记可能早于本人的死亡而晚于死亡回投。只识别原生命的登记，必要时立即
  // 产生终止事实。普通轮询不能更新已确认席位、清空队伍或恢复旧生命。
  void installWorld(Id id, const wire::MiningRequest& req,
                    wire::MiningReply& out, const auto& actors) {
    auto& raw = *out.mutable_scene_facts();
    auto& job = m_jobs.at(id);
    auto& pending = job.m_registration;
    const bool original = pending && req.op() == pending->op() &&
                          req.request_id() == pending->request_id();
    const auto pos = raw.find(":w:");
    if (pos == std::string::npos) {
      // 已结束的老原单和失败登记不带现场投影。正常业务、延迟旧单不释放新登记。
      if (original) pending.reset();
      return;
    }
    const auto data = raw.substr(pos + 3);
    raw.resize(pos);
    if (m_worldReady && !pending) return;
    checkpoint::GodogsWorld state;
    ReadWorld(YAML::Load(data), state);
    if (!m_worldReady) {
      m_hunt.recover(state, out);
      m_escort.recover(state);
      m_worldReady = true;
      return;
    }
    if (!original && req.op() != 0 && req.op() != 11) return;
    if (original && out.ok() != 1) {
      pending.reset();
      return;
    }
    const auto op = pending->op();
    const bool dead = job.m_view.dead() || !out.hp() ||
                      pending->life_id() != out.life_id() ||
                      pending->life_id() != job.m_view.life_id();
    std::optional<CombatSlot> slot;
    if (dead) {
      slot.emplace();
      if (!*slot) return;
    }
    bool installed = false;
    if (op == 35 || op == 36) {
      installed = m_escort.install(state, op, id, pending->contract_id());
    } else if (op == 48 && state.bounty().hunter() == id &&
               state.bounty().actor_life() == pending->life_id()) {
      installed = m_hunt.accept(state.bounty());
    }
    pending.reset();
    if (!dead || !installed) return;
    const auto at = UnixMillis();
    EscortChanges changes;
    if (op == 48)
      m_hunt.end(id, at, true);
    else
      m_escort.end(id, 3, 0, actors, m_jobs, at, changes);
    if (!changes.empty() || m_hunt.changed()) publishWorld(*slot, at, changes);
  }

  // 任何向客户端发出的查询或原单都从同一个场景状态填入当前生命和已消费数量。
  void projectVitals(wire::MiningReply& out, const Job& job, Position p, TimePoint now) const {
    const auto& v = job.m_view;
    const auto& c = job.m_combat;
    out.set_life_id(v.life_id());
    out.set_hp(v.hp());
    out.set_last_hit(v.hit_id());
    out.set_hit_x_cm(std::lround(v.hit_from_x() * 100));
    out.set_hit_z_cm(std::lround(v.hit_from_z() * 100));
    out.set_received_result(v.hit_result());
    const auto instant = UnixMillis();
    out.set_pvp_until(job.m_pvp > instant ? job.m_pvp : 0);
    for (auto& contract : *out.mutable_contracts())
      for (auto& member : *contract.mutable_members()) {
        const auto it = m_jobs.find(member.entity_id());
        if (it != m_jobs.end())
          member.set_pvp_until(it->second.m_pvp > instant ? it->second.m_pvp : 0);
      }
    out.set_heal_wait_ms(Remaining(job.m_healUntil, now));
    out.set_ammo(c.m_spare);
    out.set_medicine(c.m_medicine);
    if (out.mastery_size() == 4)
      for (int i=0; i<4; ++i) out.set_mastery(i,job.m_scores[i]);
    if (v.dead()) {
      out.clear_tools();
      out.clear_active_slot();
      out.clear_held_id();
      out.clear_held_items();
      out.clear_bag_items();
      out.clear_bag_slots();
      out.clear_bag_kg();
      out.clear_bag_half();
      out.clear_bag_ore();
      out.clear_marks();
    } else if (c.m_equipped) {
      for (auto& tool : *out.mutable_tools())
        if (tool.tool_id() == c.m_equipped) tool.set_loaded(c.m_loaded);
    }
    fillProgress(out, job, now);
    fillStatus(out, v, job, p, now);
    out.set_stamina(static_cast<int>(c.m_attributes.m_stamina));
    out.set_stagger_ms(Remaining(c.staggerEnd(), now));
  }

  // 一个绑定只保留最后一份已安装事务的私有投影。动作回执里的命中和原单不能当作
  // 查询结果。保留此前 op0 的售货回单，若期间发生新售货，短读的 receipt_id 会失配。
  static void remember(Job& job, EntityBinding who, const wire::MiningReply& result) {
    if (!result.life_id() || !result.market_time_ms() || result.scene_facts().empty() ||
        result.market_time_ms()<job.m_seenAt || !result.bag_max_slots()) return;
    if (result.op() && (!job.m_inventory || job.m_reader!=who)) return;
    auto snapshot = std::make_shared<wire::MiningReply>(result);
    auto& next = *snapshot;
    if (result.op()) {
      const auto& old = *job.m_inventory;
      next.set_op(0);
      next.set_ok(1);
      next.clear_reason();
      next.clear_victim_id();
      next.clear_victim_life();
      next.clear_victim_hp();
      next.clear_damage();
      next.clear_hits();
      next.clear_hit_result();
      next.set_receipt_id(old.receipt_id());
      next.set_receipt_op(old.receipt_op());
      next.set_receipt_qty(old.receipt_qty());
      next.set_receipt_price(old.receipt_price());
      next.set_receipt_paid(old.receipt_paid());
      next.set_receipt_balance(old.receipt_balance());
      next.set_receipt_box(old.receipt_box());
      next.set_receipt_cargo(old.receipt_cargo());
      next.set_receipt_owner(old.receipt_owner());
      next.set_receipt_goods_owner(old.receipt_goods_owner());
      next.set_receipt_at_ms(old.receipt_at_ms());
      next.set_receipt_since_ms(old.receipt_since_ms());
      next.set_receipt_version(old.receipt_version());
      *next.mutable_receipt_items() = old.receipt_items();
      *next.mutable_receipt_prices() = old.receipt_prices();
    }
    next.clear_beasts();
    next.clear_actors();
    job.m_reader=who;
    job.m_inventory=std::move(snapshot);
  }

  // 元数据仅在服务端使用。按现场位置重新计算范围及排序。新进入取物范围或版本
  // 已变化时要求重新取证，不能拿前一位置、前一轮遗物的内容作为本次可见信息。
  static bool currentRemains(Position p, bool mayLoot, const wire::MiningReply& saved,
                             const wire::MiningReply& proof, wire::MiningReply& out) {
    if (proof.remains_size()==0) {
      out.clear_remains();
      return true;
    }
    const auto x = std::round(double(p.m_x)*100), z = std::round(double(p.m_z)*100);
    const auto distance = [&](const wire::Remains& r) {
      const auto dx = x-r.x(), dz = z-r.z();
      return dx*dx+dz*dz;
    };
    out.clear_remains();
    for (const auto& r : proof.remains()) {
      if (distance(r)>3240000) continue;
      const auto& items = saved.remains();
      const auto it = std::find_if(items.begin(),items.end(),[&](const auto& prior) {
        return prior.remains_id()==r.remains_id() && prior.version()==r.version();
      });
      if (it==items.end()) return false;
      // 旧位置超出取物距离时 SQL 仍可能返回四个零。只认上一份获准读取、
      // 且确实含有货物的记录；靠近、下车、错过上一份明细都要重新取证。
      if (mayLoot && distance(r)<=62500 && !hasRemainsContents(*it)) return false;
      auto& bag = *out.add_remains();
      bag = *it;
      if (distance(r)>62500) {
        bag.clear_items(); bag.clear_tools(); bag.clear_held_items(); bag.clear_held_id();
        bag.clear_ammo(); bag.clear_medicine(); bag.clear_marks();
      }
    }
    std::sort(out.mutable_remains()->begin(),out.mutable_remains()->end(),[&](const auto& a,const auto& b) {
      return distance(a)!=distance(b) ? distance(a)<distance(b) : a.remains_id()>b.remains_id();
    });
    return true;
  }

  static bool hasRemainsContents(const wire::Remains& bag) {
    return bag.reachable() && (bag.tools_size() || bag.held_id() ||
        bag.ammo() || bag.medicine() || bag.marks() ||
        std::any_of(bag.items().begin(),bag.items().end(),[](int n){ return n>0; }));
  }

  static void fillProgress(wire::MiningReply& out, const Job& job, TimePoint now) {
    out.clear_mine_ready();
    out.clear_mine_elapsed_ms();
    out.set_mine_request(job.m_request);
    out.set_mine_duration_ms(job.m_request ? job.m_swingDuration : job.m_duration);
    if (!job.m_request) return;
    const auto elapsed = std::chrono::duration_cast<Milliseconds>(now - job.m_started);
    out.set_mine_elapsed_ms(std::min<int>(elapsed.count(), job.m_swingDuration));
    out.set_mine_ready(elapsed.count() >= job.m_swingDuration);
  }

  void fillStatus(wire::MiningReply& out, const wire::MiningActor& view,
                  const Job& job, Position p, TimePoint now) const {
    out.set_stamina(view.stamina());
    out.set_stagger_ms(view.stagger_ms());
    out.set_cooldown_ms(Remaining(job.m_nextStrike,now));
    out.set_safe(p.m_z <= CITY);
    bool protectedCar = m_delivery.m_truck != nullptr;
    if (m_delivery.m_truck)
      for (float dx : {-.5f,.5f}) for (float dz : {-.5f,.5f})
          protectedCar &=
              m_delivery.world({dx * m_road.m_width, 0, dz * m_road.m_length})
                  .m_z <= CITY;
    out.set_vehicle_safe(protectedCar);
  }

  void filterNearby(wire::MiningReply& out, const wire::MiningActor& view,
                    Id id, Position p, auto& targets) const {
    for (auto& bag : *out.mutable_remains()) {
      Position at{bag.x()*.01f,0,bag.z()*.01f};
      bag.set_reachable(!view.dead() && !seat(id) && Within(p,at,2.5f));
      if (!bag.reachable()) {
        bag.clear_tools();
        bag.clear_items();
        bag.clear_held_items();
        bag.clear_held_id();
        bag.clear_ammo();
        bag.clear_medicine();
        bag.clear_marks();
      }
    }
    // 全量实物只供持有人和近场已开锁箱的取物面板读取。
    // 对远处玩家，目录只保留当前仍在营业的公开标点。
    targets.clear();
    auto& boxes = *out.mutable_market_boxes();
    for (int i = boxes.size() - 1; i >= 0; --i) {
      auto& box = *boxes.Mutable(i);
      const auto site = box.site_id();
      if (!m_road.m_stands.contains(site)) {
        boxes.DeleteSubrange(i, 1);
        continue;
      }
      const bool here = box.space_id() == m_space;
      const bool nearby = here && Within(p, m_road.m_stands.at(site), 20.f);
      if (!box.mine() && !nearby && (!here || !box.listing_id())) {
        boxes.DeleteSubrange(i, 1);
        continue;
      }
      if (!box.mine()) {
        if (nearby && !box.opened() && box.status() != "空箱")
          targets[site] = {box.box_id(), box.placement_id()};
        if (!box.opened() || !nearby || seat(id) || !reachable(p, site))
          box.clear_items();
      }
    }
  }

  // 结算及跨角色状态安装完成后，只投影观察范围内的公开动作，保留更小的摊位可见半径。
  void appendActors(wire::MiningReply& out, const auto& frame, EntityBinding who,
                    const Job& job) const {
    const auto p = frame.m_actors.at(who.m_entity).m_position;
    const auto at = UnixMillis();
    m_hunt.project(out);
    m_hunt.projectBounty(who.m_entity, at, p, out);
    m_escort.project(who.m_entity, frame.m_actors, m_jobs, at, out);
    for (Id other : frame.visibleActors(who)) {
      const auto it = m_jobs.find(other);
      if (it == m_jobs.end() || !combatReady(other)) continue;
      const auto& active = it->second;
      auto& visible = *out.add_actors();
      visible = active.m_view;
      projectCombat(visible,active,m_sceneTime);
      visible.set_ally(m_escort.allied(job.m_view.entity_id(), other));
      visible.set_engaged(active.m_pvp > UnixMillis());
      if (other != who.m_entity && visible.market_site() &&
          !Within(p, m_road.m_stands.at(visible.market_site()), 15.f)) {
        visible.clear_market_site();
        visible.clear_picking();
        if (visible.action() >= 21) {
          visible.clear_action();
          visible.clear_action_id();
        }
        if (!visible.mining()) visible.clear_swing_id();
      }
    }
  }

  // 只保存本次激活核对的不再有效的角色，数量受活动成员总数约束。
  struct PendingExit {
    Id m_person;    // 原合同角色。
    Id m_contract;  // 原护送合同，零表示没有护送。
    Id m_order;     // 原委托，零表示没有委托。
    Id m_at;        // 名单核对的实际时刻。
    int m_reason;   // 沿用现场退出或死亡结果。
  };
  std::vector<PendingExit> m_exits;            // 确认代次后在首个可记录步提交。
  std::set<Id> m_recoveredDeaths;              // 仅装载至接管成员核对之间使用。
  Escort m_escort{};                           // 此场所有活动护送关系。
  Id m_worldEpoch = 0;                         // 当前场景实例本步写权代次。
  bool m_worldReady = false;                   // 已加载持久化的完整初始现场。
  Hunt m_hunt{};                               // 同一现场的公开遭遇。
  Id m_lastHunt = 0;  // 世界事件号的单调前缀。履约时间另取现场时刻。
  Id m_lastPractice = 0;                       // 本场最后一笔独立奖励的 Unix 微秒序号。
  TimePoint m_sceneTime = Clock::now();  // 由所属 SceneShard 推进的逻辑毫秒。
  Tick m_sceneTick = 0;                  // 已合并的移动步。
  Id m_acceptOrder = 0;                  // 玩家起手与怪物预警共用。
  Id m_commitSeq = 0;                    // 本场事件提交序号，与规则版本独立。
  std::vector<wire::CombatEvent> m_events;  // 本次有序提交后统一发给观察者。
  std::map<Id, Job> m_jobs;                   // 随本场成员移除。
  std::map<std::string, Position> m_sites;     // 共享米制设施表。

  // 锚点牵引由场景自行求整条轨迹，其他位移贴地，均按小步试走。
  void actionMotion(auto& actor, const auto& actors, Job& job,
                    const SpatialGrid& grid) {
    auto& c = job.m_combat;
    auto& p = actor.m_position;
    const auto& v = job.m_view;
    const int steps = c.motionSteps();
    const bool pulling = v.combat_op() == 43 && v.combo() == 2;
    const float meters = v.combat_op() == 43 ? c.m_move.m_range / steps : .3f;
    const int parts = std::max(1, static_cast<int>(std::ceil(meters / .1f)));
    for (int i = 1; i <= parts; ++i) {
      Position to{};
      if (pulling) {
        const float t = (steps - c.m_forwardSteps + float(i) / parts) / steps;
        const auto& from = c.m_pullStart;
        const auto& end = c.m_pullEnd;
        to = {std::lerp(from.m_x, end.m_x, t),
              std::lerp(from.m_y, end.m_y, t) + 1.4f * t * (1 - t),
              std::lerp(from.m_z, end.m_z, t)};
      } else {
        to = {p.m_x + meters * v.dir_x() / parts, 0,
              p.m_z + meters * v.dir_z() / parts};
        to.m_y = ground(to.m_z);
      }
      const bool blocked = pulling ? to.m_y < ground(to.m_z) || to.m_z <= CITY
                                   : std::abs(to.m_y - p.m_y) > .25f;
      if (blocked || !allowed(actors, v.entity_id(), to, &grid)) {
        c.m_forwardSteps = 0;
        return;
      }
      p = to;
      actor.m_foot.m_flags |= 16;
      if (pulling) actor.m_foot.m_flags |= 8;
    }
    --c.m_forwardSteps;
  }

  // 场景保留技能约束的唯一判定，区域只接收速度、疾跑和跳跃资格。
  MotionLimits movementLimits(const Job& job, const wire::FootInput& in,
                              TimePoint now) const {
    const auto& c = job.m_combat;
    const auto& v = job.m_view;
    const bool stagger = c.m_buffs.active(CombatBuff::Stagger, now);
    const bool engaged = v.attacking() || v.combat_op() == 31 || v.combat_op() == 43 ||
                         (TimedCombat(v.combat_op()) && now < job.m_nextStrike);
    const bool rush = c.m_forwardSteps > 0;
    const bool aiming = v.hand_kind() >= 7 && v.hand_kind() <= 10 && (in.flags() & 16);
    // 大剑、太刀的普攻、蓄势和范围技全程只允许动作位移，重力仍由 Advance 处理。
    const bool sword = engaged && c.m_sword.m_locked &&
                       (v.combat_op() == 40 || v.combat_op() == 41 || AreaMove(v.combat_op()));
    const float cap = stagger || rush || sword ? 0.f :
                      engaged || aiming ? 1.75f : 99.f;
    const bool sprint = !stagger && !engaged && !aiming && !c.m_winded;
    return {cap, sprint, !stagger && !engaged, stagger, aiming};
  }

  // 失衡、疾跑和动作姿态先约束原移动控制，再进行这一步的独立位移。
  void advanceCombat(auto& actor, const auto& actors, Job& job,
                     const ControlInput* input, const wire::FootInput& in,
                     float jog_step, const SpatialGrid& grid) {
    auto& c = job.m_combat;
    auto& v = job.m_view;
    const auto now = m_sceneTime;
    const auto limits = movementLimits(job, in, now);
    const bool stagger = limits.m_stagger;
    const bool aiming = limits.m_aiming;
    const bool rush = c.m_forwardSteps > 0;
    const auto prior_y = actor.m_position.m_y;
    walk(actor, actors, input, jog_step, v.carrying(), grid, limits);
    if (rush && !stagger) {
      if (v.combat_op() == 43 && v.combo() == 2) {
        // 只覆盖本步重力积分，阻挡或到达后下一步自然下落。
        actor.m_position.m_y = prior_y;
        actor.m_motion.m_velocity = 0;
        if (prior_y > ground(actor.m_position.m_z)) actor.m_foot.m_flags |= 8;
      }
      actionMotion(actor, actors, job, grid);
    }
    if (!(actor.m_foot.m_flags & 8)) c.m_airStrikes = 0;
    if (actor.m_foot.m_flags & 2) {
      c.spend(c.m_attributes.m_armorKind == 12 ? 1.f : .75f, now);
      if (!(actor.m_foot.m_flags & 8)) c.m_lastSprint = now;
    }
    c.m_moving = (actor.m_foot.m_flags & 16) != 0;
    if (!v.combat_op() && !v.guarding()) {
      v.set_focused(aiming);
      if (aiming) {
        v.set_dir_x(std::sin(actor.m_motion.m_view * yard::DEG));
        v.set_dir_z(std::cos(actor.m_motion.m_view * yard::DEG));
        v.set_aim_pitch(-actor.m_foot.m_pitch);
      }
    }
    if (v.attacking() && input &&
        (v.combat_op() == 30 || v.combat_op() == 40 || v.combat_op() == 41) &&
               now < c.m_begin + Milliseconds(c.m_move.m_commit)) {
      const float limit = ApplyPassives(CombatTrigger::BeforeCommit, c.m_attributes).m_turnLimit;
      const float offset = std::clamp(std::remainder(actor.m_motion.m_view - c.m_viewYaw, 360.f),
                                      -limit, limit);
      const float angle = (c.m_originYaw + offset) * yard::DEG;
      v.set_dir_x(std::sin(angle));
      v.set_dir_z(std::cos(angle));
    }
    if (c.m_sword.m_curve) swordMotion(actor, actors, job, now, grid);
  }

  // 只对水平分量应用动作曲线。空中沿用 Advance 的高度、速度与落地判定。
  void swordMotion(auto& actor, const auto& actors, Job& job, TimePoint now,
                   const SpatialGrid& grid) {
    auto& c = job.m_combat;
    const auto& v = job.m_view;
    if ((v.combat_op() != 40 && v.combat_op() != 41 && !AreaMove(v.combat_op())) || v.dead() ||
        c.m_buffs.active(CombatBuff::Stagger, now) || actor.m_foot.m_control || seat(v.entity_id())) {
      c.m_sword = {};
      return;
    }
    int ms = Remaining(now,c.m_begin);
    // 同一曲线只应用一次增量，不越过尚未结算的接触点。
    if (AreaMove(v.combat_op()) && v.attacking()) ms = std::min(ms, job.m_swingDuration);
    if (v.combat_op() == 41) {
      const int recovery = c.m_move.m_duration - c.m_move.m_impact;
      ms = v.attacking() ? std::min(0,ms-c.m_move.m_impact)
                         : Remaining(now,job.m_nextStrike-Milliseconds(recovery));
    }
    auto& p = actor.m_position;
    const auto height = [](const auto& terrain, Position at) {
      if constexpr (requires { terrain.ground(at); }) return terrain.ground(at);
      else return terrain.ground(at.m_z);
    };
    c.m_sword.advance(ms,[&](float x, float z) {
      if (x == 0 && z == 0) return true;
      const int parts = std::max(1,static_cast<int>(std::ceil(std::hypot(x,z)/.1f)));
      const float dx = (x*v.dir_z() + z*v.dir_x()) / parts;
      const float dz = (z*v.dir_z() - x*v.dir_x()) / parts;
      for (int i=0; i<parts; ++i) {
        Position to{p.m_x+dx,p.m_y,p.m_z+dz};
        const float floor = height(*this,to);
        const bool airborne = actor.m_foot.m_flags & 8;
        if (airborne ? floor > p.m_y+.25f : std::abs(floor-p.m_y) > .25f) return false;
        if (!airborne || to.m_y <= floor) to.m_y = floor;
        if (!allowed(actors, v.entity_id(), to, &grid)) return false;
        p = to;
        actor.m_foot.m_flags |= 16;
        if (airborne && p.m_y <= floor) {
          actor.m_foot.m_flags &= ~8u;
          actor.m_motion.m_velocity = 0;
        }
      }
      return true;
    });
  }

  // 反制方向在起手时固定，同一次双键输入只提供一个短窗口。
  static bool Countering(const Job& job, Position at, Position from, TimePoint now) {
    const auto& v = job.m_view;
    const auto& c = job.m_combat;
    if (v.combat_op() != 31 || c.m_buffs.active(CombatBuff::Stagger, now) ||
        !c.m_buffs.active(CombatBuff::Counter, now))
      return false;
    const float dx = from.m_x - at.m_x, dz = from.m_z - at.m_z;
    return dx * v.dir_x() + dz * v.dir_z() >=
           std::cos(c.m_move.m_halfArc * yard::DEG) * std::hypot(dx, dz);
  }

  // 原号和成功分支保留到下一次出手，成功可以立即接招，但不允许续防。
  static void FinishCounter(Job& job, TimePoint now) {
    if (!job.m_combat.m_buffs.consume(CombatBuff::Counter, now)) return;
    job.m_view.set_combo(2);
    job.m_view.clear_combat_op();
    job.m_nextStrike = now;
  }

  // 防御试算只读取姿态与被动。整段通过后，按此处判定的结果一次性扣体和承伤。
  // 返回实际承伤、实际体力消耗、结果（0命中 1全挡 2部分 3破防 4闪避）。
  std::array<int,3> defendContact(Id id, Position at, Position from, int damage,
                                  int pressure, bool blockable, bool ranged,
                                  TimePoint now, int stamina) const {
    const auto& job = m_jobs.at(id);
    const auto& v = job.m_view;
    const auto& c = job.m_combat;
    if (v.combat_op() == 43 && v.combo() == 0 && c.m_buffs.active(CombatBuff::Dodge, now))
      return {0,0,4};
    int used = 0, result = 0;
    if (blockable && pressure > 0 && Countering(job, at, from, now)) {
      used = std::min(pressure, stamina);
      if (used > 0) {
        const int absorbed = damage * used * (ranged ? 60 : 100) / (pressure * 100);
        damage -= absorbed;
        result = stamina == used ? 3 : (damage > 0 ? 2 : 1);
      }
    }
    const auto applied = ApplyPassives(CombatTrigger::AfterGuard, c.m_attributes, damage);
    return {applied.m_damage, used, result};
  }

  // 只在真实接触发生时扣体，破防后的一小段保护不重复延长失衡。
  void applyPressure(Job& job, int pressure, bool broken, BuffSource source = {}) {
    auto& c = job.m_combat;
    const auto now = m_sceneTime;
    c.spend(pressure, now);
    if (broken) {
      c.m_buffs.remove(CombatBuff::Counter);
      c.stagger(now, 650, 1500, false, source);
    }
  }

  // 从人物真实起点向场景采样。按道路横截面和固定托架高度判断，车体按朝向投影。
  bool clearsScene(Position a, Position b) const {
    const int n = std::max(1, static_cast<int>(std::ceil(
        std::hypot(a.m_x-b.m_x, a.m_z-b.m_z) / .12f)));
    for (int i = 0; i <= n; ++i) {
      const float t = static_cast<float>(i) / n;
      Position p{std::lerp(a.m_x,b.m_x,t),std::lerp(a.m_y,b.m_y,t),
                 std::lerp(a.m_z,b.m_z,t)};
      const float h = p.m_y-ground(p.m_z);
      if (p.m_z <= CITY || h < 0 || !m_road.walkable(p,h < .85f ? .02f : 0.f))
        return false;
      for (const auto& [key, car] : m_fleet)
        if (car.m_truck &&
            p.m_y <= car.m_pose.y() - m_road.m_lift + m_road.m_height &&
            touches(car.m_pose, p))
          return false;
    }
    return true;
  }

#include "godogs/combat_resolution.inc"

  // 所有来源的伤害都在 Scene 顺序调用此处。同一现场没有其他线程能插入一次读写。
  int applyDamage(auto& actor, CombatSpace& combat, BuffSource source, Position from,
                  int& amount, int result, int attack, Id pvp_until, bool charging) {
    const Id victim = actor.m_binding.m_entity;
    auto& job = m_jobs.at(victim);
    auto& v = job.m_view;
    const int before = v.hp();
    const int hp = combat.applyContact(actor.m_binding, -amount, 100);
    amount = before - hp;
    v.set_hp(hp);
    v.set_dead(hp == 0);
    v.set_hit_id(source.m_request);
    v.set_hit_from_x(from.m_x);
    v.set_hit_from_z(from.m_z);
    if (pvp_until || !hp) job.m_pvp = hp ? pvp_until : 0;
    hurtActor(victim, !hp, result, attack, source, charging);
    clockCombat(job, m_sceneTime);
    syncCombat(combat, actor);
    return hp;
  }

  // 熟练度只在本家族间隔到期且分数未满时才形成独立奖励。
  static bool CanPractice(const Job& job, Id instant) {
    const int kind = job.m_view.hand_kind();
    if (kind < 4 || kind > 10) return false;
    const int index = std::min(kind,7) - 4;
    return job.m_scores[index] < 100 && job.m_practiceAt[index] + 2000 <= instant;
  }

  static void Practice(Job& job, Id instant, std::string& grants) {
    if (!CanPractice(job, instant)) return;
    const int family = std::min(job.m_view.hand_kind(),7);
    const int score = ++job.m_scores[family-4];
    job.m_practiceAt[family-4] = instant;
    job.m_combat.m_attributes.m_mastery = score;
    if (!grants.empty()) grants += ",";
    grants += "{\"id\":" + std::to_string(job.m_view.entity_id()) +
              ",\"family\":" + std::to_string(family) +
              ",\"score\":" + std::to_string(score) + "}";
  }

  // 熟练度原单只含成长奖励，独立于攻击号、伤害、目标、动作与临时状态。
  void publishPractice(CombatSlot& slot, const PracticePending& job, EntityBinding binding,
                       Id instant, const std::string& grants) {
    const Id us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    m_lastPractice = std::max(m_lastPractice + 1, us);
    wire::MiningRequest request;
    request.set_op(-3);
    request.set_request_id(m_lastPractice * 10 + 8);
    wire::MiningReply reply;
    reply.set_space_id(m_space);
    reply.set_op(request.op());
    reply.set_ok(1);
    reply.set_request_id(request.request_id());
    reply.set_market_time_ms(instant);
    reply.set_scene_facts("{\"instant\":" + std::to_string(instant) +
                          ",\"practice\":[" + grants + "]}");
    slot.publish(m_space, job.m_epoch, job.m_account, binding.m_entity,
                 binding.m_sessionEpoch, request, reply);
  }

  // 仅保存可靠攻击原单的回执投影。首项可以被反制改写，不能从伤亡事实反推；
  // 按实际回包顺序保存每次命中，非致死普通目标不参与资产或生命依赖。
  static std::string AttackReceipt(const wire::MiningReply& reply) {
    const auto fields = [](const auto& hit) {
      return "{\"victim_id\":" + std::to_string(hit.victim_id()) +
             ",\"victim_life\":" + std::to_string(hit.victim_life()) +
             ",\"victim_hp\":" + std::to_string(hit.victim_hp()) +
             ",\"hit_result\":" + std::to_string(hit.hit_result()) +
             ",\"damage\":" + std::to_string(hit.damage());
    };
    auto result = ",\"receipt\":" + fields(reply) + ",\"hits\":[";
    bool first = true;
    for (const auto& hit : reply.hits()) {
      if (!first) result += ',';
      first = false;
      result += fields(hit) + ",\"pressure\":" + std::to_string(hit.pressure()) +
                ",\"theoretical_damage\":" + std::to_string(hit.theoretical_damage()) +
                ",\"x\":" + std::to_string(hit.x()) +
                ",\"z\":" + std::to_string(hit.z()) + "}";
    }
    return result + "]}";
  }

#include "godogs/combat_timeline.inc"

  // 按本次真实受击处理。蓄势扛普攻仍扣血，反制吃到普攻则中断。
  void hurtActor(Id id, bool dead, int result, int incoming, BuffSource source,
                 bool charged) {
    auto& job = m_jobs.at(id);
    auto& v = job.m_view;
    auto& c = job.m_combat;
    const auto now = m_sceneTime;
    v.set_hit_result(result);
    if (dead || result==4) {
      interrupt(id, dead ? "本次生命已结束" : "破防中断", source.m_entity);
      v.clear_combat_op();
      c.m_sword = {};
      c.m_forwardSteps = c.m_previousCombo = 0;
    } else if (result != 2) {
      const bool light = incoming == 30 || incoming == 40;
      const bool counter = v.combat_op() == 31;
      const bool stun = incoming == 41 || AreaMove(incoming) || (light && !charged);
      if (v.mining() || v.picking() || v.claiming() || v.combat_op() == 45 ||
          (counter && result != 3))
        interrupt(id, "受击中断", source.m_entity);
      if (stun && c.stagger(now, counter || !light ? 300 : 180, 500, counter, source)) {
        interrupt(id, "失衡中断", source.m_entity);
        v.clear_combat_op();
        c.m_sword = {};
        c.m_forwardSteps = c.m_previousCombo = 0;
        job.m_nextStrike = c.staggerEnd();
      }
    }
    if (dead) {
      c.m_loaded = c.m_capacity = c.m_spare = c.m_medicine = 0;
      c.m_equipped = 0;
      job.m_tool = job.m_slot = 0;
      v.set_carrying(false);
      v.set_hand_kind(0);
      c.m_attributes.m_armorKind = 0;
      c.m_attributes.m_mastery = 0;
      v.set_armor_kind(0);
      v.set_tool(false);
      v.set_first_kind(0);
      v.set_second_kind(0);
    }
  }

  // 客户端只读服务端剩余时长，自行插值显示动作阶段。
  static void clockCombat(Job& job, TimePoint now) {
    projectCombat(job.m_view,job,now);
  }

  static void projectCombat(wire::MiningActor& v, const Job& job, TimePoint now) {
    const auto& c = job.m_combat;
    v.set_stamina(static_cast<int>(c.m_attributes.m_stamina));
    v.set_stagger_ms(Remaining(c.staggerEnd(),now));
    if (v.combat_op()) {
      const int elapsed = Remaining(now, c.m_begin);
      // 正在等待松键的蓄势停在释放点之前，不提前表现命中。
      const int until = v.attacking() && v.combat_op() == 41 ?
          v.impact_ms() - 1 : v.duration_ms();
      v.set_elapsed_ms(std::min(until, elapsed));
      if (!v.attacking() && now >= job.m_nextStrike && !c.m_forwardSteps &&
          !c.m_sword.m_curve) {
        v.clear_combat_op();
        v.clear_focused();
      }
    }
  }

  // 到达最低蓄势时长后扣体。蓄势期间不提前产生冲刺位移。
  static void tickCombat(Job& job, TimePoint now) {
    auto& c = job.m_combat;
    c.m_buffs.expire(now);
    auto& v = job.m_view;
    if (v.combat_op() == 41 && v.attacking()) c.payCharge(now);
    if (now >= c.m_restoreAt && !v.dead() && v.combat_op() != 31 &&
        !(v.combat_op() == 41 && v.attacking())) {
      c.recover();
    }
    clockCombat(job,now);
  }

  // 归还上车和交接许可。
  void release(Id id) {
    m_jobs.at(id).m_pending = 0;
    m_jobs.at(id).m_pendingOp = 0;
    m_jobs.at(id).m_pendingSupply = 0;
    if (id == m_delivery.m_cargoPending) {
      m_delivery.m_cargoPending = 0;
      m_delivery.m_holdStill = false;
    }
  }

  // 场地同层作业范围。
  static bool Within(Position a, Position b, float radius) {
    return std::hypot(a.m_x - b.m_x, a.m_z - b.m_z) <= radius;
  }

  // 即使暂时没有业务消息，人物移动或断线也立即中止。
  void updateJobs(const auto& actors) {
    for (auto it = m_jobs.begin(); it != m_jobs.end();) {
      const auto id = it->first;
      auto& job = it->second;
      auto found = actors.find(id);
      if (found == actors.end()) {
        release(id);
        it = m_jobs.erase(it);
        continue;
      }
      const auto& actor = found->second;
      if (job.m_pending && m_sceneTime > job.m_until) {
        job.m_refreshLoadout |= ChangesLoadout(job.m_pendingOp);
        job.m_refreshSupplies |= job.m_pendingSupply;
        release(id);
      }
      if (job.m_combat.m_sword.m_curve && (seat(id) || actor.m_foot.m_control))
        job.m_combat.m_sword = {};
      job.m_lastPosition = actor.m_position;
      job.m_lastMovement = actor.m_inputSeq;
      tickCombat(job,m_sceneTime);
      if ((job.m_view.combat_op() == 31 || job.m_view.combat_op() == 43) &&
          (seat(id) || actor.m_foot.m_control ||
           (job.m_view.combat_op() == 31 && actor.m_position.m_z <= CITY)))
        interrupt(id);
      if (job.m_request && job.m_view.attacking()) {
        const bool area = AreaMove(job.m_view.combat_op());
        if (actor.m_foot.m_control || seat(id) ||
            (actor.m_position.m_z<=CITY && (area || job.m_view.combat_op()<44)) ||
            (area && (actor.m_foot.m_flags & 8)))
          interrupt(id);
      } else if (job.m_request && job.m_view.claiming()) {
        if (actor.m_foot.m_control || (actor.m_foot.m_flags & 28) ||
            !canClaim(id, actor.m_position, job.m_claimOwner, job.m_claimVersion) ||
            m_sceneTime - job.m_started > Milliseconds(12000)) interrupt(id);
      } else if (job.m_request &&
          (seat(id) || actor.m_foot.m_control || (actor.m_foot.m_flags & (8 | 16)) ||
           (job.m_view.picking() ?
               !reachable(actor.m_position, job.m_view.market_site()) :
               !reaches(actor, job.m_view.hit_x(), job.m_view.hit_y())) ||
           (actor.m_foot.m_flags & 4) ||
           m_sceneTime - job.m_started > Milliseconds(15000))) interrupt(id);
      ++it;
    }
  }

  static constexpr float CITY = 34.f;
  static constexpr int CLAIM_MS = 5000;

  bool fallen(Id actor) const {
    const auto it = m_jobs.find(actor);
    return it != m_jobs.end() && (it->second.m_view.dead() ||
           (it->second.m_restore && !it->second.m_restore->hp()));
  }

  bool canClaim(Id id, Position at, Id owner, Id version) const {
    if (!m_delivery.m_truck || frozen() || !m_delivery.m_pose.stopped() ||
        m_delivery.m_pose.driver_id() || !owner || owner == id || seat(id) ||
        m_delivery.m_pose.owner_id() != owner ||
        m_delivery.m_pose.cargo_version() != version || at.m_z <= CITY)
      return false;
    const auto door = m_delivery.world(m_road.m_doors[0]);
    const auto side =
        std::cos(m_delivery.yaw()) * (at.m_x - m_delivery.m_pose.x()) -
        std::sin(m_delivery.yaw()) * (at.m_z - m_delivery.m_pose.z());
    return door.m_z > CITY && side * m_road.m_doors[0].m_x > 0 && Within(at, door, 2.5f);
  }

  // 每次交锋只选择朝向内最近的一个有效对象。车身和固定托架会截断接触。
  bool unobstructed(Position a, Position b) const {
    for (int i = 1; i < 10; ++i) {
      Position p{a.m_x + (b.m_x - a.m_x)*i*.1f, 0, a.m_z + (b.m_z - a.m_z)*i*.1f};
      if (occupied(p) || !m_road.walkable(p, .03f)) return false;
    }
    return true;
  }

  static constexpr int PICK_MS = 5000;  // 连续撬锁时间，毫秒。
  static constexpr Id VEHICLE = 701;
  static constexpr Id CARGO = 801;

  RegionStep m_regions;
  bool m_distributed = false;
  Road m_road;
  SpaceId m_space;
  std::map<Id, VehicleUnit>
      m_fleet;  // 按车辆号独立装载，旧车仓入口只对应 701。
  VehicleUnit& m_delivery = m_fleet.try_emplace(VEHICLE, m_road).first->second;
  std::map<Id, Position>
      m_walkers;  // 同一步所有车辆共用，经场景筛选的阻挡快照。

  bool touches(const wire::VehiclePose& car, Position p) const {
    return TouchesTruck(m_road, car, p);
  }

  bool occupied(Position p) const {
    return std::ranges::any_of(m_fleet, [&](const auto& item) {
      const auto& car = item.second;
      return car.m_truck && touches(car.m_pose, p);
    });
  }

  // 不允许一个乘员在多个车辆中同时占位。
  const VehicleUnit* aboard(Id id) const {
    for (const auto& [key, car] : m_fleet)
      if (car.seat(id)) return &car;
    return nullptr;
  }
};

}  // namespace pop::haul
