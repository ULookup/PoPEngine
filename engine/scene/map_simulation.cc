// 装配每场本地 Grid、Lua 规则和只读几何查询。只有所属分片可提交位姿，
// 工作线程持有地图版本，网络线程持有整步发布的不可变空间索引。
#include "engine/scene/map_simulation.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "engine/scene/combat_space.h"
#include "engine/script/space_rules.h"
#include "space_checkpoint.pb.h"

namespace pop {
namespace {

// 地图模拟使用的进程内查询阶段，标识是否需要 Detour 路径。
enum class MovementStage : Id {
  Direct = 1,  // 检查本步线段与地图边界、墙体的相交情况。
  Navigate     // 先取导航折线的下一段，再限制本步长度并检查墙体。
};

// 可随邮箱转移的移动快照，所有长度均为米。仅用于同一 Worker 的计算池。
struct MovementSample {
  Position m_from;        // Scene 在派发 Tick 采样的位置。
  Position m_target;      // 直接移动的终点或寻路目标。
  float m_maxStep;        // 本次 Lua 调用许可的最大步长。
  MovementStage m_stage;  // 固定于本次查询的阶段。
  Id m_inputSeq;          // 产生这份意图的连续输入水位。
};

// 返回采样身份和导航目标，提交时可识别已被击退或改道的角色。
struct MovementResult {
  Position m_from;      // 查询时的权威起点。
  Position m_target;    // 直接移动或寻路的目标。
  Position m_position;  // 计算出的本步候选位置。
  Id m_inputSeq;        // 对应的控制输入水位。
};

// 复制进程内平凡值的对象表示，所有消息独立拥有自己的字节。
template <typename T>
Bytes Pack(const T& value) {
  static_assert(std::is_trivially_copyable_v<T>);
  Bytes bytes(sizeof(T));
  std::memcpy(bytes.data(), &value, sizeof(T));
  return bytes;
}

// 读取本模块上传或返回的固定大小快照，长度失配表明内部调用错误。
template <typename T>
T Unpack(std::span<const std::byte> bytes) {
  static_assert(std::is_trivially_copyable_v<T>);
  if (bytes.size() != sizeof(T)) {
    throw std::logic_error("incorrect map query payload size");
  }
  T value;
  std::memcpy(&value, bytes.data(), sizeof(T));
  return value;
}

// 多个计算线程共享的只读地图。路径查询临时数据由调用线程独占。
class MapQuery final : public ResourceQuery {
 public:
  // 持有已验证的烘焙资源直到最后一个在途任务结束。
  explicit MapQuery(std::shared_ptr<const SpatialMap> map)
      : m_map(std::move(map)) {}

  // 只返回本步允许的候选位置，阻挡、不可达或越界时保持原位。
  Bytes compute(std::span<const std::byte> bytes) const override {
    const auto sample = Unpack<MovementSample>(bytes);
    const Position from = sample.m_from;
    Position next = sample.m_target;
    if (sample.m_stage == MovementStage::Navigate) {
      const auto path = m_map->findPath(from, next);
      next = from;
      for (const auto& point : path) {
        const auto dx = point.m_x - from.m_x;
        const auto dz = point.m_z - from.m_z;
        const auto distance = std::hypot(dx, dz);
        if (distance > 0.001f) {
          const auto scale = std::min(1.0f, sample.m_maxStep / distance);
          next = {from.m_x + dx * scale, from.m_y, from.m_z + dz * scale};
          break;
        }
      }
    }
    if (!m_map->contains(next) || m_map->rayFraction(from, next)) {
      next = from;
    }
    return Pack(MovementResult{from, sample.m_target, next, sample.m_inputSeq});
  }

 private:
  std::shared_ptr<const SpatialMap> m_map;  // 只读的 Jolt/Detour 资源。
};

// 已发布的单个角色状态，位姿、战斗属性和校正水位来自同一提交点。
struct PublishedActor {
  EntityBinding m_binding;  // 这一版状态的控制身份。
  Position m_position;      // 已提交的世界坐标（米）。
  int m_health = 0;         // 角色临时生命。
  int m_resource = 0;       // 本人的动作资源余额。
  Id m_inputSeq = 0;        // 该位姿最后处理的连续控制序号。
  Id m_actionId = 0;        // 最近成功的动作，远景使用其稳定摘要。

