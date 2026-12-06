// 使用正式 Scene 邮箱和可控
// Tick，核对战斗生效时序、移动阻挡与恢复后的权威结果。
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

#include "engine/core/config.h"
#include "engine/scene/map_simulation.h"
#include "engine/scene/scene_shard.h"
#include "engine/scene/space_management.h"

namespace {
using namespace pop;
namespace fs = std::filesystem;

// 两个隔离测试角色的初始绑定。
constexpr EntityBinding FIRST{83, 7, 2};
constexpr EntityBinding SECOND{84, 7, 2};

// 失败时 CTest 报告具体场景和可观察结果。
void Check(bool ok, const std::string& reason) {
  if (!ok) throw std::runtime_error(reason);
}

// 仅替换本例的出生点和规则资源，地图通过正式加载入口装配。
SpaceConfig Placement(const Config& config, Position a, Position b,
                      bool reversed, bool economy = false) {
  auto placement = config.m_spaces.front();
  auto scene = std::make_shared<MapConfig>(*placement.m_scene);
  const auto dir = fs::path(scene->m_rulesFile).parent_path();
  scene->m_rulesFile = (dir / "combat.lua").string();
  scene->m_ruleConfigFile =
      (dir / (reversed ? "combat_reversed.pb" : "combat.pb")).string();
  scene->m_viewRadius = 18;
  scene->m_spawns = {{FIRST, a}, {SECOND, b}};
  if (economy) {
    scene->m_economyEnabled = true;
    scene->m_spawns = {{SECOND, b, {93, 2}}};
    scene->m_itemHealth.emplace(71, 7);
  }
  placement.m_scene = scene;
  return placement;
}

// 一张真实地图的单写者分片，每次推进由用例决定，回执在发布后才可读。
class Arena {
 public:
  // 启动预热的 Space；需要恢复时由用例显式激活新代次。
  Arena(const Config& config, Position a, Position b, bool reversed = false,
        bool standby = false, std::shared_ptr<SceneEconomy> economy = {},
        PhaseQueries* pool = nullptr)
      : m_channel(Placement(config, a, b, reversed, bool(economy)),
                  config.m_budgets),
        m_scene([](SpaceChannel& channel, Work work, TimePoint now) {
          return channel.m_mailbox.post(
              {work.m_key.m_entity, now, Compute(work), {}}, now);
        }) {
    m_channel.m_economy = std::move(economy);
    const auto& placement = m_channel.m_config;
    m_scene.addSpace(m_channel, m_now,
                     CreateMapSimulation(m_vm.get(), placement.m_id,
                                         *placement.m_scene, pool),
                     true);
    if (!standby) {
      manage({SpaceAction::Activate, 1});
      if (m_channel.m_economy) attach(FIRST, a);
    }
  }

  // 经实际入场邮箱为玩家建立可信的角色身份，地图实体沿用静态出生路径。
  void attach(EntityBinding binding, Position spawn) {
    BindEntity request{.m_binding = binding,
                       .m_reply = {},
                       .m_ownerEpoch = m_channel.ownerEpoch(),
                       .m_spawn = spawn};
    auto result = request.m_reply.get_future();
    const auto admission = m_channel.m_mailbox.post(
        {binding.m_entity, m_now, std::move(request), {}}, m_now);
    Check(admission == Admission::Accepted,
          "player bind did not enter mailbox");
    step();
    Check(result.wait_for(Milliseconds{0}) == std::future_status::ready &&
              result.get() == RequestStatus::Completed,
          "player spawn did not bind character");
  }

  // 沿可靠输入通道提交离散动作，明示目标代次和有效期间。
  std::future<CombatReceipt> action(EntityBinding from, Id request, Id kind,
                                    EntityBinding target = {},
                                    Milliseconds ttl = Milliseconds{250}) {
    CombatAction command{.m_binding = from,
                         .m_ownerEpoch = m_channel.ownerEpoch(),
                         .m_requestId = request,
                         .m_actionId = kind,
                         .m_target = target.m_entity,
                         .m_targetGeneration = target.m_generation,
                         .m_aimX = 1,
                         .m_aimZ = 0,
                         .m_validUntil = m_now + ttl};
    auto reply = std::make_shared<std::promise<CombatReceipt>>();
    auto result = reply->get_future();
    const auto status =
        m_channel.m_mailbox.post({from.m_entity,
                                  m_now,
                                  command,
                                  {},
                                  [reply](InputResult code, Tick tick) {
                                    reply->set_value({code, tick});
                                  }},
                                 m_now);
    Check(status == Admission::Accepted, "action did not enter input lane");
    return result;
  }

