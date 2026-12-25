// 在 Scene 所属分片裁定动态阻挡、动作顺序与连续命中，仅持有当前步的轨迹。
#include "engine/scene/combat_space.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <tuple>

namespace pop {
namespace {

// 接触求解在本步预算内完成，拥挤时保留最后已知安全的位置。
constexpr size_t MAX_CONTACTS = 256;
// 低于此值的法向位移视为数值舍入，单位米。
constexpr float CONTACT_EPSILON = 1e-6f;

// 在水平面上插值，Y 保留地图表面的线性高度。
Position At(Position a, Position b, float fraction) {
  return {std::lerp(a.m_x, b.m_x, fraction), std::lerp(a.m_y, b.m_y, fraction),
          std::lerp(a.m_z, b.m_z, fraction)};
}

// 计算水平位置差或速度差。
Position Difference(Position a, Position b) {
  return {a.m_x - b.m_x, 0, a.m_z - b.m_z};
}

// 在水平面以米或米/步推进归一化步长。
Position Offset(Position point, Position direction, float fraction) {
  return {point.m_x + direction.m_x * fraction, point.m_y,
          point.m_z + direction.m_z * fraction};
}

// 计算水平长度（米）。
float Length(Position v) { return std::hypot(v.m_x, v.m_z); }

// 两球按相对速度求最早接触。平面角色移动固定相对高度为零。
std::optional<float> ContactTime(Position relative, Position delta,
                                 float radius, bool hit_overlap) {
  const double vx = delta.m_x, vy = delta.m_y, vz = delta.m_z;
  const double x = relative.m_x, y = relative.m_y, z = relative.m_z;
  const double approach = x * vx + y * vy + z * vz;
  const double separation = x * x + y * y + z * z - double(radius) * radius;
  if (separation <= 0) {
    if (hit_overlap || approach < -CONTACT_EPSILON) return 0;
    return {};
  }
  if (approach >= 0) return {};
  const double magnitude = vx * vx + vy * vy + vz * vz;
  const double determinant = approach * approach - magnitude * separation;
  if (determinant < 0) return {};
  const double fraction = separation / (-approach + std::sqrt(determinant));
  if (fraction <= 1) return static_cast<float>(fraction);
  return {};
}

// 合并同 Tick 的在途效果与新指令。相同优先级按实体和请求身份重演。
struct OrderedAction {
  int m_priority;  // 当前版本规则为这次动作确定的优先级，较小值先执行。
  Id m_actor;      // 施法者实体标识。
  Id m_request;    // 实体生命周期内的离散动作身份。
  bool m_new;      // true 为本步输入，false 为在途效果。
  size_t m_index;  // 原命令或在途效果的下标，便于回填结果。
};

// 对较大的持续时间截断至本 Space 能表示的最后一个 Tick。
Tick AddTicks(Tick tick, Tick duration) {
  return tick + std::min(duration, std::numeric_limits<Tick>::max() - tick);
}

}  // namespace

// 单次 Lua 回调的只读阶段视图，查询只访问当前场持有的地图和运动轨迹。
class CombatSpace::View final : public RuleCombatView {
 public:
  // 只向规则暴露所属场中代次匹配的目标位姿。
  View(const CombatSpace& space, const CombatAction& action, float body_radius)
      : m_space(space),
        m_caster(action.m_binding.m_entity),
        m_bodyRadius(body_radius) {
    m_source = space.phasePosition(m_caster);
    m_target = action.m_target;
    m_targetGeneration = action.m_targetGeneration;
    m_aimX = action.m_aimX;
    m_aimZ = action.m_aimZ;
    auto target = space.m_actors.find(m_target);
    if (target != space.m_actors.end() &&
        target->second.m_binding.m_generation == m_targetGeneration) {
      m_targetPosition = space.phasePosition(m_target);
    }
  }

  // 从分片自己的生命周期绑定取持久角色，地图出生实体没有受益身份。
  Id character(Id entity, Id generation) const override {
    const auto it = m_space.m_actors.find(entity);
    if (it == m_space.m_actors.end() ||
        it->second.m_binding.m_generation != generation)
      return 0;
    return it->second.m_character;
  }

  // 读取地图静态遮挡，越界端点会令整次脚本调用失败。
  RuleSweep wall(Position from, Position to) const override {
    if (!m_space.m_map.contains(from) || !m_space.m_map.contains(to)) return {};
    RuleSweep result{true, {}};
    if (auto hit = m_space.m_map.rayFraction(from, to)) {
      result.m_hit = RuleContact{*hit, 0, 0};
    }
    return result;
  }