  bool m_deathPending = false;  // NPC 的死亡仍在等待世界提交。
  Id m_actionFloor = 0;         // 纯移动场转发上次战斗场已关闭的动作水位。

  // 相同的发布内容可沿用上一步的只读帧。
  bool operator==(const PublishedActor&) const = default;
};

// 观察请求在发布后由网络读线程消费，分片在下一个 Tick 汇总该期间的工作量。
struct ObserverMetrics {
  std::atomic<Id> m_count{0};    // 进入观察精筛的实体关系数。
  std::atomic<Id> m_time{0};     // AOI 处理累计微秒数。
  std::atomic<Id> m_batches{0};  // 计算线程处理的分段数。
  std::atomic<Id> m_wait{0};     // 读者等待工作线程的微秒数。
};

// 一次已发布的空间状态。下一次写入会复制仍被通道或网络读者持有的帧。
class MapFrame final : public ObservationFrame {
 public:
  // 创建与本地图一致的格子尺寸及可见半径。
  MapFrame(float cell_size, float radius, float near_radius, SpaceId space,
           Id resource, PhaseQueries* pool,
           std::shared_ptr<ObserverMetrics> metrics)
      : m_grid(cell_size),
        m_radius(radius),
        m_near(near_radius),
        m_space(space),
        m_resource(resource),
        m_pool(pool),
        m_metrics(std::move(metrics)) {}

  // 按当前可信绑定和同一个快照内的位置计算观察集合。
  std::optional<ObserverView> observe(EntityBinding binding, Tick tick,
                                      std::size_t max_entities) const override {
    const auto it = m_actors.find(binding.m_entity);
    if (it == m_actors.end() || it->second.m_binding != binding) return {};
    ObserverView view{tick, {}};
    const auto start = Clock::now();
    const auto center = it->second.m_position;
    const auto candidates =
        m_grid.candidates(center, m_radius, 4 * max_entities);
    if (!candidates) {
      view.m_busy = true;
      return view;
    }
    PhaseMetrics stats;
    std::vector<VisibleEntity> rows(candidates->size());
    const double radius_squared = double(m_radius) * m_radius;
    const double near_squared = double(m_near) * m_near;
    const double distant = (double(m_near) + m_radius) / 2;
    RunPhase(
        m_pool, {m_space, tick, m_resource}, rows.size(),
        [&](std::size_t i) {
          const auto id = (*candidates)[i];
          const auto& actor = m_actors.at(id);
          const auto pos = actor.m_position;
          const double dx = double(pos.m_x) - center.m_x;
          const double dz = double(pos.m_z) - center.m_z;
          const auto squared = dx * dx + dz * dz;
          if (squared > radius_squared) return;
          const bool self = actor.m_binding == binding;
          rows[i] = {id,
                     actor.m_binding.m_generation,
                     pos.m_x,
                     pos.m_y,
                     pos.m_z,
                     double(actor.m_health),
                     self ? double(actor.m_resource) : 0,
                     self ? actor.m_inputSeq : 0,
                     squared <= near_squared,
                     actor.m_actionId,
                     squared > distant * distant,
                     actor.m_deathPending};
        },
        stats);
    std::erase_if(rows, [](const auto& row) { return !row.m_entity; });
    m_metrics->m_count.fetch_add(candidates->size(), std::memory_order_relaxed);
    m_metrics->m_batches.fetch_add(stats.m_workerBatches,
                                   std::memory_order_relaxed);
    m_metrics->m_wait.fetch_add(stats.m_waitMicros, std::memory_order_relaxed);
    m_metrics->m_time.fetch_add(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() -
                                                              start)
            .count(),
        std::memory_order_relaxed);
    if (rows.size() > max_entities) {
      view.m_busy = true;
      return view;
    }
    view.m_entities = std::move(rows);
    if (auto threats = m_threats.find(binding.m_entity);
        threats != m_threats.end()) {
      view.m_threats = threats->second;
    }
    view.m_threatOverflow = m_overflow.contains(binding.m_entity);
    return view;
  }

  // 更新绑定和位姿，同一笔写入一起更新本地 Grid。
  void place(PublishedActor actor) {
    m_grid.upsert(actor.m_binding.m_entity, actor.m_position);
    m_actors.insert_or_assign(actor.m_binding.m_entity, actor);
  }

