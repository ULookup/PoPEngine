// 声明单个 Space 的战斗状态，由 Scene 在每个 Tick 完整提交移动、动作和弹体。
#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "engine/runtime/mailbox.h"
#include "engine/scene/combat_action.h"
#include "engine/scene/combat_effects.h"
#include "engine/scene/economy.h"
#include "engine/scene/observer_view.h"
#include "engine/scene/phase_queries.h"
#include "engine/script/space_rules.h"
#include "engine/spatial/spatial_map.h"

namespace pop {
namespace checkpoint {
// 场景所有权交接使用的私有恢复包。
class SpaceImage;
}  // namespace checkpoint

// 已受理请求的原始参数与终态，保存至该生命周期的有界重试窗口。
struct CombatRecord {
  Id m_actionId;            // 规则包内动作标识。
  Id m_target;              // 最初指定的目标实体。
  Id m_targetGeneration;    // 最初指定的目标代次。
  float m_aimX;             // 请求中的原始 X 瞄准分量。
  float m_aimZ;             // 请求中的原始 Z 瞄准分量。
  CombatReceipt m_receipt;  // 首次处理状态和权威 Tick。
};

// 一个生命周期内的临时战斗状态，重连时只替换控制绑定。
struct CombatActor {
  EntityBinding m_binding;               // 当前可信的控制身份。
  Position m_position;                   // 当前已提交位姿（米）。
  int m_health;                          // 规则定义的临时生命值。
  int m_resource;                        // 可供动作消耗的临时资源。
  Tick m_dodgeUntil = 0;                 // 闪避状态的排他截止 Tick。
  Id m_departedRequest = 0;              // 前一地图已结束作用域的动作水位。
  Id m_highRequest = 0;                  // 本生命周期已处理的最大请求号。
  std::map<Id, CombatRecord> m_history;  // 可返回原终态的请求窗口。
  std::map<Id, Tick> m_cooldowns;        // 动作再次可受理的最早服务器步。
  LifeState m_life = LifeState::Alive;   // 经济 NPC 的出生或死亡持久进度。
  Id m_character = 0;                    // 可信入场绑定的持久角色，NPC 为零。
  Id m_killer = 0;                       // 待结算死亡的致死源实体标识。
  LifeReward m_pendingReward{};          // 首次致死时固定的奖励与受益角色。
  bool m_deathSubmitted = false;         // 该死亡已获准由世界分片提交或重试。
  // 由 Scene 在绑定或控制切换的同一步更新。失联留场仍可受击。
  unsigned m_control = 0;

  // 当前连接正在重建场景或已经冻结离场时，实体不阻挡、不承伤。
  bool protectedFromContact() const { return m_control == 2 || m_control == 4; }

  Id m_lastAction = 0;                   // 最近一次成功受理的游戏动作标识。
};

// 起手冻结的规则和 Lua 结果。需要持久事务的接触不提前改写临时生命值。
struct ContactSkill {
  EntityBinding m_source;   // 原会话与角色代次，重绑后旧动作不可执行。
  Id m_request;             // 关联原单的起手号。
  Id m_life;                // 游戏生命代次，复活后作废。
  ActionRule m_rule;        // 生效时点、收势与索敌参数。
  RuleCast m_effect;        // 本段原始效果，按现场格挡与免伤修正。
  // 服务器单调时间，保留在两个模拟步之间完成操作的能力。
  Milliseconds delay() const { return TICK_STEP * static_cast<int>(m_rule.m_delayTicks); }
  Milliseconds recovery() const { return TICK_STEP * static_cast<int>(m_rule.m_cooldownTicks); }
};

// 保留本次动作已冻结的各段。由角色所属的 Scene 独占，技能切换、取消和死亡时清理。
class SkillExecution {
 public:
  // 两段共用单调时钟起点。连续动作的后段不能靠重新起手延长时限。
  void begin(ContactSkill first, std::optional<ContactSkill> second, TimePoint now) {
    m_first = first;
    m_second = second;
    m_start = now;
    m_following = false;
  }
  // 断线、打断与终段完成后丢弃原执行权，已提交的原单仍由持久层查回。
  void cancel() { *this = {}; }
  // 到期时复核起手冻结的身份。后续段不再依赖网络完成包。
  bool matches(EntityBinding binding, Id life, Id root) const {
    return root && m_first.m_source == binding && m_first.m_life == life &&
           m_first.m_request == root;
  }
  // 必须先完成前段判定，再开放下段。任何一段被反制均结束本次动作。
  bool advance(bool deflected) {
    if (deflected || !m_second || m_following) return false;
    m_following = true;
    return true;
  }
  bool following() const { return m_following; }  // 是否正在等待后段。
  const ContactSkill& current() const { return m_following ? *m_second : m_first; }
  // 每段以原起点加绝对偏移，上一段执行和回传耗时不计入。
  TimePoint due() const { return m_start + current().delay(); }