  // 角色与墙体使用同一条扫掠线段和时间轴，脚本无权改变权威状态。
  RuleSweep sweep(Position from, Position to, float radius) const override {
    if (!m_space.m_map.contains(from) || !m_space.m_map.contains(to) ||
        !std::isfinite(radius) || radius < 0)
      return {};
    constexpr size_t MAX_VISITS = 1024;
    return m_space.trace(from, to, radius, m_bodyRadius, 1, m_caster,
                         MAX_VISITS);
  }

 private:
  const CombatSpace& m_space;  // 分片内借用至当前回调结束。
  Id m_caster;                 // 扫掠时排除自身碰撞体。
  float m_bodyRadius;          // 当前规则包给定的角色碰撞半径。
};

CombatSpace::CombatSpace(const SpatialMap& map, SpaceId space,
                         PhaseQueries* pool)
    : m_map(map),
      m_pool(pool),
      m_phase{space, 0, map.version()},
      m_grid(map.cellSize()) {}

bool CombatSpace::bind(EntityBinding binding, Position position,
                       const CombatDefaults& defaults, Id character) {
  if (!binding.valid() || !m_map.contains(position) || defaults.m_health <= 0) {
    return false;
  }
  auto existing = m_actors.find(binding.m_entity);
  if (existing != m_actors.end() &&
      existing->second.m_binding.m_generation == binding.m_generation) {
    existing->second.m_binding = binding;
    return true;
  }
  if (existing != m_actors.end()) {
    if (existing->second.m_killer || itemLocked(existing->second)) return false;
    std::erase_if(m_pending, [&](const auto& effect) {
      return effect.m_source.m_entity == binding.m_entity;
    });
    m_outstanding = m_pending.size();
    m_threats.erase(binding.m_entity);
    for (auto& [target, notices] : m_threats) {
      std::erase_if(notices, [&](const auto& notice) {
        return notice.m_source == binding.m_entity;
      });
    }
  }
  m_actors.insert_or_assign(
      binding.m_entity,
      CombatActor{.m_binding = binding,
                  .m_position = position,
                  .m_health = defaults.m_health,
                  .m_resource = defaults.m_resource,
                  .m_history = {},
                  .m_cooldowns = {},
                  .m_life = m_rewards.contains(binding.m_entity)
                                ? LifeState::Pending
                                : LifeState::Alive,
                  .m_character = character});
  m_grid.upsert(binding.m_entity, position);
  return true;
}

void CombatSpace::setPresence(EntityBinding binding, unsigned control,
                              Position at) {
  auto& actor = m_actors.at(binding.m_entity);
  if (actor.m_binding != binding)
    throw std::invalid_argument("presence binding changed");
  actor.m_control = control;
  actor.m_position = at;
  m_grid.upsert(binding.m_entity, at);
}

int CombatSpace::syncActor(EntityBinding binding, Position at, int resource) {
  auto& actor = m_actors.at(binding.m_entity);
  if (actor.m_binding != binding) throw std::logic_error("stale actor sync");
  if (actor.m_position != at) {
    actor.m_position = at;
    m_grid.upsert(binding.m_entity, at);
  }
  actor.m_resource = resource;
  return actor.m_health;
}

void CombatSpace::beginLife(EntityBinding binding, int health) {
  auto& actor = m_actors.at(binding.m_entity);
  if (actor.m_binding != binding || health < 0) throw std::logic_error("stale life");
  actor.m_health = health;
}

int CombatSpace::applyContact(EntityBinding binding, int delta, int maximum) {
  auto& actor = m_actors.at(binding.m_entity);
  if (actor.m_binding != binding || actor.m_control >= 2 ||
      actor.m_life != LifeState::Alive || actor.m_health <= 0)
    throw std::logic_error("stale contact");
  actor.m_health = ChangeAttribute(actor.m_health, delta, maximum);
  return actor.m_health;
}

std::optional<RuleCast> CombatSpace::evaluateCast(
    const CombatAction& action, Tick tick, SpaceRules& rules, int health, int resource) {
  const View view(*this, action, rules.combatDefaults().m_bodyRadiusMeters);
  const auto start = Clock::now();
  auto values = rules.cast(action.m_binding, tick, action.m_actionId,
                           health, resource, &view);
  m_metrics.m_ruleMicros +=
      std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
  if (!values || values->m_cost > resource) return std::nullopt;
  return values;
}

std::optional<ContactSkill> CombatSpace::prepareContact(
    SpaceRules& rules, EntityBinding source, Id request, Id life, Id action,
    int health, int resource, float aim_x, float aim_z) {
  const auto it = m_actors.find(source.m_entity);
  const auto* rule = rules.action(action);
  if (it == m_actors.end() || it->second.m_binding != source ||
      !canMove(source.m_entity) || itemLocked(it->second) || !request || !life ||
      health <= 0 || !rule || !std::isfinite(aim_x) || !std::isfinite(aim_z) ||
      (rule->m_query != RuleQuery::Self && rule->m_query != RuleQuery::Area) ||
      rule->m_delayTicks >= rule->m_cooldownTicks ||
      rule->m_cooldownTicks > std::numeric_limits<int>::max() / TICK_STEP.count())
    return std::nullopt;
  CombatAction intent{source, 0, request, action, 0, 0, aim_x, aim_z, TimePoint::max()};
  auto values = evaluateCast(intent, m_phase.m_tick, rules, health, resource);
  // 此入口只冻结动作参数，不在接触前改变其他角色或额外触发瞬发效果。
  if (!values || values->m_nextState != rules.state() || values->m_healthDelta > 0 ||
      values->m_healthDelta == std::numeric_limits<int>::min() ||
      values->m_knockbackMeters || values->m_recipient || values->m_dodgeTicks)
    return std::nullopt;
  return ContactSkill{source, request, life, *rule, *values};
}

std::vector<Id> CombatSpace::contactCandidates(const ContactSkill& skill,
                                                Position center, float radius) const {
  const auto source = m_actors.find(skill.m_source.m_entity);
  if (source == m_actors.end() || source->second.m_binding != skill.m_source ||
      source->second.m_control || skill.m_rule.m_query != RuleQuery::Area)
    return {};
  return candidates(center, center, radius);
}

void ContactBatch::begin(ContactVolume volume) {
  m_ranges.push_back({volume, std::cos(volume.m_halfArc),
                      volume.m_ranged ? std::tan(volume.m_pitch) : 0.f,
                      m_hits.size(), 0});
}

void ContactBatch::add(ContactTarget target) {
  m_hits.push_back({target, m_ranges.size() - 1});
  ++m_ranges.back().m_count;
}

std::span<const ContactHit> ContactBatch::hits(std::size_t index) const {
  const auto& range = m_ranges.at(index);
  return std::span<const ContactHit>(m_hits).subspan(range.m_begin,
                                                     range.m_count);
}

void ContactBatch::clear() {
  m_hits.clear();
  m_ranges.clear();
}

void CombatSpace::resolveContacts(
    Tick tick, ContactBatch& batch,
    const std::function<bool(Position, Position)>& clear_path) {
  if (batch.m_hits.empty()) return;
  // 道路场景先结算接触再推进通用战斗步。此处使用已经合并的移动步号。
  auto phase = m_phase;
  phase.m_tick = tick;
  m_metrics.m_skillCandidates += batch.m_hits.size();
  const auto check = [&](std::size_t i) {
    auto& hit = batch.m_hits[i];
    const auto& range = batch.m_ranges[hit.m_query];
    const auto& v = range.m_volume;
    const auto& target = hit.m_target;
    const auto at = target.m_at;
    const float dx = at.m_x - v.m_origin.m_x, dz = at.m_z - v.m_origin.m_z;
    const float distance = std::hypot(dx, dz);
    const float ahead = dx * v.m_x + dz * v.m_z;
    const float side = dx * v.m_z - dz * v.m_x;
    if (v.m_radial) {
      if (std::hypot(at.m_x - v.m_center.m_x, at.m_z - v.m_center.m_z) > v.m_range) return;
    } else if (v.m_halfWidth > 0) {
      const float back = v.m_range - ahead;
      if (v.m_span <= 0 || back < 0 || back > v.m_span ||
          std::abs(side + v.m_drift * (back / v.m_span)) > v.m_halfWidth) return;
    } else {
      if (distance > v.m_range) return;
      if (v.m_halfArc > 0 ? ahead < distance * range.m_cosine
                          : (ahead <= 0 || std::abs(side) > target.m_radius)) return;
    }
    auto end = at;
    if (v.m_ranged) {
      const float h = v.m_start.m_y + ahead * range.m_slope;
      const float margin = v.m_halfArc > 0 ? .4f : .02f;
      if (h < at.m_y - margin || h > at.m_y + target.m_height + margin) return;
      end.m_y = std::max(h, at.m_y + .02f);
    } else {
      if (std::abs(v.m_origin.m_y - at.m_y) > 1.4f) return;
      end.m_y += target.m_aimHeight;
    }
    if (!clear_path(v.m_start, end)) return;
    hit.m_distance = distance;
  };
  RunPhase(m_pool, phase, batch.m_hits.size(), check, m_metrics);

  // 所有分段结束后才改动范围。每招独立排序，反制不受线程完成次序影响。
  for (auto& range : batch.m_ranges) {
    if (!range.m_count) continue;
    auto rows = std::span(batch.m_hits).subspan(range.m_begin, range.m_count);
    const auto removed = std::ranges::remove_if(
        rows, [](const ContactHit& hit) { return hit.m_distance < 0; });
    range.m_count = removed.begin() - rows.begin();
    std::ranges::sort(rows.first(range.m_count),
                      [](const ContactHit& a, const ContactHit& b) {
                        return std::tie(a.m_distance, a.m_target.m_id) <
                               std::tie(b.m_distance, b.m_target.m_id);
                      });
  }
}

std::vector<Id> CombatSpace::candidates(Position from, Position to,
                                        float margin) const {
  const auto center = At(from, to, 0.5f);
  const auto radius = Length(Difference(from, to)) * 0.5f + margin;
  // nearby 只扫描非空格。半径无法用有限浮点数表示时仍完整枚举权威实体。
  if (auto ids = m_grid.nearby(center, std::nextafter(radius, INFINITY),
                               std::numeric_limits<size_t>::max())) {
    return std::move(*ids);
  }
  std::vector<Id> result;
  result.reserve(m_actors.size());
  for (const auto& [id, actor] : m_actors) result.push_back(id);
  return result;
}

Position CombatSpace::phasePosition(Id entity) const {
  auto it = m_displaced.find(entity);
  return it == m_displaced.end() ? m_actors.at(entity).m_position : it->second;
}

void CombatSpace::moveActors(const std::map<Id, Position>& destinations,
                             const CombatDefaults& defaults) {
  m_paths.clear();
  m_maxTravel = 0;
  std::map<Id, Position> speeds;
  for (const auto& [id, to] : destinations) {
    auto it = m_actors.find(id);
    if (it == m_actors.end() || it->second.m_life != LifeState::Alive ||
        it->second.protectedFromContact() || !std::isfinite(to.m_x) || !std::isfinite(to.m_z))
      continue;
    const auto from = it->second.m_position;
    const auto delta = Difference(to, from);
    const float length = Length(delta);
    if (length <= CONTACT_EPSILON || !std::isfinite(length)) continue;
    m_paths[id].emplace_back(0, from);
    speeds.emplace(id, delta);
    m_maxTravel = std::max(m_maxTravel, length);
  }

  // 连续求最早接触，同时移动全部角色，再去掉碰撞方向上的相对速度。
  // 相同距离的接触按稳定实体顺序求解，若有多个接触则在同一时间继续约束。
  float elapsed = 0;
  for (size_t iteration = 0;
       !speeds.empty() && elapsed < 1 && iteration < MAX_CONTACTS;
       ++iteration) {
    const float remaining = 1 - elapsed;
    float earliest = 1;
    Id first = 0, second = 0;
    Position normal{};
    // 每项只读同一子步的坐标与速度，在自己的槽中写首次接触。
    struct Candidate {
      float m_fraction = 1;  // 首次接触在剩余步长中的比例。
      Id m_first = 0;        // 运动实体。
      Id m_second = 0;       // 相邻运动或静止角色，零表示地形。
      Position m_normal{};   // 可行走侧单位法线。
      Id m_pairs = 0;        // 经过网格粗筛的不同接触对。
    };
    std::vector<std::pair<Id, Position>> movers(speeds.begin(), speeds.end());
    std::vector<Candidate> outputs(movers.size());
    RunPhase(
        m_pool, m_phase, movers.size(),
        [&](std::size_t index) {
          const auto& [id, speed] = movers[index];
          auto& out = outputs[index];
          const auto from = m_actors.at(id).m_position;
          const auto to = Offset(from, speed, remaining);
          auto center = from;
          center.m_y += defaults.m_bodyRadiusMeters;
          const auto wall =
              m_map.sweep(center, Offset(center, speed, remaining),
                          defaults.m_bodyRadiusMeters);
          if (wall && wall->m_fraction < out.m_fraction &&
              speed.m_x * wall->m_normalX + speed.m_z * wall->m_normalZ <
                  -CONTACT_EPSILON) {
            out.m_fraction = wall->m_fraction;
            out.m_first = id;
            out.m_second = 0;
            out.m_normal = {wall->m_normalX, 0, wall->m_normalZ};
          }
          if (!defaults.m_blocking) return;
          const float diameter = 2 * defaults.m_bodyRadiusMeters;
          for (Id other :
               candidates(from, to, diameter + m_maxTravel * remaining)) {
            if (m_actors.at(other).protectedFromContact()) continue;
            auto moving = speeds.find(other);
            if (other == id || (moving != speeds.end() && other < id)) continue;
            ++out.m_pairs;
            const auto relative =
                Difference(from, m_actors.at(other).m_position);
            const auto velocity = Difference(
                speed, moving == speeds.end() ? Position{} : moving->second);
            const auto drift = Offset({}, velocity, remaining);
            const auto hit = ContactTime(relative, drift, diameter, false);
            if (!hit || *hit >= out.m_fraction) continue;
            const auto separation = Offset(relative, drift, *hit);
            const float length = Length(separation);
            if (length <= CONTACT_EPSILON) continue;
            const Position axis{separation.m_x / length, 0,
                                separation.m_z / length};
            if (velocity.m_x * axis.m_x + velocity.m_z * axis.m_z >=
                -CONTACT_EPSILON)
              continue;
            out.m_fraction = *hit;
            out.m_first = id;
            out.m_second = other;
            out.m_normal = axis;
          }
        },
        m_metrics);
    for (const auto& out : outputs) {
      m_metrics.m_contactPairs += out.m_pairs;
      if (out.m_fraction < earliest) {
        earliest = out.m_fraction;
        first = out.m_first;
        second = out.m_second;
        normal = out.m_normal;
      }
    }

    const float dt = earliest * remaining;
    elapsed = earliest == 1 ? 1 : elapsed + dt;
    if (dt > 0) {
      for (const auto& [id, speed] : speeds) {
        auto& position = m_actors.at(id).m_position;
        position = Offset(position, speed, dt);
        m_paths[id].emplace_back(elapsed, position);
        m_grid.upsert(id, position);
      }
    }
    if (!first) break;
    auto& speed = speeds.at(first);
    const float a = speed.m_x * normal.m_x + speed.m_z * normal.m_z;
    auto peer = speeds.find(second);
    const float b = peer == speeds.end() ? 0
                                         : peer->second.m_x * normal.m_x +
                                               peer->second.m_z * normal.m_z;
    const float common = std::clamp(0.0f, a, b);
    speed = Offset(speed, normal, common - a);
    if (Length(speed) <= CONTACT_EPSILON) speeds.erase(first);
    if (peer != speeds.end()) {
      peer->second = Offset(peer->second, normal, common - b);
      if (Length(peer->second) <= CONTACT_EPSILON) speeds.erase(peer);
    }
  }
  for (auto& [id, path] : m_paths) {
    if (path.back().first < 1) path.emplace_back(1, m_actors.at(id).m_position);
  }
}

std::vector<CombatReceipt> CombatSpace::step(
    Tick tick, TimePoint now, const std::map<Id, Position>& destinations,
    std::span<const CombatAction> actions, SpaceRules& rules,
    bool allow_decisions) {
  m_metrics = {};
  m_phase.m_tick = tick;
  m_displaced.clear();
  if (!advanceEconomy(allow_decisions)) {
    for (auto& effect : m_pending)
      effect.m_due = std::max(effect.m_due, AddTicks(tick, 1));
    return {actions.size(), CombatReceipt{InputResult::Busy, tick}};
  }
  const auto movement = Clock::now();
  moveActors(destinations, rules.combatDefaults());
  m_metrics.m_collisionMicros =
      std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() -
                                                            movement)
          .count();
  auto prior = std::move(m_pending);
  m_pending.clear();
  m_outstanding = prior.size();
  std::vector<OrderedAction> work;
  for (size_t i = 0; i < prior.size(); ++i) {
    auto& effect = prior[i];
    if (effect.m_due > tick) {
      m_pending.push_back(std::move(effect));
    } else {
      work.push_back({effect.m_rule.m_priority, effect.m_source.m_entity,
                      effect.m_request, false, i});
    }
  }
  for (size_t i = 0; i < actions.size(); ++i) {
    const auto& action = actions[i];
    const auto* rule = rules.action(action.m_actionId);
    work.push_back({rule ? rule->m_priority : 0, action.m_binding.m_entity,
                    action.m_requestId, true, i});
  }
  std::sort(work.begin(), work.end(), [](const auto& a, const auto& b) {
    return std::tie(a.m_priority, a.m_actor, a.m_request, a.m_new, a.m_index) <
           std::tie(b.m_priority, b.m_actor, b.m_request, b.m_new, b.m_index);
  });
  std::vector<CombatReceipt> receipts(actions.size());
  for (const auto& item : work) {
    if (item.m_new) {
      receipts[item.m_index] = accept(actions[item.m_index], tick, now, rules);
    } else {
      --m_outstanding;
      resolve(prior[item.m_index], tick, rules.combatDefaults());
    }
  }
  updateThreats(tick, rules);
  return receipts;
}