  // 同时移除位姿和 Grid 成员，已发布的旧帧由原观察者独立持有。
  void erase(Id entity) {
    m_grid.erase(entity);
    m_actors.erase(entity);
    m_threats.erase(entity);
    m_overflow.erase(entity);
  }

  std::map<Id, std::vector<ThreatNotice>>
      m_threats;                          // 与本步位置同发布的预警。
  std::set<Id> m_overflow;                // 本步预警超过单观察者预算的实体。
  std::map<Id, PublishedActor> m_actors;  // 当前场内实体的完整发布状态。

 private:
  SpatialGrid m_grid;  // 和实体表来自同一次 Scene 提交。
  float m_radius;      // 观察者在 XZ 平面的可见半径（米）。
  float m_near;        // 精细更新半径（米）。
  SpaceId m_space;     // 不可变发布帧所属 Space。
  Id m_resource;       // 发布帧的碰撞资源版本。
  PhaseQueries* m_pool;  // 观察期间由 Worker 持有的 CPU 线程池。
  std::shared_ptr<ObserverMetrics> m_metrics;  // 并发读者各自提交工作量。
};

// 一场已装配的样例模拟，脚本只产生本步意图，位姿在查询结果提交点变更。
class MapSimulation final : public SpaceSimulation {
 public:
  // 装配资源并验证所有预置出生点。规则上下文属于这个 Space。
  MapSimulation(lua_State* vm, SpaceId space_id, const MapConfig& config,
                std::shared_ptr<const SpatialMap> map, const RulePackage& rules,
                PhaseQueries* pool)
      : m_map(std::move(map)),
        m_query(std::make_shared<MapQuery>(m_map)),
        m_vm(vm),
        m_spaceId(space_id),
        m_radius(config.m_viewRadius),
        m_near(config.m_nearRadius > 0 ? config.m_nearRadius
                                       : config.m_viewRadius / 4),
        m_pool(pool),
        m_rules(std::make_unique<SpaceRules>(vm, space_id, rules)),
        m_frame(makeFrame()) {
    if (!std::isfinite(config.m_viewRadius) || config.m_viewRadius <= 0) {
      throw std::invalid_argument("invalid view_radius_meters");
    }
    if (m_rules->combatDefaults().m_health > 0) {
      m_combat = std::make_unique<CombatSpace>(*m_map, m_spaceId, m_pool);
    }
    m_itemHealth = config.m_itemHealth;
    for (const auto& spawn : config.m_spawns) {
      if (spawn.m_reward.m_item)
        m_rewards.emplace(spawn.m_binding.m_entity, spawn.m_reward);
      if (!spawn.m_binding.valid() ||
          m_map->findPath(spawn.m_position, spawn.m_position).empty() ||
          !m_spawns.emplace(spawn.m_binding.m_entity, spawn.m_position)
               .second) {
        throw std::invalid_argument("invalid map spawn");
      }
    }
  }

  // 经济场必须装配战斗规则。适配器在首次绑定前接入本场。
  void setEconomy(std::shared_ptr<SceneEconomy> economy) override {
    if (!m_combat || !economy)
      throw std::invalid_argument("durable effects require combat rules");
    m_economy = std::move(economy);
    m_combat->setEconomy(m_economy, m_rewards, m_itemHealth);
  }

  // 同代换会话保留位置；标识进入新代时从配置的出生点重新开始。
  bool bind(EntityBinding binding) override {
    const auto it = m_frame->m_actors.find(binding.m_entity);
    if (it != m_frame->m_actors.end() &&
        it->second.m_binding.m_generation == binding.m_generation) {
      const auto position = it->second.m_position;
      return bindActor(binding, position);
    }
    const auto spawn = m_spawns.find(binding.m_entity);
    if (spawn == m_spawns.end()) {
      return false;
    }
    return bindActor(binding, spawn->second);
  }

  // 显式入场和配置出生点使用同一地图的导航约束，失败时保留原有位姿。
  bool bindAt(EntityBinding binding, Position position) override {
    if (m_map->findPath(position, position).empty()) {
      return false;
    }
    return bindActor(binding, position, binding.m_entity);
  }

  // 目标先校验资源、预置实体占用和游戏授权的入场位置。
  bool acceptsArrival(Id entity, Position position) const override {
    return !m_spawns.contains(entity) && !m_frame->m_actors.contains(entity) &&
           !m_map->findPath(position, position).empty();
  }

