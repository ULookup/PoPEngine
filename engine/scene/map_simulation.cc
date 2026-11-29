// 装配每场本地 Grid、Lua 规则和只读几何查询。只有所属分片可提交位姿，
// 工作线程持有地图版本，网络线程持有整步发布的不可变空间索引。
#include "engine/scene/map_simulation.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <stdexcept>
#include <type_traits>
#include <utility>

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
    if (next != from && m_map->contains(next) &&
        !m_map->rayFraction(from, next)) {
      return Pack(next);
    }
    return Pack(from);
  }

 private:
  std::shared_ptr<const SpatialMap> m_map;  // 只读的 Jolt/Detour 资源。
};

// 一次已发布的空间状态。下一次写入会复制仍被通道或网络读者持有的帧。
class MapFrame final : public ObservationFrame {
 public:
  // 创建与本地图一致的格子尺寸及可见半径。
  MapFrame(float cell_size, float radius)
      : m_grid(cell_size), m_radius(radius) {}

  // 按当前可信绑定和同一个快照内的位置计算观察集合。
  std::optional<ObserverView> observe(EntityBinding binding,
                                      Tick tick) const override {
    const auto it = m_actors.find(binding.m_entity);
    if (it == m_actors.end() || it->second.m_binding != binding) {
      return std::nullopt;
    }
    ObserverView view{tick, {}};
    // 被扫描但不在圆内的格与实体也占预算，以限制一次网络采样的 CPU 开销。
    constexpr std::size_t MAX_GRID_VISITS = 4 * MAX_OBSERVER_BLOCKS;
    const auto visible =
        m_grid.nearby(it->second.m_position, m_radius, MAX_GRID_VISITS);
    if (!visible || visible->size() > MAX_OBSERVER_BLOCKS) {
      view.m_busy = true;
      return view;
    }
    for (Id id : *visible) {
      const auto& actor = m_actors.at(id);
      const auto& pos = actor.m_position;
      view.m_entities.push_back(
          {id, actor.m_binding.m_generation, pos.m_x, pos.m_y, pos.m_z});
    }
    return view;
  }

  // 更新绑定和位姿，同一笔写入一起更新本地 Grid。
  void place(EntityBinding binding, Position position) {
    m_grid.upsert(binding.m_entity, position);
    m_actors.insert_or_assign(binding.m_entity, MapEntity{binding, position});
  }

  std::map<Id, MapEntity> m_actors;  // 当前场内身份及其权威坐标。

 private:
  SpatialGrid m_grid;  // 和实体表来自同一次 Scene 提交。
  float m_radius;      // 观察者在 XZ 平面的可见半径（米）。
};

// 一场已装配的样例模拟，脚本只产生本步意图，位姿在查询结果提交点变更。
class MapSimulation final : public SpaceSimulation {
 public:
  // 装配资源并验证所有预置出生点。规则上下文属于这个 Space。
  MapSimulation(lua_State* vm, SpaceId space_id, const MapConfig& config,
                std::shared_ptr<const SpatialMap> map, const RulePackage& rules)
      : m_map(std::move(map)),
        m_query(std::make_shared<MapQuery>(m_map)),
        m_vm(vm),
        m_spaceId(space_id),
        m_radius(config.m_viewRadius),
        m_rules(std::make_unique<SpaceRules>(vm, space_id, rules)),
        m_frame(std::make_shared<MapFrame>(m_map->cellSize(),
                                           config.m_viewRadius)) {
    if (!std::isfinite(config.m_viewRadius) || config.m_viewRadius <= 0) {
      throw std::invalid_argument("invalid view_radius_meters");
    }
    for (const auto& spawn : config.m_spawns) {
      if (!spawn.m_binding.valid() ||
          m_map->findPath(spawn.m_position, spawn.m_position).empty() ||
          !m_spawns.emplace(spawn.m_binding.m_entity, spawn.m_position)
               .second) {
        throw std::invalid_argument("invalid map spawn");
      }
    }
  }