CombatReceipt CombatSpace::accept(const CombatAction& action, Tick tick,
                                  TimePoint now, SpaceRules& rules) {
  auto it = m_actors.find(action.m_binding.m_entity);
  if (it == m_actors.end() || it->second.m_binding != action.m_binding) {
    return {InputResult::Stale, tick};
  }
  auto& actor = it->second;
  const auto id = action.m_requestId;
  if (id == 0 || !std::isfinite(action.m_aimX) || !std::isfinite(action.m_aimZ))
    return {InputResult::Invalid, tick};
  if (id <= actor.m_departedRequest) return {InputResult::Stale, tick};
  if (id <= actor.m_highRequest && actor.m_highRequest - id >= REQUEST_WINDOW) {
    return {InputResult::Stale, tick};
  }
  auto known = actor.m_history.find(id);
  if (known != actor.m_history.end()) {
    const auto& record = known->second;
    if (std::tie(record.m_actionId, record.m_target, record.m_targetGeneration,
                 record.m_aimX, record.m_aimZ) ==
        std::tie(action.m_actionId, action.m_target, action.m_targetGeneration,
                 action.m_aimX, action.m_aimZ))
      return record.m_receipt;
    return {InputResult::Invalid, tick};
  }
  const CombatReceipt receipt{now >= action.m_validUntil
                                  ? InputResult::Expired
                                  : cast(action, tick, rules, actor),
                              tick};
  if (receipt.m_result == InputResult::Busy) return receipt;
  actor.m_highRequest = std::max(id, actor.m_highRequest);
  if (actor.m_highRequest >= REQUEST_WINDOW) {
    actor.m_history.erase(
        actor.m_history.begin(),
        actor.m_history.upper_bound(actor.m_highRequest - REQUEST_WINDOW));
  }
  actor.m_history.emplace(
      id, CombatRecord{action.m_actionId, action.m_target,
                       action.m_targetGeneration, action.m_aimX, action.m_aimZ,
                       receipt});
  return receipt;
}