  // 单步方向输入，下一个 Tick 开始前停止。
  void move(EntityBinding binding, Id seq, char direction,
            Milliseconds ttl = TICK_STEP + Milliseconds{1}) {
    ControlInput input{binding,
                       seq,
                       {static_cast<std::byte>(direction)},
                       m_now + ttl,
                       m_channel.ownerEpoch()};
    const auto status = m_channel.m_mailbox.post(
        {binding.m_entity, m_now, std::move(input), {}}, m_now);
    Check(status == Admission::Accepted, "movement not admitted");
  }

  // 以一步 50 ms 推进同场所有角色。
  void step() {
    m_now += TICK_STEP;
    m_scene.advance(m_now);
  }

  // 读取当前步的观测数据，包括对该绑定的威胁。
  ObserverView view(EntityBinding binding) const {
    return m_channel.observe(binding).value();
  }

  // 返回正式场景的已发布计数。
  PhaseMetrics metrics() const { return m_channel.snapshot().m_phases; }

  // 读取观察者可见实体的已发布状态。
  VisibleEntity observe(EntityBinding who, Id id) const {
    auto view = m_channel.observe(who);
    if (view) {
      for (auto actor : view->m_entities) {
        if (actor.m_entity == id) return actor;
      }
    }
    throw std::runtime_error("missing published actor " + std::to_string(id));
  }

  // 在已有管理通道执行冻结、恢复或激活，返回冻结包供新实例读取。
  std::shared_ptr<const checkpoint::SpaceImage> manage(
      SpaceCommand command,
      std::shared_ptr<const checkpoint::SpaceImage> image = {}) {
    auto req = std::make_shared<SpaceManagement>();
    req->m_command = std::move(command);
    req->m_image = std::move(image);
    auto done = req->m_reply.get_future();
    const auto status = m_channel.m_mailbox.post({0, m_now, req, {}}, m_now);
    Check(status == Admission::Accepted, "management request not admitted");
    step();
    Check(done.wait_for(Milliseconds{0}) == std::future_status::ready,
          "management request missed boundary");
    auto result = done.get();
    Check(result.m_ok, "management action failed: " + result.m_error);
    return req->m_image;
  }