  // 同代换会话保留位置；标识进入新代时从配置的出生点重新开始。
  bool bind(EntityBinding binding) override {
    const auto it = m_frame->m_actors.find(binding.m_entity);
    if (it != m_frame->m_actors.end() &&
        it->second.m_binding.m_generation == binding.m_generation) {
      const auto position = it->second.m_position;
      writableFrame().place(binding, position);
      return true;
    }
    const auto spawn = m_spawns.find(binding.m_entity);
    if (spawn == m_spawns.end()) {
      return false;
    }
    writableFrame().place(binding, spawn->second);
    return true;
  }

  // 显式入场和配置出生点使用同一地图的导航约束，失败时保留原有位姿。
  bool bindAt(EntityBinding binding, Position position) override {
    if (m_map->findPath(position, position).empty()) {
      return false;
    }
    writableFrame().place(binding, position);
    return true;
  }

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
    auto next = std::make_shared<MapFrame>(m_map->cellSize(), m_radius);
    for (const auto& entity : image.entities()) {
      Position position{entity.x(), entity.y(), entity.z()};
      if (!entity.has_x() || !entity.has_y() || !entity.has_z() ||
          !m_map->contains(position)) {
        throw std::invalid_argument("invalid checkpoint actor position");
      }
      next->place({.m_entity = entity.entity_id(),
                   .m_generation = entity.generation(),
                   .m_sessionEpoch = entity.session_epoch()},
                  position);
    }
    selected->restoreState(image.rule_state());
    if (next_rules) {
      m_rules = std::move(next_rules);
    }
    m_frame = std::move(next);
  }

  // 候选规则只影响本场，编译或配置校验失败时保留活动引用。
  void prepareRules(const RulePackage& rules, bool install) override {
    auto next = compile(rules);
    if (install) {
      next->restoreState(m_rules->state());
      m_rules = std::move(next);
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

  // 在所属分片采样位姿、固定输入和规则版本，任务仅获得值副本及地图引用。
  EntityStep advance(EntityBinding binding, Tick tick,
                     const ControlInput* input) override {
    if (!input || input->m_state.front() == std::byte{'0'}) {
      return {};
    }
    const auto from = m_frame->m_actors.at(binding.m_entity).m_position;
    const auto action = std::to_integer<char>(input->m_state.front());
    const bool navigate = action == 'n';
    const double dx = (action == 'x' || navigate) - (action == 'X');
    const double dz = (action == 'z') - (action == 'Z');
    const auto move = m_rules->move(binding, tick, dx, dz);
    if (!move) {
      return {};
    }
    const auto stage =
        navigate ? MovementStage::Navigate : MovementStage::Direct;
    const auto target =
        navigate ? NavTarget(input->m_state)
                 : Position{from.m_x + static_cast<float>(move->m_x), from.m_y,
                            from.m_z + static_cast<float>(move->m_z)};
    MovementSample sample{
        .m_from = from,
        .m_target = target,
        .m_maxStep = static_cast<float>(std::hypot(move->m_x, move->m_z)),
        .m_stage = stage};
    return {false, WorkRequest{static_cast<Id>(stage), Pack(sample), m_query}};
  }

  // 只接收 Scene 已核对任务身份、Tick 和资源版本的结果。
  void commit(EntityBinding binding, Id,
              std::span<const std::byte> output) override {
    const auto position = Unpack<Position>(output);
    if (position != m_frame->m_actors.at(binding.m_entity).m_position) {
      writableFrame().place(binding, position);
    }
  }

 private:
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
  std::unique_ptr<SpaceRules> m_rules;  // 分片 VM 内独立的本场规则。
  std::shared_ptr<MapFrame> m_frame;             // 当前整步的实体与空间索引。
  std::map<Id, Position> m_spawns;               // 已配置实体的出生位置。
};

}  // namespace

std::unique_ptr<SpaceSimulation> CreateMapSimulation(lua_State* vm,
                                                     SpaceId space_id,
                                                     const MapConfig& config) {
  auto map = SpatialMap::Load(config.m_mapFile);
  auto rules = LoadRulePackage(config.m_ruleConfigFile, config.m_rulesFile);
  if (rules.m_resourceId != map->version()) {
    throw std::invalid_argument(
        "rule package and map resource versions differ");
  }
  return std::make_unique<MapSimulation>(vm, space_id, config, std::move(map),
                                         rules);
}

}  // namespace pop
