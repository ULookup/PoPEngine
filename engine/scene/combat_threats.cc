// 从已受理的前摇和在途弹体生成提前预警，预警数据仅用于观察者复制。
#include <algorithm>
#include <cmath>
#include <limits>
#include <tuple>

#include "engine/scene/combat_space.h"

namespace pop {
namespace {

// 一次观察结果内保留最近到达的威胁及有限的重取窗口。
constexpr std::size_t NOTICE_LIMIT = 64;
constexpr Tick NOTICE_GRACE = 6;      // 受击后可补取的服务器步数。
constexpr Tick FLIGHT_LOOKAHEAD = 4;  // 当前弹体轨迹向前预测的步数。

// 近似预测只影响发送优先级，过期、重复和相同生效时刻按身份稳定排序。
auto NoticeOrder(const ThreatNotice& notice) {
  return std::tuple{notice.m_impactTick, notice.m_source,
                    notice.m_sourceGeneration, notice.m_request};
}

}  // namespace

void CombatSpace::updateThreats(Tick tick, const SpaceRules& rules) {
  m_overflow.clear();
  for (auto it = m_threats.begin(); it != m_threats.end();) {
    std::erase_if(it->second, [tick](const auto& notice) {
      return tick > notice.m_impactTick &&
             tick - notice.m_impactTick > NOTICE_GRACE;
    });
    if (it->second.empty())
      it = m_threats.erase(it);
    else
      ++it;
  }
  for (const auto& effect : m_pending) {
    if (effect.m_cast.m_healthDelta >= 0 && !effect.m_cast.m_knockbackMeters)
      continue;
    auto source = m_actors.find(effect.m_source.m_entity);
    if (source == m_actors.end() ||
        source->second.m_binding.m_generation != effect.m_source.m_generation)
      continue;
    const auto origin = source->second.m_position;
    auto warn = [&](Id target, Tick impact) {
      if (target == effect.m_source.m_entity) return;
      auto& notices = m_threats[target];
      auto same =
          std::find_if(notices.begin(), notices.end(), [&](const auto& n) {
            return n.m_request == effect.m_request &&
                   n.m_source == effect.m_source.m_entity &&
                   n.m_sourceGeneration == effect.m_source.m_generation;
          });
      if (same != notices.end()) {
        same->m_impactTick = impact;
        return;
      }
      ThreatNotice n{effect.m_source.m_entity, effect.m_source.m_generation,
                     effect.m_request,         impact,
                     effect.m_rule.m_actionId, tick};
      if (notices.size() < NOTICE_LIMIT)
        notices.push_back(n);
      else {
        m_overflow.insert(target);
        auto last = std::ranges::max_element(notices, {}, NoticeOrder);
        if (NoticeOrder(n) < NoticeOrder(*last)) *last = n;
      }
    };
    if (effect.m_rule.m_query == RuleQuery::Instant) {
      auto target = m_actors.find(effect.m_target);
      if (target != m_actors.end() &&
          target->second.m_binding.m_generation == effect.m_targetGeneration) {
        warn(effect.m_target, effect.m_due);
      }
    } else if (effect.m_rule.m_query == RuleQuery::Area) {
      for (auto id : candidates(origin, origin, effect.m_rule.m_radiusMeters)) {
        if (!m_map.rayFraction(origin, m_actors.at(id).m_position))
          warn(id, effect.m_due);
      }
    } else if (effect.m_flying) {
      const auto start = effect.m_position;
      const float speed = effect.m_rule.m_projectileStepMeters;
      float length = std::min(effect.m_remaining, speed * FLIGHT_LOOKAHEAD);
      Position end{start.m_x + length * effect.m_aimX, start.m_y,
                   start.m_z + length * effect.m_aimZ};
      if (auto wall = m_map.sweep(start, end, effect.m_rule.m_radiusMeters)) {
        length *= wall->m_fraction;
      } else if (effect.m_rule.m_radiusMeters == 0) {
        if (auto wall = m_map.rayFraction(start, end)) length *= *wall;
      }
      end.m_x = start.m_x + length * effect.m_aimX;
      end.m_z = start.m_z + length * effect.m_aimZ;
      const float reach = rules.combatDefaults().m_bodyRadiusMeters +
                          effect.m_rule.m_radiusMeters;
      const double allowance = rules.stepMeters() * FLIGHT_LOOKAHEAD;
      for (auto id : candidates(start, end, float(reach + allowance))) {
        const auto pos = m_actors.at(id).m_position;
        const double dx = pos.m_x - start.m_x, dz = pos.m_z - start.m_z;
        const auto along = dx * effect.m_aimX + dz * effect.m_aimZ;
        if (along < -reach || along > length + reach) continue;
        const auto time =
            std::max(1.0, std::ceil(std::max(0.0, along) / speed));
        const auto cross = std::abs(dx * effect.m_aimZ - dz * effect.m_aimX);
        if (cross <= reach + time * rules.stepMeters() &&
            !m_map.rayFraction(start, pos))
          warn(id, tick + static_cast<Tick>(time));
      }
    }
  }
  for (auto& [id, notices] : m_threats)
    std::ranges::sort(notices, {}, NoticeOrder);
}

}  // namespace pop