 private:
  TimePoint m_now{};           // 用例独占的单调时钟。
  LuaVm m_vm = CreateLuaVm();  // 生命周期长于地图和规则上下文。
  SpaceChannel m_channel;      // 同场的真实邮箱和观察视图。
  SceneShard m_scene;          // 该场唯一的有序提交者。
};

// 已经推进过所属 Tick，未来值必须立即就绪。
CombatReceipt Result(std::future<CombatReceipt>& receipt,
                     InputResult expected) {
  Check(receipt.wait_for(Milliseconds{0}) == std::future_status::ready,
        "missing post-publication receipt");
  auto result = receipt.get();
  Check(result.m_result == expected && result.m_tick, "wrong action result");
  return result;
}

// 同组攻击和闪避交换配置优先级，反转生命结果；入队顺序不影响优先级。
void RulePriority(const Config& config) {
  for (bool reversed : {false, true}) {
    Arena arena(config, {2, 0, 2}, {4, 0, 2}, reversed);
    auto strike = arena.action(FIRST, 1, 1, SECOND);
    auto dodge = arena.action(SECOND, 1, 2);
    arena.step();
    const auto first = Result(strike, InputResult::Applied);
    const auto second = Result(dodge, InputResult::Applied);
    Check(first.m_tick == second.m_tick, "actions landed in different ticks");
    Check(
        arena.observe(FIRST, SECOND.m_entity).m_health == (reversed ? 90 : 100),
        "rule priority did not determine same-tick dodge");
  }
}

// 相同优先级的致命攻击争用同一提交步，交换入队次序后仍有同一结果。
void EqualPriority(const Config& config) {
  for (bool reverse_delivery : {false, true}) {
    Arena arena(config, {2, 0, 2}, {4, 0, 2});
    for (Id request = 1; request < 10; ++request) {
      arena.action(FIRST, request, 1, SECOND);
      arena.action(SECOND, request, 1, FIRST);
      arena.step();
    }
    const auto first = reverse_delivery ? SECOND : FIRST;
    const auto second = reverse_delivery ? FIRST : SECOND;
    arena.action(first, 10, 1, second);
    arena.action(second, 10, 1, first);
    arena.step();
    Check(arena.observe(FIRST, FIRST.m_entity).m_health == 10 &&
              arena.observe(SECOND, SECOND.m_entity).m_health == 0,
          "equal-priority outcome depended on arrival order");
  }
}

// 一步进入掩体，同一步判定晚到攻击。在前一位置先射击作为无遮挡对照。
void CurrentCover(const Config& config) {
  Arena arena(config, {4, 0, 3}, {9, 0, 3.5f});
  arena.action(FIRST, 1, 1, SECOND);
  arena.step();
  Check(arena.observe(SECOND, SECOND.m_entity).m_health == 90,
        "initial exposed target should be hit");
  auto late = arena.action(FIRST, 2, 1, SECOND);
  arena.move(SECOND, 1, 'z');
  arena.step();
  Result(late, InputResult::Applied);
  const auto current = arena.observe(SECOND, SECOND.m_entity);
  Check(current.m_z == 4.5f && current.m_lastInputSeq == 1 &&
            current.m_health == 90,
        "late hit used previous tick geometry");
  arena.move(SECOND, 2, 'z', Milliseconds{1});
  arena.step();
  auto stopped = arena.observe(SECOND, SECOND.m_entity);
  Check(stopped.m_z == current.m_z && stopped.m_lastInputSeq == 2,
        "expired movement left a stale client prediction watermark");
}

// 延迟范围在生效步重新选目标；指令退回、重复和脚本异常均不能重复扣费。
void DelayedArea(const Config& config) {
  Arena arena(config, {2, 0, 2}, {5.5f, 0, 2});
  auto accepted = arena.action(FIRST, 1, 7);
  auto duplicate = arena.action(FIRST, 1, 7);
  arena.step();
  const auto initial = Result(accepted, InputResult::Applied);
  Check(Result(duplicate, InputResult::Applied).m_tick == initial.m_tick,
        "same-tick duplicate failed");
  arena.move(SECOND, 1, 'x');
  arena.step();
  auto retry = arena.action(FIRST, 1, 7, {}, Milliseconds{0});
  auto expired = arena.action(FIRST, 2, 7, {}, Milliseconds{0});
  auto failure = arena.action(FIRST, 3, 6, SECOND);
  arena.step();
  Check(Result(retry, InputResult::Applied).m_tick == initial.m_tick,
        "expired retry lost original accepted tick");
  Result(expired, InputResult::Expired);
  Result(failure, InputResult::Invalid);
  Check(arena.observe(FIRST, FIRST.m_entity).m_resource == 97 &&
            arena.observe(SECOND, SECOND.m_entity).m_health == 100,
        "area sampled cast-time targets or failed cast consumed resource");
}

// 相向运动不会穿过对方；击退跨格后双方看到同一生命和坐标。
void MovementAndKnockback(const Config& config) {
  Arena arena(config, {2, 0, 2}, {3.5f, 0, 2});
  arena.move(FIRST, 1, 'x');
  arena.move(SECOND, 1, 'X');
  arena.step();
  auto a = arena.observe(FIRST, FIRST.m_entity);
  auto b = arena.observe(SECOND, SECOND.m_entity);
  Check(a.m_x > 2 && b.m_x < 3.5f && b.m_x - a.m_x >= 0.699f,
        "opposing actors crossed during the same tick");
  arena.action(FIRST, 1, 5, SECOND);
  arena.step();
  const auto seen = arena.observe(FIRST, SECOND.m_entity);
  const auto self = arena.observe(SECOND, SECOND.m_entity);
  Check(self.m_x > b.m_x + 2.9f && self.m_x == seen.m_x &&
            seen.m_health == 99 && seen.m_health == self.m_health &&
            seen.m_generation == SECOND.m_generation,
        "cross-grid knockback diverged between observers");
}

// 弹体从检查点接管后仍只命中一次，旧请求不能再次发射；掩体挡住另一发。
void ProjectileRecovery(const Config& config) {
  const Position origin{2, 0, 2};
  const Position target{7, 0, 2};
  Arena source(config, origin, target);
  auto cast = source.action(FIRST, 1, 4);
  source.step();
  const auto original = Result(cast, InputResult::Applied);
  auto image = source.manage({SpaceAction::Freeze, 1});
  Check(image && image->schema() == 2, "battle checkpoint has wrong schema");
  Arena successor(config, origin, target, false, true);
  successor.manage({SpaceAction::Restore, 2}, image);
  successor.manage({SpaceAction::Activate, 2});
  auto again = successor.action(FIRST, 1, 4);
  successor.step();
  Check(Result(again, InputResult::Applied).m_tick == original.m_tick,
        "takeover lost accepted projectile identity");
  Check(successor.observe(FIRST, FIRST.m_entity).m_resource == 95 &&
            successor.observe(SECOND, SECOND.m_entity).m_health == 85,
        "restored multi-grid projectile disappeared or hit twice");

  Arena cover(config, {3, 0, 6}, {10, 0, 6});
  cover.action(FIRST, 1, 4);
  cover.step();
  cover.step();
  cover.step();
  Check(cover.observe(SECOND, SECOND.m_entity).m_health == 100,
        "projectile crossed solid cover");
}

// 跨格弹体和角色在步中相交，运动起点和终点都在弹线宽度以外。
void CrossingTrajectory(const Config& config) {
  Arena arena(config, {2, 0, 2}, {5, 0, 1.5f});
  auto cast = arena.action(FIRST, 1, 4);
  arena.step();
  Result(cast, InputResult::Applied);
  arena.move(SECOND, 1, 'z');
  arena.step();
  const auto target = arena.observe(SECOND, SECOND.m_entity);
  Check(target.m_z == 2.5f && target.m_health == 85,
        "projectile missed a target crossing at half of the tick");
}

// 先执行的击退已跨出范围，后执行的范围效果仍取本步移动结束时的目标集合。
void PostMovementSnapshot(const Config& config) {
  Arena arena(config, {2, 0, 2}, {5, 0, 2});
  auto push = arena.action(FIRST, 1, 5, SECOND);
  auto area = arena.action(FIRST, 2, 3);
  arena.step();
  Result(push, InputResult::Applied);
  Result(area, InputResult::Applied);
  const auto target = arena.observe(SECOND, SECOND.m_entity);
  Check(target.m_x == 8 && target.m_health == 87,
        "earlier knockback changed area candidates within one combat phase");
}

// 游戏脚本用真实几何查询选择效果，过期目标身份在同一回调中触发整体撤销。
void ScriptGeometry(const Config& config) {
  Arena clear(config, {2, 0, 2}, {5, 0, 2});
  auto open = clear.action(FIRST, 1, 9, SECOND);
  clear.step();
  Result(open, InputResult::Applied);
  Check(clear.observe(FIRST, FIRST.m_entity).m_health == 91,
        "script failed to identify target on the clear sweep");
  auto stale = SECOND;
  ++stale.m_generation;
  auto wrong = clear.action(FIRST, 2, 9, stale);
  clear.step();
  Result(wrong, InputResult::Invalid);
  Check(clear.observe(FIRST, FIRST.m_entity).m_health == 91,
        "script used a target position from a different generation");

  Arena cover(config, {3, 0, 6}, {10, 0, 6});
  auto occluded = cover.action(FIRST, 1, 9, SECOND);
  cover.step();
  Result(occluded, InputResult::Applied);
  Check(cover.observe(FIRST, FIRST.m_entity).m_health == 99,
        "script failed to read the first occluding map shape");
}

// 导航结果回投与规则切换落在同一安全点时，首个新步遵守新包的速度上限。
void NavigationRelease(const Config& config) {
  const Position start{2, 0, 6};
  const Position other{14, 0, 10};
  Arena arena(config, start, other);
  arena.move(FIRST, 1, 'Z', TICK_STEP * 10);
  arena.step();

  const auto placement = Placement(config, start, other, false);
  auto rules = LoadRulePackage(placement.m_scene->m_ruleConfigFile,
                               placement.m_scene->m_rulesFile);
  ++rules.m_configId;
  rules.m_stepMeters = 0.25;
  arena.manage({.m_action = SpaceAction::SwitchRules,
                .m_epoch = 1,
                .m_rules = std::move(rules),
                .m_decisionSeq = 1});
  const auto first = arena.observe(FIRST, FIRST.m_entity);
  Check(std::hypot(first.m_x - start.m_x, first.m_z - start.m_z) <= 0.251f,
        "new rule consumed a route computed with the old step length");
  arena.step();
  const auto next = arena.observe(FIRST, FIRST.m_entity);
  const auto distance = std::hypot(next.m_x - start.m_x, next.m_z - start.m_z);
  Check(distance > 0 && distance <= 0.501f,
        "navigation did not resume with the installed rule budget");
}

// 冷却中的新指令被拒绝，到期后可再次执行同一动作。
void Cooldown(const Config& config) {
  Arena arena(config, {2, 0, 2}, {4, 0, 2});
  arena.action(FIRST, 1, 8);
  arena.step();
  auto early = arena.action(FIRST, 2, 8);
  arena.step();
  Result(early, InputResult::Invalid);
  arena.step();
  auto ready = arena.action(FIRST, 3, 8);
  arena.step();
  Result(ready, InputResult::Applied);
  Check(arena.observe(SECOND, SECOND.m_entity).m_health == 76 &&
            arena.observe(FIRST, FIRST.m_entity).m_resource == 94,
        "cooldown changed target effects or actor costs");
}

// 工作线程完成上半段，Scene 完成下半段，按任意完成顺序合并相同快照。
class SplitQueries final : public PhaseQueries {
 public:
  // 使用两个真实线程核对各段只能写自己的结果槽；关闭时走相同的单线程实现。
  void run(QueryPhase phase, size_t count, const PhaseQuery& query,
           PhaseMetrics& metrics) override {
    Check(phase.m_space && phase.m_tick && phase.m_resource,
          "unversioned phase query");
    auto other = std::async(std::launch::async, [&] {
      for (size_t i = count; i > count / 2; --i) query(i - 1);
    });
    for (size_t i = 0; i < count / 2; ++i) query(i);
    other.get();
    ++metrics.m_workerBatches;
  }
};

// 两个观察者分处不同精度区，范围和弹道使用完整战斗集合；预警先于实际伤害。
void ParallelCandidates(const Config& config) {
  SplitQueries workers;
  for (auto* pool : {static_cast<PhaseQueries*>(nullptr),
                     static_cast<PhaseQueries*>(&workers)}) {
    Arena arena(config, {1, 0, 2}, {14, 0, 2}, false, false, {}, pool);
    auto cast = arena.action(FIRST, 1, 10);
    arena.step();
    Result(cast, InputResult::Applied);
    const auto warned = arena.view(SECOND);
    const auto& notice = warned.m_threats.at(0);
    Check(arena.observe(SECOND, FIRST.m_entity).m_distant &&
              notice.m_source == FIRST.m_entity && notice.m_request == 1 &&
              notice.m_impactTick > warned.m_tick &&
              arena.observe(SECOND, SECOND.m_entity).m_health == 100,
          "far source was not independently identified before impact");
    for (Tick t = warned.m_tick; t < notice.m_impactTick; ++t) arena.step();
    Check(arena.observe(SECOND, SECOND.m_entity).m_health == 99 &&
              arena.metrics().m_skillCandidates == 2,
          "far or partitioned area changed damage");

    arena.action(FIRST, 2, 4);
    arena.step();
    arena.step();
    Check(arena.metrics().m_projectiles == 1, "projectile stage not observed");
    arena.step();
    arena.step();
    Check(arena.observe(SECOND, SECOND.m_entity).m_health == 84,
          "partitioned projectile reduction missed or duplicated a contact");
    arena.move(FIRST, 1, 'x');
    arena.move(SECOND, 1, 'X');
    arena.step();
    Check(arena.observe(FIRST, FIRST.m_entity).m_x == 2 &&
              arena.observe(SECOND, SECOND.m_entity).m_x == 13,
          "parallel movement used different snapshots");
    if (pool)
      Check(arena.metrics().m_workerBatches > 0, "no partitioned candidates");
  }
}

// 可控世界主写端只在测试选择的 Tick 确认，覆盖被延迟的回包和恢复。
class HeldEconomy final : public SceneEconomy {
 public:
  // 此替身只观察已经授权的 Scene 入口，每次操作都由调用方显式推进。
  void activate(Id) override {}
  // 验证首次致死的归属；世界提交前继续保留该出生实例。
  LifeState life(Id entity, Id generation, Id killer,
                 LifeReward reward) override {
    Check(entity == SECOND.m_entity && generation == SECOND.m_generation &&
              reward.m_item == 93 && reward.m_quantity == 2,
          "wrong life or reward");
    if (killer) {
      Check(killer == FIRST.m_entity && reward.m_recipient == m_recipient,
            "wrong source or rule-selected recipient on death");
      m_deathStarted = true;
    }
    return killer && !m_deathCommitted ? LifeState::Pending
           : m_deathCommitted          ? LifeState::Dead
                                       : LifeState::Alive;
  }
  // 初始或恢复后由测试决定何时追平。
  bool recovered(Id) const override { return m_loaded; }
  // 在同一个已应用水位反复交付未决或已提交结果。
  std::optional<SceneItemEffect> nextEffect(Id seq) override {
    if (m_item && (!m_item->m_sequence || m_item->m_sequence > seq))
      return m_item;
    return {};
  }
  // 首次和重提都必须保留同一绝对值。
  void decide(const SceneItemEffect& item, bool apply, int health) override {
    Check(m_item && m_item->m_operation == item.m_operation && apply &&
              health == 107,
          "item retried with new health");
  }