 private:
  ContactSkill m_first{};                // 原单与起手效果。
  std::optional<ContactSkill> m_second;   // 后段效果。
  TimePoint m_start{};                   // 服务端受理时刻。
  bool m_following = false;               // 前段已完成且有下一段。
};

// 接触检测只读取值快照。中心圆用于落点，条带沿施法者运动路径，扇形角为零时检查射线。
struct ContactVolume {
  Position m_origin;       // 施法者的脚底坐标。
  Position m_center;       // 落点或扫掠范围中心。
  Position m_start;        // 视线检测起点。
  float m_x, m_z;          // 单位朝向。
  float m_range;           // 水平距离，米。
  float m_halfArc;         // 半角，弧度。
  float m_pitch;           // 仰角，弧度。
  float m_span, m_drift;   // 条带纵向长度和横向位移。
  float m_halfWidth;       // 条带半宽，米。
  bool m_radial;           // 圆形落点。
  bool m_ranged;           // 按射线高度检查身体。
};

// 同一次接触的目标生命周期与碰撞体。可表示角色以及游戏自行管理的遭遇对象。
struct ContactTarget {
  Id m_id;                    // 目标实体。
  Id m_life;                  // 目标生命代次。
  Position m_at;              // 当前脚底坐标。
  float m_radius, m_height;   // 碰撞半径与高度。
  float m_aimHeight;          // 近战遮挡检测的目标高度。
  bool m_external;            // 目标由场景的遭遇模块维护。
};

// 一对动作和目标占用独立的计算槽。场景只取得通过几何和遮挡检查的结果。
struct ContactHit {
  ContactTarget m_target;  // 接触前的目标值副本。
  std::size_t m_query;     // 所属动作在当前批次中的下标。
  float m_distance = -1;   // 到施法者的水平距离（米），负数表示未命中。
};

// 单次场景裁定内的只读查询。逐招追加候选，计算结束后按原招次取回命中。
class ContactBatch {
 public:
  // 开始一招。相同招式的方向、范围也分别冻结。
  void begin(ContactVolume volume);
  // 为最近一招追加候选，场景仍按原规则复核身份与阵营。
  void add(ContactTarget target);
  // 约 64 KiB 后在招与招之间收齐一次，不拆分单招或限制合法目标。
  bool full() const { return m_hits.size() >= 64 * 1024 / sizeof(ContactHit); }
  // 只在 resolveContacts 完成后读取，下一次改写本批次前有效。
  std::span<const ContactHit> hits(std::size_t index) const;
  // 同一时刻候选较多时复用已完成的临时空间。
  void clear();

 private:
  friend class CombatSpace;
  // 同招的所有目标共用预先计算的角度和连续存储范围。
  struct Range {
    ContactVolume m_volume;  // 冻结的判定形状。
    float m_cosine;          // 水平扇形的半角余弦。
    float m_slope;           // 射线高度随水平距离的变化率。
    std::size_t m_begin;     // 首个目标下标。
    std::size_t m_count;     // 计算前为候选数，计算后为命中数。
  };
  std::vector<Range> m_ranges;     // 按调用方的出招次序排列。
  std::vector<ContactHit> m_hits;  // 所有动作连续排列，按候选数量分段。
};

// 一场战斗的唯一可变状态，Scene 在实例存活期间独占调用。
class CombatSpace {
 public:
  // 借用与 Space 同寿命的烘焙地图，空间索引沿用该地图的格边长。
  explicit CombatSpace(const SpatialMap& map, SpaceId space = 0,
                       PhaseQueries* pool = nullptr);

  // 装配本场游戏声明的奖励、道具生命规则以及世界主写适配器。
  void setEconomy(std::shared_ptr<SceneEconomy> economy,
                  std::map<Id, LifeReward> rewards,
                  std::map<Id, int> item_health);

  // 同代重绑保留当前位姿和请求身份，新代使用规则给定的初始状态。
  bool bind(EntityBinding binding, Position position,
            const CombatDefaults& defaults, Id character = 0);

  // 在本场同一提交点接收场景控制变更。不能跨绑定修改他人状态。
  void setPresence(EntityBinding binding, unsigned control, Position at);

  // 地形和载具只更新空间索引与体力，返回当前权威生命用于发布。
  int syncActor(EntityBinding binding, Position at, int resource);