  // 只移除迁出者的状态，其他角色与其计算任务继续推进。
  std::string depart(EntityBinding binding, Tick tick) override {
    if (m_spawns.contains(binding.m_entity) ||
        m_frame->m_actors.at(binding.m_entity).m_binding != binding)
      throw std::invalid_argument("invalid departing member");
    checkpoint::AvatarCarry identity;
    identity.set_character(binding.m_entity);
    identity.set_generation(binding.m_generation);
    identity.set_high_request(
        m_frame->m_actors.at(binding.m_entity).m_actionFloor);
    auto image =
        m_combat ? m_combat->depart(binding, tick, m_rules->combatDefaults())
                 : identity.SerializeAsString();
    clearAvatar(binding.m_entity);
    return image;
  }

  // 世界成员已迁走，恢复旧检查点时清理其在该场的全部临时索引。
  void removeAvatar(Id entity) override {
    if (m_combat) m_combat->removeAvatar(entity);
    clearAvatar(entity);
  }

  // 在目标绑定就绪后安装游戏携带的状态并刷新首次可见帧。
  void importAvatar(EntityBinding binding, Tick tick,
                    const std::string& image) override {
    if (m_combat) {
      m_combat->importAvatar(binding, tick, image);
      auto actor = m_frame->m_actors.at(binding.m_entity);
      const auto& state = m_combat->actors().at(binding.m_entity);
      actor.m_health = state.m_health;
      actor.m_resource = state.m_resource;
      writableFrame().place(actor);
    } else {
      checkpoint::AvatarCarry carried;
      if (!carried.ParseFromString(image) ||
          carried.character() != binding.m_entity ||
          carried.generation() != binding.m_generation)
        throw std::invalid_argument("invalid movement map arrival");
      auto actor = m_frame->m_actors.at(binding.m_entity);
      actor.m_actionFloor = carried.high_request();
      writableFrame().place(actor);
    }
  }

  // 读取当前分片上一发布间隔内的实际阶段耗时与候选数。
  PhaseMetrics phaseMetrics() const override { return m_metrics; }

  // 将任务的资源标识固定在这份不可变地图上。
  Id resourceVersion() const override { return m_map->version(); }

  // 返回此刻活动的规则包与配置。
  std::pair<Id, Id> ruleVersions() const override {
    return {m_rules->rulesetId(), m_rules->configId()};
  }

  // 快照只携带数值与配置标识，空间索引在接管时重建。
  void save(checkpoint::SpaceImage& image) const override {
    image.set_resource_id(m_map->version());
    image.set_ruleset_id(m_rules->rulesetId());
    image.set_config_id(m_rules->configId());
    image.set_rule_state(m_rules->state());
    for (auto& entity : *image.mutable_entities()) {
      const auto& actor = m_frame->m_actors.at(entity.entity_id());
      entity.set_x(actor.m_position.m_x);
      entity.set_y(actor.m_position.m_y);
      entity.set_z(actor.m_position.m_z);
      entity.set_applied_input_seq(actor.m_inputSeq);
      if (!m_combat) entity.set_movement_action_floor(actor.m_actionFloor);
    }
    if (m_combat) {
      m_combat->save(image);
    }
  }

  // 先校验全部位姿并建立私有索引，再替换本场的规则和实体。
  void restore(const checkpoint::SpaceImage& image,
               const RulePackage* rules) override {
    auto next_rules = rules ? compile(*rules) : nullptr;
    const auto& selected = next_rules ? next_rules : m_rules;
    if (image.resource_id() != m_map->version() ||
        image.ruleset_id() != selected->rulesetId() ||
        image.config_id() != selected->configId()) {
      throw std::invalid_argument("checkpoint map or rules mismatch");
    }
    const bool combat = selected->combatDefaults().m_health > 0;
    if (image.schema() != (combat ? (m_economy ? 3u : 2u) : 1u)) {
      throw std::invalid_argument("checkpoint combat schema mismatch");
    }
    std::unique_ptr<CombatSpace> next_combat;
    if (combat) {
      next_combat = std::make_unique<CombatSpace>(*m_map, m_spaceId, m_pool);
      if (m_economy)
        next_combat->setEconomy(m_economy, m_rewards, m_itemHealth);
      next_combat->restore(image, selected->combatDefaults(), m_spawns);
    }
    auto next = makeFrame();
    for (const auto& entity : image.entities()) {
      Position position{entity.x(), entity.y(), entity.z()};
      if (!entity.has_x() || !entity.has_y() || !entity.has_z() ||
          !m_map->contains(position) ||
          entity.applied_input_seq() > entity.input_seq()) {
        throw std::invalid_argument("invalid checkpoint actor position");
      }
      PublishedActor actor{
          {entity.entity_id(), entity.generation(), entity.session_epoch()},
          position};
      actor.m_actionFloor = entity.movement_action_floor();
      actor.m_inputSeq = entity.has_applied_input_seq()
                             ? entity.applied_input_seq()
                             : entity.input_seq();
      if (next_combat) {
        const auto& state = next_combat->actors().at(entity.entity_id());
        actor.m_health = state.m_health;
        actor.m_resource = state.m_resource;
        actor.m_actionId = state.m_lastAction;
        actor.m_deathPending = state.m_killer != 0;
      }
      next->place(actor);
    }
    selected->restoreState(image.rule_state());
    if (next_rules) {
      m_rules = std::move(next_rules);
    }
    m_frame = std::move(next);
    m_combat = std::move(next_combat);
    m_paths.clear();
    m_destinations.clear();
    m_inputSeqs.clear();
  }