InputResult CombatSpace::cast(const CombatAction& action, Tick tick,
                              SpaceRules& rules, CombatActor& actor) {
  if (actor.m_control || actor.m_life == LifeState::Dead)
    return InputResult::Invalid;
  if (actor.m_life != LifeState::Alive || itemLocked(actor))
    return InputResult::Busy;
  const auto* rule = rules.action(action.m_actionId);
  if (!rule) return InputResult::Invalid;
  std::erase_if(actor.m_cooldowns,
                [tick](const auto& item) { return item.second <= tick; });
  if (actor.m_cooldowns.contains(action.m_actionId))
    return InputResult::Invalid;
  if (rule->m_query == RuleQuery::Instant) {
    const auto target = m_actors.find(action.m_target);
    if (target == m_actors.end() ||
        target->second.m_binding.m_generation != action.m_targetGeneration) {
      return InputResult::Invalid;
    }
    if (target->second.m_life == LifeState::Dead) return InputResult::Invalid;
    if (target->second.m_life != LifeState::Alive || itemLocked(target->second))
      return InputResult::Busy;
  }
  const double length =
      std::hypot(double(action.m_aimX), double(action.m_aimZ));
  if (rule->m_query == RuleQuery::Projectile && !length) {
    return InputResult::Invalid;
  }
  if ((rule->m_query == RuleQuery::Projectile || rule->m_delayTicks) &&
      m_outstanding >= MAX_PENDING)
    return InputResult::Busy;
  const auto values = evaluateCast(action, tick, rules, actor.m_health, actor.m_resource);
  if (!values) return InputResult::Invalid;
  auto effect = Effect{.m_source = actor.m_binding,
                       .m_request = action.m_requestId,
                       .m_target = action.m_target,
                       .m_targetGeneration = action.m_targetGeneration,
                       .m_rule = *rule,
                       .m_cast = *values,
                       .m_due = AddTicks(tick, rule->m_delayTicks),
                       .m_aimX = length ? float(action.m_aimX / length) : 0,
                       .m_aimZ = length ? float(action.m_aimZ / length) : 0,
                       .m_remaining = rule->m_rangeMeters};
  actor.m_resource -= values->m_cost;
  actor.m_lastAction = action.m_actionId;
  if (rule->m_cooldownTicks) {
    actor.m_cooldowns[action.m_actionId] =
        AddTicks(tick, rule->m_cooldownTicks);
  }
  rules.restoreState(values->m_nextState);
  if (effect.m_due <= tick) {
    resolve(effect, tick, rules.combatDefaults());
  } else {
    m_pending.push_back(effect);
    ++m_outstanding;
  }
  return InputResult::Applied;
}