  // 仅新生命和首次装载调用。后续接触只在当前生命上按序应用增量。
  void beginLife(EntityBinding binding, int health);
  int applyContact(EntityBinding binding, int delta, int maximum);

  // 带持久回执的动作与普通动作共用规则执行器。冻结效果，交由当前场分段接触。
  std::optional<ContactSkill> prepareContact(
      SpaceRules& rules, EntityBinding source, Id request, Id life, Id action,
      int health, int resource, float aim_x, float aim_z);

  // 只读阶段精筛候选，不依赖客户端可见集。合法目标随后由场景顺序结算。
  std::vector<Id> contactCandidates(const ContactSkill& skill, Position center,
                                    float radius) const;
  // 在同一只读阶段并行检查范围和遮挡，按距离、实体号返回可命中的目标。
  // clear_path 可被并发调用，只借用本次调用返回前保持不变的场景数据。
  void resolveContacts(
      Tick tick, ContactBatch& batch,
      const std::function<bool(Position, Position)>& clear_path);

  // 游戏规则选择携带的临时状态；冻结与移除在同一个场景安全点。
  std::string depart(EntityBinding binding, Tick tick,
                     const CombatDefaults& rules);
  // 移除该角色在旧图的在途效果与空间索引。
  void removeAvatar(Id entity);
  // 仅对已验证的刚迁入实体安装源规则导出的值。
  void importAvatar(EntityBinding binding, Tick tick, const std::string& carry);
  // 读取刚刚提交的各实体状态以更新本步发布帧。
  const std::map<Id, CombatActor>& actors() const { return m_actors; }

  // 生命周期登记、死亡终态和初次恢复期间不运行该角色的移动脚本。
  bool canMove(Id entity) const {
    const auto& actor = m_actors.at(entity);
    return !m_recovering && !actor.m_control && actor.m_life == LifeState::Alive;
  }

  // 刚提交步的真实工作量和单调时钟耗时。
  const PhaseMetrics& metrics() const { return m_metrics; }

  // 对各目标仍有效或刚刚到期的威胁预警，列表按预期生效步排序。
  const std::map<Id, std::vector<ThreatNotice>>& threats() const {
    return m_threats;
  }
  // 本步某目标收到的独立威胁超过单条观察结果可携带的数量。
  const std::set<Id>& threatOverflow() const { return m_overflow; }

  // destinations 是每名实体本步意图终点。返回与输入逐项对应的动作回执。
  std::vector<CombatReceipt> step(Tick tick, TimePoint now,
                                  const std::map<Id, Position>& destinations,
                                  std::span<const CombatAction> actions,
                                  SpaceRules& rules, bool allow_decisions);

  // 将在途效果、实体状态与防重窗口一并写入该步的恢复包。
  void save(checkpoint::SpaceImage& image) const;

  // 校验整个恢复包后安装本场状态及索引，失败时抛出异常。
  void restore(const checkpoint::SpaceImage& image,
               const CombatDefaults& defaults,
               const std::map<Id, Position>& configured_spawns);

 private:
  // 每个生命周期保留的请求号跨度。
  static constexpr Id REQUEST_WINDOW = 128;
  // 前摇和飞行物共同消耗的名额，避免游戏规则无限制地产生在途状态。
  static constexpr size_t MAX_PENDING = 4096;

  // 规则调用期间借用当前步几何，调用结束后即销毁。
  class View;

  // 已成功受理的效果持有原规则和回调的值副本，后续规则发布不改变它。
  struct Effect {
    EntityBinding m_source;  // 发起者身份，生效时核对生命周期。
    Id m_request;            // 跨会话的请求标识。
    Id m_target;             // 指定目标的实体标识。
    Id m_targetGeneration;   // 指定目标的生命周期。
    ActionRule m_rule;       // 受理时的阶段、优先级、范围和运动参数。
    RuleCast m_cast;         // 已通过校验的效果数值。
    Tick m_due;              // 下次推进或第一次生效的 Tick。
    Position m_position{};   // 飞行弹体当前位姿。
    float m_aimX;            // 归一化后的飞行方向 X。
    float m_aimZ;            // 归一化后的飞行方向 Z。
    float m_remaining;       // 弹体尚可飞行的米数。
    bool m_flying = false;   // 已在生效阶段创建的在途弹体。
  };

  // 该步运动阶段内各次接触后的坐标，时间为 [0,1] 的归一化模拟步。
  using Trajectory = std::vector<std::pair<float, Position>>;