  // 候选规则只影响本场，编译或配置校验失败时保留活动引用。
  void prepareRules(const RulePackage& rules, bool install) override {
    auto next = compile(rules);
    if ((next->combatDefaults().m_health > 0) != bool(m_combat)) {
      throw std::invalid_argument("rule release changes live state schema");
    }
    if (install) {
      next->restoreState(m_rules->state());
      m_rules = std::move(next);
      // 已返回的导航候选按原包的步长计算，新规则用自己的运动预算重新查询。
      m_paths.clear();
    }
  }

  // 交出本步的只读引用，静止场景跨 Tick 复用空间索引。
  std::shared_ptr<const ObservationFrame> observationFrame() override {
    return m_frame;
  }

  // 样例方向是单字节；寻路意图为 n 和两个无符号的地图坐标（米）。
  bool acceptsInput(std::span<const std::byte> state) const override {
    if (state.size() == 3 && state[0] == std::byte{'n'}) {
      return m_map->contains(NavTarget(state));
    }
    if (state.size() != 1) {
      return false;
    }
    const char action = std::to_integer<char>(state[0]);
    return action == '0' || action == 'x' || action == 'X' || action == 'z' ||
           action == 'Z';
  }

  // 停止输入与零位移都发布相应水位，网络端可丢弃这一序号及以前的预测。
  void stopInput(EntityBinding binding, Id seq) override {
    publishInput(binding.m_entity, seq);
  }

  // 在所属分片采样位姿、固定输入和规则版本，任务仅获得值副本及地图引用。
  EntityStep advance(EntityBinding binding, Tick tick,
                     const ControlInput* input) override {
    if (!input) {
      return {};
    }
    if ((m_combat && !m_combat->canMove(binding.m_entity)) ||
        input->m_state.front() == std::byte{'0'}) {
      publishInput(binding.m_entity, input->m_seq);
      return {};
    }
    const auto from = m_frame->m_actors.at(binding.m_entity).m_position;
    const auto action = std::to_integer<char>(input->m_state.front());
    const bool navigate = action == 'n';
    const double dx = (action == 'x' || navigate) - (action == 'X');
    const double dz = (action == 'z') - (action == 'Z');
    const auto move = m_rules->move(binding, tick, dx, dz);
    if (!move) {
      publishInput(binding.m_entity, input->m_seq);
      return {};
    }
    const bool find_path = navigate || move->m_destination.has_value();
    const auto stage =
        find_path ? MovementStage::Navigate : MovementStage::Direct;
    Position target{from.m_x + static_cast<float>(move->m_x), from.m_y,
                    from.m_z + static_cast<float>(move->m_z)};
    if (move->m_destination) {
      target = {static_cast<float>(move->m_destination->m_x), from.m_y,
                static_cast<float>(move->m_destination->m_z)};
    } else if (navigate) {
      target = NavTarget(input->m_state);
    }

    if (m_combat) {
      m_inputSeqs[binding.m_entity] = input->m_seq;
      if (!find_path) {
        m_destinations[binding.m_entity] = target;
        return {};
      }
      // 上步的异步寻路若仍匹配当前起点和目的地，在本步动态阻挡阶段消费。
      auto path = m_paths.find(binding.m_entity);
      if (path != m_paths.end() && path->second.m_from == from &&
          path->second.m_target == target) {
        m_destinations[binding.m_entity] = path->second.m_position;
        return {};
      }
    }
    MovementSample sample{
        .m_from = from,
        .m_target = target,
        .m_maxStep = static_cast<float>(move->m_destination
                                            ? m_rules->stepMeters()
                                            : std::hypot(move->m_x, move->m_z)),
        .m_stage = stage,
        .m_inputSeq = input->m_seq};
    return {false, WorkRequest{static_cast<Id>(stage), Pack(sample), m_query}};
  }