void CombatSpace::resolve(Effect effect, Tick tick,
                          const CombatDefaults& defaults) {
  const auto caster = m_actors.find(effect.m_source.m_entity);
  if (caster == m_actors.end() ||
      caster->second.m_binding.m_generation != effect.m_source.m_generation)
    return;
  auto& source = caster->second;
  if (!effect.m_flying && source.m_life != LifeState::Alive) return;
  const auto origin = phasePosition(effect.m_source.m_entity);
  switch (effect.m_rule.m_query) {
    case RuleQuery::Self:
      apply(effect, source, tick, origin, defaults);
      return;
    case RuleQuery::Instant: {
      auto it = m_actors.find(effect.m_target);
      if (it == m_actors.end() ||
          it->second.m_binding.m_generation != effect.m_targetGeneration)
        return;
      ++m_metrics.m_skillCandidates;
      const auto pos = phasePosition(effect.m_target);
      if (Length(Difference(pos, origin)) <= effect.m_rule.m_rangeMeters &&
          !m_map.rayFraction(origin, pos)) {
        apply(effect, it->second, tick, origin, defaults);
      }
      return;
    }
    case RuleQuery::Area: {
      auto visible = candidates(origin, origin, effect.m_rule.m_radiusMeters);
      // 击退可能把目标移出当前索引的查询范围。用其阶段位置补齐候选。
      for (const auto& [id, position] : m_displaced) visible.push_back(id);
      std::sort(visible.begin(), visible.end());
      visible.erase(std::unique(visible.begin(), visible.end()), visible.end());
      std::vector<unsigned char> hits(visible.size());
      m_metrics.m_skillCandidates += visible.size();
      RunPhase(
          m_pool, m_phase, visible.size(),
          [&](std::size_t i) {
            const auto id = visible[i];
            const auto pos = phasePosition(id);
            hits[i] = id != effect.m_source.m_entity &&
                      Length(Difference(pos, origin)) <=
                          effect.m_rule.m_radiusMeters &&
                      !m_map.rayFraction(origin, pos).has_value();
          },
          m_metrics);
      for (std::size_t i = 0; i < hits.size(); ++i) {
        if (!hits[i]) continue;
        const auto id = visible[i];
        apply(effect, m_actors.at(id), tick, origin, defaults);
      }
      return;
    }
    case RuleQuery::Projectile:
      if (effect.m_flying) {
        const auto start = Clock::now();
        ++m_metrics.m_projectiles;
        fly(effect, tick, defaults);
        m_metrics.m_projectileMicros +=
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() -
                                                                  start)
                .count();
      } else {
        effect.m_position = origin;
        effect.m_flying = true;
        effect.m_due = AddTicks(tick, 1);
        m_pending.push_back(effect);
        ++m_outstanding;
      }
      return;
  }
}