  // 等待道具事务期间，只延后与目标生命有关的效果；两种终态各保留一个
  // 已按权威顺序应用后续生命变化的绝对值，容量与等待时长无关。
  struct ItemBarrier {
    std::string m_operation;  // 已提交扣除的操作号。
    Id m_character;           // 被保护的实体。
    Id m_generation;          // 屏障建立时的目标生命周期。
    int m_decidedHealth;      // 原决定提交给世界分片的绝对生命。
    int m_applyHealth;        // 生效后再叠加在途命中的结果。
    int m_cancelHealth;       // 取消后再叠加相同在途命中的结果。
  };

  // 收取已持久的出生、死亡和道具决定。启动恢复期间暂缓战斗提交。
  bool advanceEconomy(bool allow_decisions);
  // 当前生命周期的发起者是否正处于道具决定屏障中。
  bool itemLocked(const CombatActor& actor) const;

  // 依据地图、各自起点与预定终点共同裁定该步的角色运动。
  void moveActors(const std::map<Id, Position>& destinations,
                  const CombatDefaults& defaults);

  // 收集水平线段经过的候选（含跨格运动余量），集合包含所有权威实体。
  std::vector<Id> candidates(Position from, Position to, float margin) const;

  // 完整轨迹求交。规则入口限制格查询及轨迹段数，权威弹体遍历整份候选。
  RuleSweep trace(Position from, Position to, float radius, float body_radius,
                  float end_time, Id source, size_t budget) const;

  // 返回移动与碰撞阶段结束时的位置，同 Tick 先提交的击退仍使用原几何判定。
  Position phasePosition(Id entity) const;

  // 取当前场可接受的动作，先查同生命周期的重试记录，再校验并提交。
  CombatReceipt accept(const CombatAction& action, Tick tick, TimePoint now,
                       SpaceRules& rules);

  // 校验资源、运行受保护的规则并提交成功的回调和临时消耗。
  InputResult cast(const CombatAction& action, Tick tick, SpaceRules& rules,
                   CombatActor& actor);

  // 共用施法校验与 Lua 调用，不能在此修改生命、资源或推进下一段。
  std::optional<RuleCast> evaluateCast(const CombatAction& action, Tick tick,
                                      SpaceRules& rules, int health, int resource);

  // 执行已确认的生效阶段。需下步推进的效果加入有界的在途集合。
  void resolve(Effect effect, Tick tick, const CombatDefaults& defaults);

  // 沿弹体轨迹和各角色本步运动轨迹找最早接触，掩体与目标并列时掩体优先。
  void fly(Effect effect, Tick tick, const CombatDefaults& defaults);

  // 以当前有效的前摇和弹道生成观察预警，权威命中独立于发送容量。
  void updateThreats(Tick tick, const SpaceRules& rules);

  // 将本次效果提交至指定实体；击退使用本场的地图与动态阻挡。
  void apply(const Effect& effect, CombatActor& target, Tick tick,
             Position origin, const CombatDefaults& defaults);

  std::shared_ptr<SceneEconomy> m_economy;   // 仅收发值副本，不进行同步 I/O。
  std::map<Id, LifeReward> m_rewards;        // 游戏地图的经济 NPC 和奖励规则。
  std::map<Id, int> m_itemHealth;            // 每份道具的生命变化量。
  std::optional<ItemBarrier> m_itemBarrier;  // 本场顺序处理的一份待决道具。
  Id m_effectSeq = 0;                        // 已安装的世界分片决定序号。
  bool m_recovering = false;                 // 初次追平持久决定后开放战斗。
  const SpatialMap& m_map;             // 借用已预热的不可变几何资源。
  PhaseQueries* m_pool;                // Worker 的本地 CPU 计算池，允许单线程。
  QueryPhase m_phase;                  // 本步只读任务的 Space、Tick 和资源。
  mutable PhaseMetrics m_metrics{};    // 只有分片线程在屏障前后计数。
  std::map<Id, std::vector<ThreatNotice>> m_threats;  // 按目标索引的预警。
  std::set<Id> m_overflow;             // 单个观察者的预警超出传输预算。
  SpatialGrid m_grid;                  // 当前步的权威坐标索引。
  std::map<Id, CombatActor> m_actors;  // 按身份有序的实体。
  std::vector<Effect> m_pending;       // 已受理但尚未结束的效果。
  std::map<Id, Trajectory> m_paths;    // 仅当前步有效的目标运动轨迹。
  std::map<Id, Position> m_displaced;  // 本步首次击退前的权威几何位置。
  float m_maxTravel = 0;               // 本步各轨迹总长上界（米）。
  size_t m_outstanding = 0;            // 当前占用的在途效果名额。
};

}  // namespace pop