  // 所有角色先完成运动与阻挡，再裁定离散动作、推进在途效果并发布同一帧。
  std::vector<CombatReceipt> finishStep(
      Tick tick, TimePoint now,
      std::span<const CombatAction> actions) override {
    m_metrics = {};
    m_metrics.m_observerCandidates = m_observerMetrics->m_count.exchange(0);
    m_metrics.m_observerMicros = m_observerMetrics->m_time.exchange(0);
    m_metrics.m_workerBatches = m_observerMetrics->m_batches.exchange(0);
    m_metrics.m_waitMicros = m_observerMetrics->m_wait.exchange(0);
    if (!m_combat) {
      return SpaceSimulation::finishStep(tick, now, actions);
    }
    auto results = m_combat->step(tick, now, m_destinations, actions, *m_rules,
                                  m_allowEconomicDecisions);
    for (const auto& [id, actor] : m_combat->actors()) {
      const auto& prior = m_frame->m_actors.at(id);
      auto seq = m_inputSeqs.find(id);
      PublishedActor state{
          actor.m_binding,
          actor.m_position,
          actor.m_health,
          actor.m_resource,
          seq == m_inputSeqs.end() ? prior.m_inputSeq : seq->second,
          actor.m_lastAction,
          actor.m_killer != 0};
      if (prior != state) {
        writableFrame().place(state);
      }
    }
    const auto& threats = m_combat->threats();
    const auto& overflow = m_combat->threatOverflow();
    if (m_frame->m_threats != threats || m_frame->m_overflow != overflow) {
      auto& frame = writableFrame();
      frame.m_threats = threats;
      frame.m_overflow = overflow;
    }
    auto stats = m_combat->metrics();
    stats.m_observerCandidates = m_metrics.m_observerCandidates;
    stats.m_observerMicros = m_metrics.m_observerMicros;
    stats.m_workerBatches += m_metrics.m_workerBatches;
    stats.m_waitMicros += m_metrics.m_waitMicros;
    m_metrics = stats;
    m_inputSeqs.clear();
    m_destinations.clear();
    m_paths.clear();
    return results;
  }

  // 只接收 Scene 已核对任务身份、Tick 和资源版本的结果。
  void commit(EntityBinding binding, Id,
              std::span<const std::byte> output) override {
    const auto result = Unpack<MovementResult>(output);
    if (m_combat) {
      m_paths.insert_or_assign(binding.m_entity, result);
      return;
    }
    auto actor = m_frame->m_actors.at(binding.m_entity);
    if (result.m_from == actor.m_position &&
        (result.m_position != actor.m_position ||
         result.m_inputSeq != actor.m_inputSeq)) {
      actor.m_position = result.m_position;
      actor.m_inputSeq = result.m_inputSeq;
      writableFrame().place(actor);
    }
  }

 private:
  // 移除运动任务和地图可见性；已发布的旧帧继续只读。
  void clearAvatar(Id entity) {
    writableFrame().erase(entity);
    m_paths.erase(entity);
    m_destinations.erase(entity);
    m_inputSeqs.erase(entity);
  }

  // 一起安装可控身份、临时战斗状态和观察帧，同代重连从原位姿继续。
  bool bindActor(EntityBinding binding, Position position, Id character = 0) {
    PublishedActor actor{binding, position};
    if (const auto previous = m_frame->m_actors.find(binding.m_entity);
        previous != m_frame->m_actors.end() &&
        previous->second.m_binding.m_generation == binding.m_generation)
      actor.m_actionFloor = previous->second.m_actionFloor;
    if (m_combat) {
      if (!m_combat->bind(binding, position, m_rules->combatDefaults(),
                          character)) {
        return false;
      }
      const auto& state = m_combat->actors().at(binding.m_entity);
      actor.m_position = state.m_position;
      actor.m_health = state.m_health;
      actor.m_resource = state.m_resource;
      actor.m_actionId = state.m_lastAction;
      actor.m_deathPending = state.m_killer != 0;
    }
    writableFrame().place(actor);
    return true;
  }