RuleSweep CombatSpace::trace(Position from, Position to, float radius,
                             float body_radius, float end_time, Id source,
                             size_t budget) const {
  RuleSweep outcome{true, {}};
  const auto wall = m_map.sweep(from, to, radius);
  const auto ray = radius == 0 ? m_map.rayFraction(from, to) : std::nullopt;
  if (wall || ray) {
    outcome.m_hit = RuleContact{wall ? wall->m_fraction : *ray, 0, 0};
  }
  const float initial = outcome.m_hit ? outcome.m_hit->m_fraction * end_time
                                      : std::numeric_limits<float>::infinity();
  const float reach = radius + body_radius;
  const float margin = reach + m_maxTravel;
  std::vector<Id> ids;
  if (budget == std::numeric_limits<size_t>::max()) {
    ids = candidates(from, to, margin);
  } else {
    const float width = Length(Difference(to, from)) * 0.5f + margin;
    auto limited = m_grid.nearby(At(from, to, 0.5f),
                                 std::nextafter(width, INFINITY), budget);
    if (!limited) return {};
    ids = std::move(*limited);
  }
  if (budget != std::numeric_limits<size_t>::max()) {
    for (const auto id : ids) {
      if (id == source) continue;
      auto path = m_paths.find(id);
      const size_t visits = path == m_paths.end() ? 1 : path->second.size() - 1;
      if (visits > budget) return {};
      budget -= visits;
    }
  }
  std::vector<float> times(ids.size(), initial);
  RunPhase(
      m_pool, m_phase, ids.size(),
      [&](size_t index) {
        const Id id = ids[index];
        if (id == source || m_actors.at(id).protectedFromContact()) return;
        auto& earliest = times[index];
        const auto& actor = m_actors.at(id);
        auto test_segment = [&](float t0, Position a, float t1, Position b) {
          if (t0 >= end_time || t0 >= earliest || t1 <= t0) return;
          const auto limit = std::min(t1, end_time);
          b = At(a, b, (limit - t0) / (t1 - t0));
          const auto start = At(from, to, t0 / end_time);
          const auto end = At(from, to, limit / end_time);
          auto relative = Difference(start, a);
          relative.m_y = start.m_y - a.m_y;
          auto drift = Difference(Difference(end, start), Difference(b, a));
          drift.m_y = (end.m_y - start.m_y) - (b.m_y - a.m_y);
          if (auto hit = ContactTime(relative, drift, reach, true)) {
            const auto time = std::lerp(t0, limit, *hit);
            if (time < earliest) {
              earliest = time;
            }
          }
        };
        if (auto path = m_paths.find(id); path != m_paths.end()) {
          for (size_t i = 1; i < path->second.size(); ++i) {
            const auto& [t0, a] = path->second[i - 1];
            const auto& [t1, b] = path->second[i];
            test_segment(t0, a, t1, b);
          }
        } else {
          test_segment(0, actor.m_position, 1, actor.m_position);
        }
      },
      m_metrics);
  auto first = std::min_element(times.begin(), times.end());
  if (first != times.end() && *first < initial) {
    const auto id = ids[std::distance(times.begin(), first)];
    outcome.m_hit = RuleContact{*first / end_time, id,
                                m_actors.at(id).m_binding.m_generation};
  }
  return outcome;
}

