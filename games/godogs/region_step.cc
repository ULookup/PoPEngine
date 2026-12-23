// 场景分区只切换模拟位置，客户端、控制会话和战斗状态保持连续。
#include "godogs/region_step.h"

#include <algorithm>
#include <chrono>
#include <utility>

#include "engine/core/log.h"

namespace pop::haul {
namespace {
// 交界坐标属于右侧或上侧半开区间，不会同时落入两个区域。
std::size_t Bin(const std::vector<float>& cuts, float p) {
  return std::upper_bound(cuts.begin(), cuts.end(), p) - cuts.begin();
}
// 发布时必须仍属于同一步、同一资源和同一个分配版本。
bool SameStep(const region::Key& a, const region::Key& b) {
  return a.space() == b.space() && a.epoch() == b.epoch() &&
         a.tick() == b.tick() && a.region() == b.region() &&
         a.revision() == b.revision() && a.resource() == b.resource() &&
         a.origin() == b.origin() && a.physics() == b.physics();
}

// 徒步与车辆阶段使用同一种角色阻挡快照。
void AddBlocker(region::Batch& batch, Id id, Position p) {
  auto* other = batch.add_blockers();
  other->set_id(id);
  other->set_x(p.m_x);
  other->set_y(p.m_y);
  other->set_z(p.m_z);
}

// 时间预算分别用于步行、整车。超时沿用同一份意图在主场景补算。
constexpr Milliseconds REGION_BUDGET{15};
constexpr Tick LOAD_WINDOW = 40;      // 每两秒采样一次。
constexpr unsigned TRUCK_WEIGHT = 8;  // 调度估算权重，不是计时结果。
}  // namespace

bool RegionStep::begin(SpaceId space, Id epoch, Tick tick, TimePoint now) {
  if (!g_regions) return false;
  if (m_key.epoch() != epoch || m_key.space() != space ||
      m_key.tick() >= tick) {
    m_key.Clear();
    m_key.set_space(space);
    m_key.set_epoch(epoch);
    m_key.set_revision(1);
    m_key.set_resource(2);
    m_key.set_origin(g_regions->origin());
    m_previous.clear();
    m_layout = {};
    m_owners = g_regions->config().m_owners;
    m_work.assign(m_owners.size(), 0);
  }
  m_key.set_tick(tick);
  m_key.set_physics(false);
  m_now = now;
  m_reach = 5.5f * yard::STEP;
  m_bodies.clear();
  m_results.clear();
  m_cars.clear();
  std::erase_if(m_previous,
                [tick](const auto& e) { return e.second.m_tick + 1 != tick; });
  if (g_regions->config().m_balance) balance();
  return true;
}

void RegionStep::balance() {
  if (m_layout.valid() &&
      m_layout.wait_for(Milliseconds(0)) == std::future_status::ready) {
    auto next = m_layout.get();
    if (next.revision() == m_key.revision() &&
        next.owner_size() == int(m_owners.size()) &&
        std::ranges::all_of(next.owner(),
                            [](unsigned index) {
                              return index <=
                                     g_regions->config().m_peers.size();
                            }) &&
        !std::ranges::equal(m_owners, next.owner())) {
      m_key.set_revision(next.revision() + 1);
      for (std::size_t i = 0; i < m_owners.size(); ++i) {
        if (m_owners[i] == next.owner(i)) continue;
        LOG_INFO(
            "event=region_reassigned space={} epoch={} tick={} revision={} "
            "region={} from={} to={}",
            m_key.space(), m_key.epoch(), m_key.tick(), m_key.revision(), i + 1,
            m_owners[i], next.owner(i));
        m_owners[i] = next.owner(i);
      }
      m_previous.clear();
    }
  }
  if (m_key.tick() % LOAD_WINDOW || m_layout.valid()) return;
  if (std::ranges::all_of(m_work, [](auto load) { return !load; })) return;
  region::Load load;
  load.set_space(m_key.space());
  load.set_epoch(m_key.epoch());
  load.set_revision(m_key.revision());
  load.set_workers(g_regions->config().m_peers.size() + 1);
  for (std::size_t i = 0; i < m_owners.size(); ++i) {
    load.add_owner(m_owners[i]);
    load.add_work(m_work[i]);
    m_work[i] = 0;
  }
  m_layout = g_regions->balance(std::move(load));
}

region::Batch& RegionStep::batch(Position p) {
  const auto& cuts = g_regions->config();
  const auto region =
      1 + Bin(cuts.m_x, p.m_x) + (cuts.m_x.size() + 1) * Bin(cuts.m_z, p.m_z);
  auto [it, fresh] = m_batches.try_emplace(region);
  if (fresh) {
    auto* key = it->second.mutable_key();
    *key = m_key;
    key->set_region(region);
  }
  return it->second;
}

void RegionStep::block(Id id, Position p) {
  const auto& cuts = g_regions->config();
  const auto radius = 2 * yard::RADIUS + m_reach;
  const auto hiX = Bin(cuts.m_x, p.m_x + radius);
  const auto hiZ = Bin(cuts.m_z, p.m_z + radius);
  for (auto z = Bin(cuts.m_z, p.m_z - radius); z <= hiZ; ++z) {
    for (auto x = Bin(cuts.m_x, p.m_x - radius); x <= hiX; ++x) {
      auto it = m_batches.find(1 + x + (cuts.m_x.size() + 1) * z);
      if (it != m_batches.end()) AddBlocker(it->second, id, p);
    }
  }
}

void RegionStep::dispatch(const wire::VehiclePose* car,
                          const wire::VehiclePose* reserved) {
  for (auto& [id, b] : m_batches) {
    if (car) *b.mutable_obstacle() = *car;
    if (reserved) *b.mutable_reservation() = *reserved;
    m_work[id - 1] += b.walkers_size();
  }
  flush();
}

void RegionStep::flush() {
  if (m_jobs.empty()) m_deadline = Clock::now() + REGION_BUDGET;
  for (auto& [id, request] : m_batches) {
    Pending pending;
    pending.m_key = request.key();
    if (request.has_truck())
      pending.m_vehicle = request.truck().pose().vehicle_id();
    for (const auto& w : request.walkers())
      pending.m_ids.push_back(w.body().id());
    pending.m_reply =
        g_regions->send(m_owners.at(id - 1), std::move(request), m_deadline);
    m_jobs.push_back(std::move(pending));
  }
  m_batches.clear();
}

bool RegionStep::collect(bool urgent) {
  for (auto it = m_jobs.begin(); it != m_jobs.end();) {
    region::Result result;
    if (it->m_reply.wait_for(Milliseconds(0)) == std::future_status::ready) {
      result = it->m_reply.get();
    } else if (urgent) {
      // 丢弃这个异步结果的接收权。缺失的位置和物理由本步原有路径补算。
      it = m_jobs.erase(it);
      continue;
    } else if (Clock::now() < m_deadline) {
      ++it;
      continue;
    }
    const auto& key = it->m_key;
    bool valid = result.has_key() && result.worker().size() == 36 &&
                 SameStep(key, result.key()) &&
                 key.physics() == result.has_truck() &&
                 (!key.physics() ||
                  result.truck().pose().vehicle_id() == it->m_vehicle) &&
                 result.bodies_size() == int(it->m_ids.size());
    if (valid && !key.physics()) {
      for (int i = 0; i < result.bodies_size(); ++i)
        if (result.bodies(i).id() != it->m_ids[i]) {
          valid = false;
          break;
        }
    }
    if (!valid) {
      if (++m_failures % 100 == 1)
        LOG_ERROR(
            "event=region_recompute space={} region={} tick={} physics={} "
            "count={}",
            key.space(), key.region(), key.tick(), key.physics(), m_failures);
    } else if (key.physics()) {
      m_cars.try_emplace(it->m_vehicle, std::move(result));
    } else {
      const auto& batch =
          m_results.try_emplace(key.region(), std::move(result)).first->second;
      for (const auto& body : batch.bodies())
        m_bodies.emplace(body.id(), BodyResult{&body, &batch});
    }
    it = m_jobs.erase(it);
  }
  return m_jobs.empty();
}

void RegionStep::drive(const wire::VehiclePose& pose, Position angular,
                       Drive drive, const std::map<Id, Position>& walkers) {
  m_key.set_physics(true);
  auto& b = batch({pose.x(), pose.y(), pose.z()});
  auto* car = b.mutable_truck();
  *car->mutable_pose() = pose;
  car->set_angular_x(angular.m_x);
  car->set_angular_y(angular.m_y);
  car->set_angular_z(angular.m_z);
  car->set_power(drive.m_power);
  car->set_turn(drive.m_turn);
  car->set_brake(drive.m_brake);
  car->set_park(drive.m_park);
  auto last = m_previous.find(pose.vehicle_id());
  if (last != m_previous.end() && last->second.m_region == b.key().region())
    car->set_previous(last->second.m_state);
  for (const auto& [id, p] : walkers) AddBlocker(b, id, p);
  m_work[b.key().region() - 1] += TRUCK_WEIGHT;
  flush();
}

std::optional<Chassis> RegionStep::truck(const wire::VehiclePose& pose) {
  m_previous.erase(pose.vehicle_id());
  auto reply = m_cars.extract(pose.vehicle_id());
  if (!reply) return {};
  const auto& batch = reply.mapped();
  const auto& s = batch.truck();
  const auto& p = s.pose();
  if (!s.state() || p.vehicle_id() != pose.vehicle_id() ||
      p.space_id() != pose.space_id() ||
      p.control_version() != pose.control_version() ||
      p.cargo_version() != pose.cargo_version() ||
      p.cargo_half() != pose.cargo_half() ||
      p.transfer_id() != pose.transfer_id() ||
      p.owner_id() != pose.owner_id() || p.cargo_id() != pose.cargo_id() ||
      p.driver_id() != pose.driver_id() ||
      !std::ranges::equal(p.occupants(), pose.occupants()) ||
      !std::isfinite(s.spin()) || !std::isfinite(p.speed()) ||
      p.wheel_y_size() != 4 || !std::ranges::all_of(p.wheel_y(), [](float y) {
        return std::isfinite(y);
      }))
    return {};
  try {
    auto result =
        DecodeChassis(p, {s.angular_x(), s.angular_y(), s.angular_z()});
    result.m_spin = s.spin();
    m_previous.emplace(p.vehicle_id(),
                       Solver{batch.key().region(), s.state(), m_key.tick()});
    if (g_regions->tracing())
      g_regions->trace({batch.key(), batch.worker(), p.vehicle_id(), p.x(),
                        p.z(), p.control_version(), p.cargo_id(),
                        static_cast<int>(std::ranges::count_if(
                            p.occupants(), [](Id id) { return id != 0; }))});
    return result;
  } catch (const std::invalid_argument&) {
    return {};
  }
}

}  // namespace pop::haul
