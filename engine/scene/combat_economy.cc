// Scene 在每个 Tick 采纳世界库已确认的出生、死亡和消耗品决定。
// 访问经济邮箱只交换值副本，规则给出奖励与效果，战斗线程持有唯一可变生命值。
#include <algorithm>
#include <limits>
#include <utility>

#include "engine/scene/combat_space.h"

namespace pop {
namespace {

// 在生命值可表示的范围内做数量乘法，先限制份数避免外来数量溢出。
int HealthAfter(int health, int delta, Id quantity) {
  const int limit = std::numeric_limits<int>::max();
  if (!delta) return health;
  const auto magnitude = delta > 0 ? int64_t(delta) : -int64_t(delta);
  const auto room = delta > 0 ? limit - health : health;
  if (quantity > static_cast<Id>(room / magnitude))
    return delta > 0 ? limit : 0;
  return int(health + int64_t(quantity) * delta);
}

}  // namespace

void CombatSpace::setEconomy(std::shared_ptr<SceneEconomy> economy,
                             std::map<Id, LifeReward> rewards,
                             std::map<Id, int> item_health) {
  m_economy = std::move(economy);
  m_rewards = std::move(rewards);
  m_itemHealth = std::move(item_health);
  m_recovering = bool(m_economy);
}

bool CombatSpace::itemLocked(const CombatActor& actor) const {
  return m_itemBarrier &&
         m_itemBarrier->m_character == actor.m_binding.m_entity &&
         m_itemBarrier->m_generation == actor.m_binding.m_generation;
}

bool CombatSpace::advanceEconomy(bool allow_decisions) {
  if (!m_economy) return true;
  for (const auto& [id, reward] : m_rewards) {
    const auto found = m_actors.find(id);
    if (found == m_actors.end()) continue;
    auto& actor = found->second;
    if (actor.m_life == LifeState::Dead) continue;
    if (actor.m_killer && allow_decisions) actor.m_deathSubmitted = true;
    const Id killer = actor.m_deathSubmitted ? actor.m_killer : 0;
    actor.m_life = m_economy->life(id, actor.m_binding.m_generation, killer,
                                   killer ? actor.m_pendingReward : reward);
    if (actor.m_killer && actor.m_life == LifeState::Alive)
      actor.m_life = LifeState::Pending;
    if (actor.m_life == LifeState::Dead) {
      actor.m_health = 0;
      actor.m_killer = 0;
      actor.m_pendingReward = {};
      actor.m_deathSubmitted = false;
    }
  }

  if (m_itemBarrier) {
    // 重启时另一笔扣除可能排在查询页首。用检查点中保存的原操作重取
    // 或重提既有决定，防止排序靠前的新请求长期阻挡已持有的屏障。
    SceneItemEffect original{.m_operation = m_itemBarrier->m_operation,
                             .m_character = m_itemBarrier->m_character,
                             .m_generation = m_itemBarrier->m_generation,
                             .m_item = 0,
                             .m_quantity = 0,
                             .m_sequence = 0,
                             .m_afterHealth = m_itemBarrier->m_decidedHealth};
    m_economy->decide(original, true, original.m_afterHealth);
  }

  // 同一页决定按序重演；忙场的启动恢复跨多个 Tick 分批继续。
  constexpr unsigned MAX_DECISIONS_PER_TICK = 32;
  for (unsigned i = 0; i < MAX_DECISIONS_PER_TICK; ++i) {
    const auto effect = m_economy->nextEffect(m_effectSeq);
    if (!effect) break;
    auto it = m_actors.find(effect->m_character);
    const bool same = it != m_actors.end() &&
                      it->second.m_binding.m_generation == effect->m_generation;
    if (effect->m_sequence) {
      if (effect->m_sequence <= m_effectSeq) break;
      const bool own =
          m_itemBarrier && m_itemBarrier->m_operation == effect->m_operation;
      if (same && own) {
        auto& actor = it->second;
        actor.m_health = effect->m_apply ? m_itemBarrier->m_applyHealth
                                         : m_itemBarrier->m_cancelHealth;
      } else if (same && effect->m_apply) {
        it->second.m_health = effect->m_afterHealth;
      }
      if (own) m_itemBarrier.reset();
      m_effectSeq = effect->m_sequence;
      continue;
    }

    // 后台按 Space 仅交付一笔未决操作。检查点若已包含该决定的原始
    // 提议，重试必须用相同的绝对值，即使此后已有命中等待发布。
    if (!allow_decisions && !m_itemBarrier) break;
    const auto rule = m_itemHealth.find(effect->m_item);
    // 未进入世界决定的主动消耗在保护中不启动，已确认的结果按原号安装。
    if (!m_itemBarrier && same && !it->second.m_control &&
        it->second.m_health > 0 &&
        it->second.m_character == effect->m_character &&
        rule != m_itemHealth.end() && effect->m_quantity > 0) {
      const int health = it->second.m_health;
      const int after = HealthAfter(health, rule->second, effect->m_quantity);
      m_itemBarrier = ItemBarrier{effect->m_operation,
                                  effect->m_character,
                                  effect->m_generation,
                                  after,
                                  after,
                                  health};
    }
    const bool apply =
        m_itemBarrier && m_itemBarrier->m_operation == effect->m_operation;
    // 恢复时可以同时看到新扣除和检查点内旧的在途决定。先恢复旧号。
    if (m_itemBarrier && !apply) break;
    m_economy->decide(*effect, apply,
                      apply ? m_itemBarrier->m_decidedHealth : 0);
    break;
  }
  if (m_recovering && m_economy->recovered(m_effectSeq)) m_recovering = false;
  return !m_recovering;
}

}  // namespace pop