void CombatSpace::fly(Effect effect, Tick tick,
                      const CombatDefaults& defaults) {
  const auto from = effect.m_position;
  const float travel =
      std::min(effect.m_rule.m_projectileStepMeters, effect.m_remaining);
  const float end_time = travel / effect.m_rule.m_projectileStepMeters;
  const auto to = Offset(from, {effect.m_aimX, 0, effect.m_aimZ}, travel);
  const auto contact =
      trace(from, to, effect.m_rule.m_radiusMeters, defaults.m_bodyRadiusMeters,
            end_time, effect.m_source.m_entity,
            std::numeric_limits<size_t>::max())
          .m_hit;
  if (contact && contact->m_entity) {
    apply(effect, m_actors.at(contact->m_entity), tick, from, defaults);
  } else if (!contact && m_map.contains(to) && travel < effect.m_remaining) {
    effect.m_position = to;
    effect.m_remaining -= travel;
    effect.m_due = AddTicks(tick, 1);
    m_pending.push_back(effect);
    ++m_outstanding;
  }
}

void CombatSpace::apply(const Effect& effect, CombatActor& target, Tick tick,
                        Position origin, const CombatDefaults& defaults) {
  if (target.m_life != LifeState::Alive) return;
  const auto& cast = effect.m_cast;
  // 即使效果在失联前已受理，最终生命与位移仍按生效步的保护资格裁决。
  if ((target.protectedFromContact() || EffectWindow<Tick>{0, target.m_dodgeUntil}.active(tick)) &&
      (cast.m_healthDelta < 0 || cast.m_knockbackMeters > 0))
    return;
  auto change = [&cast](int current) {
    return ChangeAttribute(current, cast.m_healthDelta, std::numeric_limits<int>::max());
  };
  if (itemLocked(target)) {
    m_itemBarrier->m_applyHealth = change(m_itemBarrier->m_applyHealth);
    m_itemBarrier->m_cancelHealth = change(m_itemBarrier->m_cancelHealth);
  } else {
    target.m_health = change(target.m_health);
    if (!target.m_health && m_rewards.contains(target.m_binding.m_entity)) {
      target.m_killer = effect.m_source.m_entity;
      target.m_pendingReward = m_rewards.at(target.m_binding.m_entity);
      target.m_pendingReward.m_recipient = cast.m_recipient;
      target.m_life = LifeState::Pending;
      return;
    }
  }
  if (cast.m_dodgeTicks) {
    ExtendEffect(target.m_dodgeUntil, AddTicks(tick, cast.m_dodgeTicks));
  }
  if (cast.m_knockbackMeters == 0) return;
  const auto from = target.m_position;
  const auto direction =
      Difference(phasePosition(target.m_binding.m_entity), origin);
  const auto distance = Length(direction);
  if (distance <= CONTACT_EPSILON) return;
  const auto to = Offset(from, direction, cast.m_knockbackMeters / distance);
  // 击退在战斗阶段生效。保留此前移动阶段的轨迹供本步飞行物扫掠。
  const auto id = target.m_binding.m_entity;
  m_displaced.try_emplace(id, from);
  auto prior_paths = std::move(m_paths);
  prior_paths.try_emplace(id, Trajectory{{0, from}, {1, from}});
  const float previous = m_maxTravel;
  moveActors({{id, to}}, defaults);
  m_paths = std::move(prior_paths);
  m_maxTravel = previous + Length(Difference(from, target.m_position));
}

}  // namespace pop