  // 记录已处理且没有产生位移的控制输入，以供本人预测纠偏。
  void publishInput(Id id, Id seq) {
    auto actor = m_frame->m_actors.at(id);
    if (actor.m_inputSeq != seq) {
      actor.m_inputSeq = seq;
      writableFrame().place(actor);
    }
  }

  // 在本场所在线程的 VM 内验证候选包，规则不能引用另一版地图。
  std::unique_ptr<SpaceRules> compile(const RulePackage& rules) const {
    if (rules.m_resourceId != m_map->version()) {
      throw std::invalid_argument(
          "rule package and map resource versions differ");
    }
    return std::make_unique<SpaceRules>(m_vm, m_spaceId, rules);
  }

  // 解码只在显式装配的样例地图中采用的寻路意图。
  static Position NavTarget(std::span<const std::byte> state) {
    return {static_cast<float>(std::to_integer<unsigned>(state[1])), 0,
            static_cast<float>(std::to_integer<unsigned>(state[2]))};
  }

  // 新帧共享只读查询池与该场的观测计数器。
  std::shared_ptr<MapFrame> makeFrame() const {
    return std::make_shared<MapFrame>(m_map->cellSize(), m_radius, m_near,
                                      m_spaceId, m_map->version(), m_pool,
                                      m_observerMetrics);
  }

  // 每次写入前分离读者仍在使用的帧；本 Tick 内的后续写入复用同一副本。
  MapFrame& writableFrame() {
    if (!m_frame.unique()) {
      m_frame = std::make_shared<MapFrame>(*m_frame);
    }
    return *m_frame;
  }

  std::shared_ptr<const SpatialMap> m_map;       // 此场的固定地图资源。
  std::shared_ptr<const ResourceQuery> m_query;  // 工作线程共享的只读查询入口。
  lua_State* m_vm;                               // 仅由所属分片访问的 Lua VM。
  SpaceId m_spaceId;                             // 出现在规则回调中的本场身份。
  float m_radius;                       // 重建空间索引使用的观察半径（米）。
  float m_near;                         // 精细更新半径（米）。
  PhaseQueries* m_pool;                 // 分片与观察读者借用的计算入口。
  std::shared_ptr<ObserverMetrics> m_observerMetrics =
      std::make_shared<ObserverMetrics>();  // 跨读者发布实际工作量。
  PhaseMetrics m_metrics{};                 // 最近提交步的工作量。
  std::unique_ptr<SpaceRules> m_rules;  // 分片 VM 内独立的本场规则。
  std::shared_ptr<MapFrame> m_frame;             // 当前整步的实体与空间索引。
  std::map<Id, Position> m_spawns;               // 已配置实体的出生位置。
  std::shared_ptr<SceneEconomy> m_economy;       // 本场非阻塞的经济接口。
  std::map<Id, LifeReward> m_rewards;     // 恢复战斗模型时重新安装的游戏奖励。
  std::map<Id, int> m_itemHealth;         // 此地图认可的消耗品效果。
  std::unique_ptr<CombatSpace> m_combat;  // 配有战斗规则时持有整场权威状态。
  std::map<Id, Position> m_destinations;  // 同一 Tick 待联合裁定的移动意图。
  std::map<Id, Id> m_inputSeqs;           // 对应本步连续输入的处理水位。
  std::map<Id, MovementResult> m_paths;   // 已校验、等待本步消费的寻路结果。
};

}  // namespace

std::unique_ptr<SpaceSimulation> CreateMapSimulation(lua_State* vm,
                                                     SpaceId space_id,
                                                     const MapConfig& config,
                                                     PhaseQueries* pool) {
  auto map = SpatialMap::Load(config.m_mapFile);
  auto rules = LoadRulePackage(config.m_ruleConfigFile, config.m_rulesFile);
  if (rules.m_resourceId != map->version()) {
    throw std::invalid_argument(
        "rule package and map resource versions differ");
  }
  return std::make_unique<MapSimulation>(vm, space_id, config, std::move(map),
                                         rules, pool);
}

}  // namespace pop
