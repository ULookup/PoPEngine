// 在 Tick 安全点保存及恢复战斗动作、飞行物、冷却与防重水位，索引按位姿重建。
#include <cmath>
#include <set>
#include <stdexcept>
#include <utility>

#include "engine/scene/combat_space.h"
#include "space_checkpoint.pb.h"

namespace pop {
namespace {

// 拒绝不完整的恢复包，调用方仍持有旧场的全部状态。
void Require(bool condition, const char* reason) {
  if (!condition) throw std::invalid_argument(reason);
}

// 私有持久格式使用独立编号，使运行时枚举增加成员后仍可读旧记录。
unsigned EncodeResult(InputResult result) {
  switch (result) {
    case InputResult::Applied:
      return 1;
    case InputResult::Expired:
      return 2;
    case InputResult::Invalid:
      return 3;
    default:
      throw std::logic_error("unrecordable combat result");
  }
}

// 将持久的请求终态恢复为可以经原入口返回的回执。
InputResult ReadResult(unsigned result) {
  switch (result) {
    case 1:
      return InputResult::Applied;
    case 2:
      return InputResult::Expired;
    case 3:
      return InputResult::Invalid;
    default:
      throw std::invalid_argument("invalid combat record result");
  }
}

// 返回查询在恢复格式中的固定编号。
unsigned EncodeQuery(RuleQuery query) {
  switch (query) {
    case RuleQuery::Self:
      return 1;
    case RuleQuery::Instant:
      return 2;
    case RuleQuery::Area:
      return 3;
    case RuleQuery::Projectile:
      return 4;
  }
  throw std::logic_error("unknown combat query");
}

// 解析受理时保存的动作类型，未知编号拒绝整份快照。
RuleQuery ReadQuery(unsigned query) {
  switch (query) {
    case 1:
      return RuleQuery::Self;
    case 2:
      return RuleQuery::Instant;
    case 3:
      return RuleQuery::Area;
    case 4:
      return RuleQuery::Projectile;
    default:
      throw std::invalid_argument("invalid combat query image");
  }
}

// 距离、速度和半径仅接受有限非负值。
bool Nonnegative(float value) { return std::isfinite(value) && value >= 0; }

}  // namespace

void CombatSpace::save(checkpoint::SpaceImage& image) const {
  image.set_schema(m_economy ? 3 : 2);
  image.set_applied_effect_seq(m_effectSeq);
  if (m_itemBarrier) {
    auto* barrier = image.mutable_item_barrier();
    barrier->set_operation(m_itemBarrier->m_operation);
    barrier->set_character(m_itemBarrier->m_character);
    barrier->set_generation(m_itemBarrier->m_generation);
    barrier->set_decided_health(m_itemBarrier->m_decidedHealth);
    barrier->set_apply_health(m_itemBarrier->m_applyHealth);
    barrier->set_cancel_health(m_itemBarrier->m_cancelHealth);
  }
  for (auto& entity : *image.mutable_entities()) {
    const auto& actor = m_actors.at(entity.entity_id());
    auto* out = entity.mutable_combat();
    out->set_health(actor.m_health);
    out->set_resource(actor.m_resource);
    out->set_dodge_until(actor.m_dodgeUntil);
    out->set_high_request(actor.m_highRequest);
    out->set_departed_request(actor.m_departedRequest);
    out->set_last_action(actor.m_lastAction);
    out->set_pending_killer(actor.m_killer);
    out->set_character(actor.m_character);
    out->set_pending_recipient(actor.m_pendingReward.m_recipient);
    out->set_pending_reward_item(actor.m_pendingReward.m_item);
    out->set_pending_reward_quantity(actor.m_pendingReward.m_quantity);
    out->set_submitted_death(actor.m_deathSubmitted);
    out->set_settled_death(actor.m_life == LifeState::Dead);
    for (const auto& [action, until] : actor.m_cooldowns) {
      if (until > image.tick()) (*out->mutable_cooldowns())[action] = until;
    }
    for (const auto& [id, record] : actor.m_history) {
      auto* saved = out->add_records();
      saved->set_request(id);
      saved->set_action(record.m_actionId);
      saved->set_target(record.m_target);
      saved->set_target_generation(record.m_targetGeneration);
      saved->set_aim_x(record.m_aimX);
      saved->set_aim_z(record.m_aimZ);
      saved->set_result(EncodeResult(record.m_receipt.m_result));
      saved->set_tick(record.m_receipt.m_tick);
    }
  }
  for (const auto& effect : m_pending) {
    auto* out = image.add_combat_effects();
    out->set_source(effect.m_source.m_entity);
    out->set_source_generation(effect.m_source.m_generation);
    out->set_request(effect.m_request);
    out->set_target(effect.m_target);
    out->set_target_generation(effect.m_targetGeneration);
    out->set_action(effect.m_rule.m_actionId);
    out->set_priority(effect.m_rule.m_priority);
    out->set_query(EncodeQuery(effect.m_rule.m_query));
    out->set_range_meters(effect.m_rule.m_rangeMeters);
    out->set_radius_meters(effect.m_rule.m_radiusMeters);
    out->set_step_meters(effect.m_rule.m_projectileStepMeters);
    out->set_health_delta(effect.m_cast.m_healthDelta);
    out->set_reward_recipient(effect.m_cast.m_recipient);
    out->set_knockback_meters(effect.m_cast.m_knockbackMeters);
    out->set_dodge_ticks(effect.m_cast.m_dodgeTicks);
    out->set_due(effect.m_due);
    out->set_flying(effect.m_flying);
    out->set_x(effect.m_position.m_x);
    out->set_y(effect.m_position.m_y);
    out->set_z(effect.m_position.m_z);
    out->set_aim_x(effect.m_aimX);
    out->set_aim_z(effect.m_aimZ);
    out->set_remaining_meters(effect.m_remaining);
  }
}

std::string CombatSpace::depart(EntityBinding binding, Tick tick,
                                const CombatDefaults& rules) {
  const auto& actor = m_actors.at(binding.m_entity);
  Require(actor.m_binding == binding && actor.m_character &&
              !itemLocked(actor) && !m_recovering,
          "avatar awaits settlement");
  checkpoint::AvatarCarry image;
  image.set_character(actor.m_character);
  image.set_generation(binding.m_generation);
  image.set_high_request(actor.m_highRequest);
  if (rules.m_transferHealth) image.set_health(actor.m_health);
  if (rules.m_transferResource) image.set_resource(actor.m_resource);
  if (rules.m_transferDodge && actor.m_dodgeUntil > tick)
    image.set_dodge_ticks(actor.m_dodgeUntil - tick);
  if (rules.m_transferCooldowns) {
    for (const auto& [action, until] : actor.m_cooldowns)
      if (until > tick)
        (*image.mutable_cooldown_ticks())[action] = until - tick;
  }
  Require(image.ByteSizeLong() <= 4096, "avatar transfer exceeds budget");
  auto bytes = image.SerializeAsString();
  removeAvatar(binding.m_entity);
  return bytes;
}

void CombatSpace::removeAvatar(Id entity) {
  std::erase_if(m_pending, [&](const auto& effect) {
    return effect.m_source.m_entity == entity || effect.m_target == entity;
  });
  m_outstanding = m_pending.size();
  if (m_itemBarrier && m_itemBarrier->m_character == entity)
    m_itemBarrier.reset();
  m_actors.erase(entity);
  m_grid.erase(entity);
  m_threats.erase(entity);
  m_overflow.erase(entity);
  for (auto& [target, notices] : m_threats) {
    std::erase_if(
        notices, [&](const auto& notice) { return notice.m_source == entity; });
  }
}

void CombatSpace::importAvatar(EntityBinding binding, Tick tick,
                               const std::string& carry) {
  checkpoint::AvatarCarry image;
  Require(image.ParseFromString(carry) &&
              binding.m_entity == image.character() &&
              binding.m_generation == image.generation() &&
              image.health() >= 0 && image.resource() >= 0,
          "invalid avatar transfer image");
  auto& actor = m_actors.at(binding.m_entity);
  if (image.has_health()) actor.m_health = image.health();
  if (image.has_resource()) actor.m_resource = image.resource();
  actor.m_departedRequest = image.high_request();
  actor.m_highRequest = image.high_request();
  actor.m_dodgeUntil = tick + image.dodge_ticks();
  for (const auto& [action, remaining] : image.cooldown_ticks())
    actor.m_cooldowns[action] = tick + remaining;
}

void CombatSpace::restore(const checkpoint::SpaceImage& image,
                          const CombatDefaults& defaults,
                          const std::map<Id, Position>& configured_spawns) {
  Require(image.schema() == (m_economy ? 3u : 2u) && defaults.m_health > 0 &&
              (m_economy ||
               (!image.applied_effect_seq() && !image.has_item_barrier())) &&
              static_cast<size_t>(image.combat_effects_size()) <= MAX_PENDING,
          "invalid combat checkpoint schema or capacity");
  CombatSpace next(m_map, m_phase.m_space, m_pool);
  if (m_economy) next.setEconomy(m_economy, m_rewards, m_itemHealth);
  for (const auto& entity : image.entities()) {
    const auto& saved = entity.combat();
    EntityBinding binding{entity.entity_id(), entity.generation(),
                          entity.session_epoch()};
    Position pos{entity.x(), entity.y(), entity.z()};
    // Schema 2 的旧快照没有角色字段；动态入场与预置实体始终互斥。
    const Id character =
        configured_spawns.contains(binding.m_entity) ? 0 : binding.m_entity;
    Require(entity.has_combat() && entity.has_x() && entity.has_y() &&
                entity.has_z() && !next.m_actors.contains(binding.m_entity) &&
                (image.schema() == 2 || saved.character() == character) &&
                next.bind(binding, pos, defaults, character) &&
                saved.health() >= 0 && saved.resource() >= 0 &&
                static_cast<Id>(saved.records_size()) <= REQUEST_WINDOW,
            "invalid combat actor image");
    auto& actor = next.m_actors.at(binding.m_entity);
    actor.m_health = saved.health();
    actor.m_resource = saved.resource();
    actor.m_dodgeUntil = saved.dodge_until();
    actor.m_highRequest = saved.high_request();
    actor.m_departedRequest = saved.departed_request();
    actor.m_lastAction = saved.last_action();
    Require(!(saved.pending_killer() && saved.settled_death()) &&
                (!(saved.pending_killer() || saved.settled_death()) ||
                 (m_rewards.contains(binding.m_entity) && !saved.health())),
            "invalid economic life image");
    Require(!saved.submitted_death() || saved.pending_killer(),
            "death ticket without source");
    Require(saved.pending_killer()
                ? saved.pending_reward_item() && saved.pending_reward_quantity()
                : !(saved.pending_recipient() || saved.pending_reward_item() ||
                    saved.pending_reward_quantity()),
            "invalid pending life reward");
    actor.m_killer = saved.pending_killer();
    actor.m_pendingReward = {.m_item = saved.pending_reward_item(),
                             .m_quantity = saved.pending_reward_quantity(),
                             .m_recipient = saved.pending_recipient()};
    actor.m_deathSubmitted = saved.submitted_death();
    if (saved.settled_death()) actor.m_life = LifeState::Dead;
    for (const auto& [action, until] : saved.cooldowns()) {
      Require(action && until > image.tick(), "invalid cooldown image");
      actor.m_cooldowns.emplace(action, until);
    }
    for (const auto& r : saved.records()) {
      Require(r.request() && r.request() <= actor.m_highRequest &&
                  actor.m_highRequest - r.request() < REQUEST_WINDOW &&
                  r.tick() && r.tick() <= image.tick() &&
                  std::isfinite(r.aim_x()) && std::isfinite(r.aim_z()),
              "invalid combat retry window");
      CombatRecord record{
          r.action(), r.target(), r.target_generation(),
          r.aim_x(),  r.aim_z(),  {ReadResult(r.result()), r.tick()}};
      Require(actor.m_history.emplace(r.request(), record).second,
              "duplicate combat request image");
    }
    Require(actor.m_highRequest == actor.m_departedRequest ||
                actor.m_history.contains(actor.m_highRequest),
            "combat retry window missing high watermark");
  }

  std::set<std::pair<Id, Id>> pending;
  for (const auto& saved : image.combat_effects()) {
    auto source = next.m_actors.find(saved.source());
    Require(
        source != next.m_actors.end() && saved.action() && saved.request() &&
            saved.request() <= source->second.m_highRequest &&
            source->second.m_binding.m_generation ==
                saved.source_generation() &&
            pending.emplace(saved.source(), saved.request()).second &&
            saved.due() > image.tick() && Nonnegative(saved.radius_meters()) &&
            Nonnegative(saved.range_meters()) &&
            Nonnegative(saved.step_meters()) &&
            Nonnegative(saved.knockback_meters()) &&
            Nonnegative(saved.remaining_meters()) &&
            saved.remaining_meters() <= saved.range_meters() &&
            std::isfinite(saved.aim_x()) && std::isfinite(saved.aim_z()),
        "invalid pending combat effect");
    if (auto known = source->second.m_history.find(saved.request());
        known != source->second.m_history.end()) {
      Require(known->second.m_receipt.m_result == InputResult::Applied &&
                  known->second.m_actionId == saved.action() &&
                  known->second.m_target == saved.target() &&
                  known->second.m_targetGeneration == saved.target_generation(),
              "pending effect conflicts with recorded command");
    }
    const auto query = ReadQuery(saved.query());
    const Position pos{saved.x(), saved.y(), saved.z()};
    Require(!saved.flying() ||
                (query == RuleQuery::Projectile && m_map.contains(pos)),
            "invalid flying projectile location");
    if (query == RuleQuery::Projectile) {
      Require(
          saved.remaining_meters() > 0 && saved.step_meters() > 0 &&
              std::abs(std::hypot(saved.aim_x(), saved.aim_z()) - 1) < 1e-5f,
          "invalid projectile trajectory");
    }
    if (query == RuleQuery::Instant) {
      Require(saved.target() && saved.target_generation() &&
                  saved.range_meters() > 0,
              "invalid instant effect image");
    }
    if (query == RuleQuery::Area) {
      Require(saved.radius_meters() > 0, "invalid area effect image");
    }
    next.m_pending.push_back(
        Effect{.m_source = source->second.m_binding,
               .m_request = saved.request(),
               .m_target = saved.target(),
               .m_targetGeneration = saved.target_generation(),
               .m_rule = {.m_actionId = saved.action(),
                          .m_priority = saved.priority(),
                          .m_query = query,
                          .m_delayTicks = 0,
                          .m_rangeMeters = saved.range_meters(),
                          .m_radiusMeters = saved.radius_meters(),
                          .m_projectileStepMeters = saved.step_meters()},
               .m_cast = {.m_healthDelta = saved.health_delta(),
                          .m_knockbackMeters = saved.knockback_meters(),
                          .m_dodgeTicks = saved.dodge_ticks(),
                          .m_recipient = saved.reward_recipient()},
               .m_due = saved.due(),
               .m_position = pos,
               .m_aimX = saved.aim_x(),
               .m_aimZ = saved.aim_z(),
               .m_remaining = saved.remaining_meters(),
               .m_flying = saved.flying()});
  }
  if (image.has_item_barrier()) {
    const auto& b = image.item_barrier();
    auto it = next.m_actors.find(b.character());
    Require(b.operation().size() == 32 &&
                b.operation().find_first_not_of("0123456789abcdef") ==
                    std::string::npos &&
                it != next.m_actors.end() &&
                it->second.m_binding.m_generation == b.generation() &&
                it->second.m_character == b.character() &&
                b.decided_health() >= 0 && b.apply_health() >= 0 &&
                b.cancel_health() >= 0,
            "invalid durable item barrier");
    next.m_itemBarrier =
        ItemBarrier{b.operation(),      b.character(),    b.generation(),
                    b.decided_health(), b.apply_health(), b.cancel_health()};
  }
  m_itemBarrier = std::move(next.m_itemBarrier);
  m_effectSeq = image.applied_effect_seq();
  m_recovering = bool(m_economy);
  m_actors = std::move(next.m_actors);
  m_grid = std::move(next.m_grid);
  m_pending = std::move(next.m_pending);
  m_outstanding = m_pending.size();
  m_paths.clear();
  m_displaced.clear();
  m_maxTravel = 0;
}

}  // namespace pop