  bool m_loaded = true;                   // 主写端是否已完成恢复读取。
  Id m_recipient = FIRST.m_entity;        // 此例要求游戏规则选定的受益角色。
  bool m_deathStarted = false;            // 世界端已收到原死亡的提交意图。
  bool m_deathCommitted = false;          // 获得死亡终态的模拟时点。
  std::optional<SceneItemEffect> m_item;  // 准备或已提交的道具决定。
};

// 经济死亡在世界提交前保持 pending，接管能继续同一死亡、道具和目标伤害。
void DurableRecovery(const Config& config) {
  auto store = std::make_shared<HeldEconomy>();
  const Position a{2, 0, 2}, b{4, 0, 2};
  Arena source(config, a, b, false, false, store);
  store->m_item = SceneItemEffect{
      std::string(32, 'a'), FIRST.m_entity, FIRST.m_generation, 71, 1, 0, 0};
  auto aoe = source.action(SECOND, 1, 3);
  source.step();
  Result(aoe, InputResult::Applied);
  Check(source.observe(FIRST, FIRST.m_entity).m_health == 100,
        "uncommitted item or queued hit leaked");
  auto image = source.manage({SpaceAction::Freeze, 1});
  Check(image->schema() == 3 && image->has_item_barrier(),
        "item barrier missing");
  store->m_loaded = false;
  Arena successor(config, a, b, false, true, store);
  successor.manage({SpaceAction::Restore, 2}, image);
  successor.manage({SpaceAction::Activate, 2});
  auto waiting = successor.action(FIRST, 2, 1, SECOND);
  successor.step();
  Result(waiting, InputResult::Busy);
  store->m_item->m_sequence = 12;
  store->m_item->m_afterHealth = 107;
  store->m_loaded = true;
  successor.step();
  Check(successor.observe(FIRST, FIRST.m_entity).m_health == 95,
        "restored item lost queued damage or re-applied health delta");
  for (Id i = 1; i <= 10; ++i) {
    auto shot = successor.action(FIRST, i, 1, SECOND);
    successor.step();
    Result(shot, InputResult::Applied);
  }
  Check(successor.observe(FIRST, SECOND.m_entity).m_deathPending,
        "final death published before world commit");
  auto pending = successor.manage({SpaceAction::Freeze, 2});
  Arena final(config, a, b, false, true, store);
  final.manage({SpaceAction::Restore, 3}, pending);
  final.manage({SpaceAction::Activate, 3});
  auto blocked = final.action(SECOND, 2, 2);
  final.step();
  Result(blocked, InputResult::Busy);
  store->m_deathCommitted = true;
  final.step();
  Check(!final.observe(FIRST, SECOND.m_entity).m_deathPending &&
            final.observe(FIRST, SECOND.m_entity).m_health == 0 &&
            final.observe(FIRST, FIRST.m_entity).m_health == 95,
        "confirmed death or recovered effect changed at resume");
}

// 投射物恢复后仍为规则所选第三方发奖，NPC 或过期生命周期均不产生受益人。
void ProjectileReward(const Config& config) {
  constexpr EntityBinding third{85, 1, 1};
  const Position a{2, 0, 2}, b{7, 0, 2};
  for (const auto nominee : {third, SECOND, EntityBinding{85, 2, 1}}) {
    auto store = std::make_shared<HeldEconomy>();
    store->m_recipient = nominee == third ? third.m_entity : 0;
    Arena source(config, a, b, false, false, store);
    source.attach(third, {2, 0, 4});
    for (Id i = 1; i <= 9; ++i) {
      source.action(FIRST, i, 1, SECOND);
      source.step();
    }
    auto cast = source.action(FIRST, 10, 4, nominee);
    source.step();
    Result(cast, InputResult::Applied);
    const auto image = source.manage({SpaceAction::Freeze, 1});
    Check(image->combat_effects_size() == 1 &&
              image->combat_effects(0).reward_recipient() == store->m_recipient,
          "in-flight reward lost the rule and trusted binding");
    Arena next(config, a, b, false, true, store);
    next.manage({SpaceAction::Restore, 2}, image);
    next.manage({SpaceAction::Activate, 2});
    next.step();
    next.step();
    Check(store->m_deathStarted, "unrewarded or third-party death was lost");
  }
}

// 已保存检查点超过十秒时，禁止新的经济终态，恢复保存进度后释放原请求。
void CheckpointProtectsNewDeath(const Config& config) {
  auto store = std::make_shared<HeldEconomy>();
  Arena arena(config, {2, 0, 2}, {4, 0, 2}, false, false, store);
  for (int i = 0; i < 201; ++i) arena.step();
  for (Id i = 1; i <= 10; ++i) {
    arena.action(FIRST, i, 1, SECOND);
    arena.step();
  }
  arena.step();
  Check(arena.observe(FIRST, SECOND.m_entity).m_deathPending &&
            !store->m_deathStarted,
        "checkpoint lag allowed a new economic terminal");
  const auto snapshot = arena.manage({SpaceAction::Checkpoint, 1});
  arena.manage({.m_action = SpaceAction::ConfirmCheckpoint,
                .m_epoch = 1,
                .m_checkpointTick = snapshot->tick()});
  Check(store->m_deathStarted,
        "saved checkpoint did not resume the original death");
}

}  // namespace

// 从显式部署的测试资源启动各场，失败时打印第一个可观察差异。
int main(int argc, char** argv) {
  try {
    if (argc != 2)
      throw std::invalid_argument("expected fixture worker config");
    const auto config = LoadConfig(argv[1], "game_worker");
    RulePriority(config);
    EqualPriority(config);
    CurrentCover(config);
    DelayedArea(config);
    MovementAndKnockback(config);
    ProjectileRecovery(config);
    CrossingTrajectory(config);
    PostMovementSnapshot(config);
    ScriptGeometry(config);
    NavigationRelease(config);
    Cooldown(config);
    ParallelCandidates(config);
    DurableRecovery(config);
    ProjectileReward(config);
    CheckpointProtectsNewDeath(config);
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
