// 用正式动作表、场景时钟和地图检查毫秒争用。交付仅捕获内存事实，不接入业务库。
#include <algorithm>
#include <iostream>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "engine/net/combat_publication.h"
#include "engine/scene/map_simulation.h"
#include "engine/script/space_rules.h"
#include "godogs/vehicle_scene.h"

namespace pop::haul {
namespace {

// 只观察一批决定的关联，不伪造已持久化回执。
class Capture final : public CombatPort {
 public:
  bool reserve(bool growth) override { return !growth && m_ready; }
  bool healthy() const override { return m_ready; }
  void release(bool) override {}
  void publishGroup(std::vector<CombatMember>& members) override {
    m_groups.push_back(members);
  }
  void publish(bool, SpaceId, Id, Id, Id, Id, const wire::MiningRequest&,
               wire::MiningReply&) override {}
  bool recall(Id, const wire::MiningRequest&, wire::MiningReply&) override {
    return false;
  }
  bool query(Id, Id, wire::MiningReply&) override { return false; }
  void remember(Id, const wire::MiningRequest&, const wire::MiningReply&) override {}
  void mark(Id, Id) override {}
  Id published() const override { return 0; }
  std::string recoverScene(SpaceId, Id) override { return {}; }
  bool recorded(SpaceId, Id, Id, TimePoint) override { return false; }
  bool drain(TimePoint, CombatScope) override { return false; }

  bool m_ready = true;  // 模拟预留不足或记录故障。
  std::vector<std::vector<CombatMember>> m_groups;  // 本场提交给日志的组。
};

// 显式位置和事件捕获。场景内的选择、判伤、保护和分段均调用正式代码。
struct Frame {
  // VehicleScene 读取的已提交移动状态。
  struct Actor {
    EntityBinding m_binding{};  // 受控生命。
    Position m_position{};      // 当前脚底。
    FootState m_foot{};         // 步态。
    yard::Motion m_motion{};    // 运动状态。
    int m_health = 0;           // 生命。
    int m_resource = 0;         // 体力。
    Id m_actionId = 0;          // 动作。
    Id m_inputSeq = 0;          // 移动序号。
    Id m_lifeId = 0;            // 角色生命代次。
    bool m_dead = false;        // 该代生命已结束。
    CombatMotionState m_motionState{};  // 与生命和位置一同发布的活动动作。
    std::int64_t m_staggerUntilMs = 0;  // 失衡截止的场景逻辑毫秒。
  };
  std::map<Id, Actor> m_actors;  // 当前场景。
  SpatialGrid m_grid{8};         // 位置索引。
  std::vector<wire::CombatEvent> m_events;  // 本人收到的结果。
  // 仅在多方争用时捕获指定接收者的接触投影，保留原投递次序。
  std::map<Id, std::vector<wire::CombatEvent>> m_contacts;
  // 两名观察者各自的完整发布顺序，用于跨语言复现同一批交战。
  std::map<Id, std::vector<std::shared_ptr<const wire::CombatEvent>>> m_streams;

  // 移动和索引一起更新。
  void place(Actor actor) {
    m_grid.upsert(actor.m_binding.m_entity, actor.m_position);
    m_actors.insert_or_assign(actor.m_binding.m_entity, actor);
  }
  const SpatialGrid& grid() const { return m_grid; }
  float viewRadius() const { return 96.f; }
  std::vector<Id> visibleActors(EntityBinding who) const {
    return *m_grid.nearby(m_actors.at(who.m_entity).m_position, 96, 2 * m_actors.size());
  }
  void combatEvent(Id target, std::shared_ptr<const wire::CombatEvent> event,
                   std::size_t = 0) {
    if (event->actor_id() == target || (event->op() < 0 && target == 501))
      m_events.push_back(*event);
    if (auto it = m_contacts.find(target); it != m_contacts.end()) {
      if (event->stage() == 2) it->second.push_back(*event);
      m_streams[target].push_back(std::move(event));
    }
  }
};

// 失败信息必须带具体条件，便于单次定位时点。
void Check(bool value, const std::string& reason) {
  if (!value) throw std::runtime_error(reason);
}

// 每一组合单独建立场景，全部时点相对同一起点。
struct Match {
  VehicleScene m_scene;  // 正式车辆战斗规则。
  CombatSpace m_combat;  // 权威生命。
  SpaceRules& m_rules;   // 正式 Lua。
  Frame m_frame;         // 角色和事件。
  std::shared_ptr<Capture> m_log = std::make_shared<Capture>();
  std::map<Id, int> m_kind;  // 已安装武器。
  Id m_next = 1;             // 请求原号。
  Id m_revision = 0;         // 本例按推进次数模拟分片的场景发布序号。

  Match(const SpatialMap& map, const char* road, SpaceRules& rules)
      : m_scene(101, road, 2, false), m_combat(map, 101), m_rules(rules) {
    g_combatPort = m_log;
    time(0);
  }
  ~Match() { g_combatPort.reset(); }

  // 在第 10000 毫秒开始，模拟步边界每 50 毫秒一次。
  Milliseconds time(int ms) {
    const auto elapsed = Milliseconds(10000 + ms);
    m_scene.setSceneTime(TimePoint{} + elapsed, elapsed / TICK_STEP);
    return elapsed;
  }

  // 只触发本时刻到期阶段。按步恢复不应被步间调用额外触发。
  void advance(int ms, bool movement = false) {
    time(ms);
    m_scene.advanceCombat(m_frame, m_combat, m_rules, true, movement,
                          {.m_ownerEpoch = 1,
                           .m_stateVersion = ++m_revision,
                           .m_logicalMs = 10000 + ms});
    Check(m_scene.nextCombatTime() > TimePoint{} + Milliseconds(10000 + ms),
          "未消除到期事件 " + std::to_string(ms));
  }

  // 经业务结果安装正式生命和装备。弹仓统一只留一发。
  void spawn(Id id, int kind, int hp, float z, float x = 28) {
    auto& actor = m_frame.m_actors[id];
    actor.m_binding = {id, 1, 1};
    actor.m_position = {x, m_scene.ground(z), z};
    m_frame.place(actor);
    Check(m_combat.bind(actor.m_binding, actor.m_position, m_rules.combatDefaults(), id),
          "地图绑定失败");
    Check(!m_scene.combatReady(id), "未安装生命前可以交战");
    wire::MiningRequest req;
    req.set_request_id(1);
    wire::MiningReply data;
    data.set_request_id(1);
    data.set_ok(1);
    data.set_hp(hp);
    data.set_life_id(1);
    data.set_space_id(101);
    data.set_market_time_ms(1);
    data.set_medicine(1);
    if (kind) {
      data.set_active_slot(1);
      auto* tool = data.add_tools();
      tool->set_tool_id(id + 8000);
      tool->set_kind(kind);
      tool->set_slot(1);
      tool->set_loaded(1);
      tool->set_capacity(6);
    }
    m_scene.applyCommand(actor.m_binding, m_frame, req, data.SerializeAsString(),
                         m_combat, m_rules, id, 1);
    m_scene.syncCombat(m_combat, actor);
    m_kind[id] = kind;
    Check(m_scene.combatReady(id) && actor.m_health == hp, "生命未同步");
  }

  // 以命令实际到达场景的时间受理，返回生成的原号。
  Id input(int ms, Id id, int op, int expected, int kind = 1, Id parent = 0,
           float direction = 1.f, float side = 0.f) {
    const auto elapsed = time(ms);
    wire::MiningRequest req;
    m_next += 2;
    req.set_request_id(m_next);
    req.set_command_tick(elapsed / TICK_STEP);
    req.set_command_ms((elapsed % TICK_STEP).count());
    req.set_intent_seq(m_next);
    req.set_intent_kind(kind);
    req.set_parent_id(parent);
    req.set_life_id(1);
    req.set_op(op);
    req.set_hit_y(direction);
    req.set_hit_x(side);
    if (op == 31) req.set_qty(2);
    if (m_kind.at(id)) {
      req.set_tool_id(id + 8000);
      req.set_slot(1);
    }
    wire::MiningReply out;
    Check(out.ParseFromString(m_scene.applyCommand(m_frame.m_actors.at(id).m_binding,
              m_frame, req, {}, m_combat, m_rules, id, 1)), "无法读取即时结果");
    Check(out.ok() == expected, "意图 " + std::to_string(op) + " 在 " +
          std::to_string(ms) + " 的即时结果是 " + std::to_string(out.ok()) +
          "，预期 " + std::to_string(expected) + "，" + out.reason());
    return m_next;
  }

  // 本人的本次阶段。
  const wire::CombatEvent& event(Id root, int stage, int segment = 1) const {
    for (const auto& row : m_frame.m_events)
      if (row.root_id() == root && row.stage() == stage && row.segment() == segment)
        return row;
    throw std::runtime_error("缺少原号 " + std::to_string(root) +
                             " 的阶段 " + std::to_string(stage));
  }
  int hp(Id id) const { return m_frame.m_actors.at(id).m_health; }
  int stamina(Id id) const { return m_frame.m_actors.at(id).m_resource; }
};

// 本场只操纵实际输入，走表内固定段和保护时刻。
void Boundaries(const SpatialMap& map, const char* road, SpaceRules& rules) {
  {
    Match m(map, road, rules);
    m.spawn(501, 4, 100, 72);
    m.spawn(502, 0, 100, 74);
    const Id root = m.input(0, 501, 40, 2);
    const auto at = m.m_frame.m_actors.at(501).m_position;
    m.input(31, 502, 31, 1, 1, 0, -1);
    m.advance(31);
    Check(m.m_frame.m_actors.at(501).m_position == at, "旁人输入额外推进跟步");
    m.input(42, 501, 40, 1, 3, root);
    m.advance(42);
    Check(m.m_frame.m_actors.at(501).m_position != at &&
          m.event(root, 3).x() == m.m_frame.m_actors.at(501).m_position.m_x,
          "本人取消前没有推进跟步或事件记录位置错误");
    std::cout << "步间跟步\t旁人纯输入不推进\t本人撤回前推进\n";
  }
  for (int offset : {99, 100}) {
    Match m(map, road, rules);
    m.spawn(501, 4, 100, 72);
    m.spawn(502, 0, 100, 74);
    const Id root = m.input(0, 501, 40, 2);
    m.input(offset, 501, 40, offset == 99 ? 1 : 0, 3, root);
    m.advance(offset);
    m.advance(150);
    Check(m.hp(502) == (offset == 99 ? 100 : 82), "确定点错误");
    std::cout << "大剑撤回\t" << offset << "\t目标剩余\t" << m.hp(502) << '\n';
  }
  for (int offset : {49, 50, 249, 250}) {
    Match m(map, road, rules);
    m.spawn(501, 7, 100, 72);
    m.spawn(502, 0, 100, 74);
    if (offset < 100) m.input(offset, 501, 42, 2);
    m.input(100, 502, 43, 1);
    if (offset >= 100) m.input(offset, 501, 42, 2);
    m.advance(offset + 100);
    const bool protected_now = offset >= 50 && offset < 250;
    Check(m.hp(502) == (protected_now ? 100 : 77) && m.stamina(502) == 75,
          "短闪保护时点错误 " + std::to_string(offset));
    std::cout << "短闪\t" << offset << "\t目标剩余\t" << m.hp(502) << '\n';
  }
  {
    Match m(map, road, rules);
    m.spawn(501, 4, 100, 72);
    m.input(0, 501, 40, 2);
    m.advance(150);
    const Id next = m.input(220, 501, 40, 3);
    m.advance(350);
    m.advance(500);
    Check(m.event(next, 1).start_ms() == 10350 && m.event(next, 1).combo() == 2 &&
          m.event(next, 2).due_ms() == 10500, "预输入未按第二刀时点发动");
    std::cout << "大剑接续\t登记 220\t起手 350\t第二刀 500\n";
  }
  {
    Match m(map, road, rules);
    m.spawn(501, 4, 100, 72);
    const Id first = m.input(0, 501, 40, 2);
    m.advance(150);
    const Id next = m.input(220, 501, 40, 3);
    m.input(240, 501, 43, 1, 1, first);
    m.advance(350);
    Check(m.event(next, 3).stage() == 3 && m.stamina(501) == 75, "短闪没有替换接招");
    std::cout << "短闪替换预输入\t成功\n";
  }
  for (int release : {350, 450, 2500}) {
    Match m(map, road, rules);
    m.spawn(501, 4, 100, 72);
    m.spawn(502, 0, 100, 74);
    const Id first = m.input(0, 501, 41, 2);
    if (release > 400) m.advance(400);
    m.input(release, 501, 41, release < 2500 ? 1 : 0, 2, first);
    m.advance(std::max(release, 400));
    Check(m.stamina(501) == 70 && m.hp(502) == (release < 2500 ? 62 : 100),
          "蓄势扣体或释放错误");
    const auto& motion = m.m_frame.m_actors.at(501).m_motionState;
    if (release < 2500) {
      Check(!motion.m_charging && motion.m_rootId == first &&
            motion.m_nextMs == m.event(first, 2).due_ms() &&
            motion.m_endMs == m.event(first, 2).end_ms(), "延后松手未按实际时点恢复动作");
    } else {
      Check(motion == CombatMotionState{}, "蓄势超时取消后仍有旧动作");
    }
    std::cout << "大剑蓄势松手\t" << release << "\t剩余体力\t" << m.stamina(501)
              << "\t目标剩余\t" << m.hp(502) << '\n';
  }
}

// 交换受理顺序和实际生效时刻，验证同刻允许互杀、先杀终止后发。
void Duel(const SpatialMap& map, const char* road, SpaceRules& rules) {
  for (bool reverse : {false, true}) {
    for (int delay : {0, 20}) {
      Match m(map, road, rules);
      m.spawn(501, 7, 10, 72);
      m.spawn(502, 7, 10, 74);
      const Id first = reverse ? 502 : 501;
      const Id second = reverse ? 501 : 502;
      m.m_next = 2406764076497600001ULL;
      m.input(10, first, 42, 2, 1, 0, reverse ? -1 : 1);
      const Id later = m.input(10 + delay, second, 42, 2, 1, 0, reverse ? 1 : -1);
      m.advance(110);
      m.advance(130);
      Check(!m.hp(second) && m.hp(first) == (delay ? 10 : 0),
            "互杀与先后命中不一致");
      Check(m.m_log->m_groups.size() == 1 &&
            m.m_log->m_groups.front().size() == (delay ? 1U : 2U),
            "最后一发死亡与扣弹未共同提交");
      Check(m.m_frame.m_actors.at(second).m_motionState == CombatMotionState{} &&
            !m.m_frame.m_actors.at(second).m_actionId, "死亡后仍有旧动作");
      if (delay) Check(m.event(later, 3).source_id() == first, "中断来源错误");
      for (const auto& row : m.m_log->m_groups.front()) {
        const auto facts = YAML::Load(row.m_reply.scene_facts());
        Check(facts["loaded_before"].as<int>() == 1 && facts["hits"].size() == 1 &&
              facts["hits"][0]["hp"].as<int>() == 0, "弹仓或致死事实错误");
      }
      // 将正式场景生成的两份原始意图和决定交给 WAL 联调，避免另造互杀结果。
      if (const char* destination = std::getenv("GODOGS_DUEL_DIR");
          destination && !delay && !reverse) {
        for (const auto& row : m.m_log->m_groups.front()) {
          const auto prefix = std::filesystem::path(destination) / std::to_string(row.m_character);
          std::ofstream intent(prefix.string() + ".intent", std::ios::binary);
          std::ofstream result(prefix.string() + ".result", std::ios::binary);
          Check(row.m_intent.SerializeToOstream(&intent) &&
                    row.m_reply.SerializeToOstream(&result) && intent.flush() && result.flush(),
                "无法导出本次同刻决定");
          std::cout << "场景原单\t" << row.m_character << "\t" << row.m_intent.request_id()
                    << "\t命中 " << row.m_reply.victim_id() << "\t伤害 " << row.m_reply.damage() << '\n';
        }
      }
      std::cout << "射击\t先受理 " << first << "\t相差 " << delay
                << "\t存活血量 " << m.hp(501) << "/" << m.hp(502)
                << "\t同批关键事实 " << m.m_log->m_groups.front().size() << '\n';
    }
  }
  {
    Match m(map, road, rules);
    m.spawn(501, 4, 100, 72);
    m.spawn(502, 4, 100, 76);
    m.spawn(503, 0, 20, 74);
    const Id a = m.input(0, 501, 40, 2);
    const Id b = m.input(0, 502, 40, 2, 1, 0, -1);
    m.advance(150);
    Check(!m.hp(503) && m.event(a, 2).result().damage() == 18 &&
          m.event(b, 2).result().damage() == 2 &&
          m.event(b, 2).result().hits(0).theoretical_damage() == 18 &&
          m.m_log->m_groups.at(0).size() == 1, "争一命分配错误");
    // 第一击分得 18 点时还剩 2 点。该次发布两击均应携带最终的死亡状态。
    Check(m.event(a, 2).result().hits(0).victim_hp() == 2,
          "首击分配被批末生命覆盖");
    for (Id root : {a, b}) {
      const auto& event = m.event(root, 2);
      Check(event.publication().revision() == 1 &&
                event.publication().logical_ms() == 10150 &&
                event.publication().owner_epoch() == 1 &&
                event.final_poses_size() == 2,
            "同刻多击的发布身份或玩家范围错误");
      const auto& target = event.final_poses(1);
      Check(target.entity_id() == 503 && target.entity_generation() == 1 &&
                target.life_id() == 1 && target.dead() && target.hp() == 0 &&
                target.z() == m.m_frame.m_actors.at(503).m_position.m_z,
            "同刻多击没有共享受击者批末状态");
    }
    std::cout << "争一命\t18+2\t一次死亡\n";
  }
}

// 显式把 503 移出命中范围，比较同一段起手有无 501 反制的结果。
void Moon(const SpatialMap& map, const char* road, SpaceRules& rules) {
  for (bool counter : {true, false}) {
    Match m(map, road, rules);
    m.spawn(502, 5, 100, 72);
    m.spawn(501, 0, 100, 74, 27.65f);
    m.spawn(503, 0, 100, 74, 28.55f);
    const Id root = m.input(0, 502, 50, 2);
    m.advance(0);
    const auto initial = m.event(root, 1);
    Check(initial.next_ms() == 10300 && initial.second_ms() == 10750 &&
          initial.end_ms() == 11150 && m.stamina(502) == 65, "流月起手时序或消耗错误");
    const auto motion = m.m_frame.m_actors.at(502).m_motionState;
    Check(motion.m_rootId == initial.root_id() && motion.m_startMs == initial.start_ms() &&
          motion.m_nextMs == initial.next_ms() && motion.m_secondMs == initial.second_ms() &&
          motion.m_endMs == initial.end_ms() && motion.m_handKind == 5 &&
          motion.m_combo == initial.combo() && !motion.m_charging,
          "流月动作快照与起手不一致");
    m.advance(300);
    Check(m.m_frame.m_actors.at(502).m_motionState == motion, "流月换段丢失首段时刻");
    Check(m.hp(501) == 87 && m.hp(503) == 87, "流月上挑未同时命中");
    auto actor = m.m_frame.m_actors.at(503);
    actor.m_position.m_x = 32;
    ++actor.m_inputSeq;
    m.m_frame.place(actor);
    if (counter) m.input(600, 501, 31, 1, 1, 0, -1);
    m.advance(600);
    m.advance(750);
    const auto& hit = m.event(root, 2, 2);
    const auto until = counter ? hit.end_ms() : 0;
    Check(hit.final_poses_size() && hit.final_poses(0).entity_id() == 502 &&
              hit.final_poses(0).stagger_until_ms() == until &&
              m.m_frame.m_actors.at(502).m_staggerUntilMs == until,
          "反制失衡结束时间与场景不一致");
    Check(m.m_frame.m_actors.at(502).m_motionState ==
          (counter ? CombatMotionState{} : motion), "流月被反制后动作未结束或正常收势丢失");
    Check(m.hp(501) == (counter ? 87 : 69) && m.hp(503) == 87 &&
          m.stamina(502) == 65 && hit.due_ms() - hit.start_ms() == 750 &&
          hit.result().request_id() == (root ^ 1) &&
          hit.result().stagger_ms() == (counter ? 700 : 0), "流月下压或反制错误");
    std::cout << "流月\t反制 " << counter << "\t501/503 生命 "
              << m.hp(501) << "/" << m.hp(503) << "\t502 体力 " << m.stamina(502)
              << "\t失衡毫秒 " << hit.result().stagger_ms() << '\n';
  }
}

// 同一场景预警与射击在同一毫秒生效，委托资格在死亡前确定。
void HuntTie(const SpatialMap& map, const char* road, SpaceRules& rules,
             bool early) {
  Match m(map, road, rules);
  m.spawn(501, 7, 10, 110.3f, 40.f);
  m.m_scene.activateWorld(R"({
      "ok":1,"pending":0,"escort":[],
      "animals":[
        {"entity_id":900001011,"life_id":1,"kind":1,"hp":0,"max_hp":60},
        {"entity_id":900001012,"life_id":1,"kind":2,"hp":0,"max_hp":70},
        {"entity_id":900001013,"life_id":1,"kind":3,"hp":20,"max_hp":20},
        {"entity_id":900001014,"life_id":1,"kind":4,"hp":0,"max_hp":150}],
      "bounty":{"id":101,"hunter":501,"actor_life":1,"life":1,"stage":2,
                "deadline":4102444800000,"prize":300}
    })", m.m_frame.m_actors);
  m.m_scene.beginRegions(1, 200, TimePoint{} + Milliseconds(10000));
  m.advance(0, true);
  Check(m.m_frame.m_events.size() == 1 && m.m_frame.m_events[0].stage() == 5 &&
        m.m_frame.m_events[0].publication().logical_ms() == 10000 &&
        m.m_frame.m_events[0].due_ms() == 10880, "精英预警未按 880 毫秒锁定");
  const Id shot = m.input(early ? 760 : 780, 501, 42, 2);
  if (early) {
    m.advance(860);
    m.advance(880);
    Check(m.hp(501) == 10 && m.m_log->m_groups.at(0).size() == 1 &&
          std::ranges::any_of(m.m_frame.m_events, [](const auto& event) {
            return event.op() == -2 && event.stage() == 3 && event.source_id() == 501;
          }), "精英死亡后原预警仍可造成伤害");
    std::cout << "预警前 20 毫秒击杀精英\t预警立即中止\t接单人剩余 10\n";
    return;
  }
  m.advance(880);
  Check(!m.hp(501) && m.event(shot, 2).result().victim_hp() == 0 &&
        m.m_log->m_groups.size() == 1 && m.m_log->m_groups[0].size() == 2,
        "精英与接单人未一起阵亡");
  checkpoint::SpaceImage image;
  m.m_scene.saveHunt(image);
  const auto& bounty = image.godogs_world().bounty();
  Check(bounty.stage() == 4 && bounty.hunter() == 501,
        "精英与接单人同刻阵亡丢失资格");
  std::cout << "精英同步阵亡\t预警 880\t委托完成\t接单人 " << bounty.hunter() << '\n';
}

// 共享一次反制、有限格挡体力和药品中断都按同一时刻的接触前状态解决。
void Conflicts(const SpatialMap& map, const char* road, SpaceRules& rules) {
  for (bool reverse : {false, true}) {
    Match m(map, road, rules);
    m.spawn(501, 4, 100, 72, 27.45f);
    m.spawn(502, 4, 100, 72, 28.55f);
    m.spawn(503, 0, 100, 74);
    const Id first = m.input(0, reverse ? 502 : 501, 50, 2);
    const Id next = m.input(0, reverse ? 501 : 502, 50, 2);
    m.input(200, 503, 31, 1, 1, 0, -1);
    m.advance(350);
    Check(m.event(first, 2).source_id() == 503 &&
          m.event(first, 2).result().stagger_ms() == 700 &&
          m.event(next, 2).result().damage() == 26 && m.hp(503) == 74,
          "两次横断未按场景受理顺序争用同一次反制");
    std::cout << "横断争同一反制\t被反制 " << m.event(first, 2).actor_id()
              << "\t另一击扣血 26\n";
  }
  {
    Match m(map, road, rules);
    m.spawn(501, 0, 100, 74);
    m.m_frame.m_contacts.try_emplace(501);
    m.m_frame.m_contacts.try_emplace(502);
    m.input(0, 501, 31, 1, 1, 0, -1);
    for (int i = 0; i < 6; ++i) {
      const float angle = (-50.f + 20.f * i) * yard::DEG;
      const float x = std::sin(angle), z = std::cos(angle);
      m.spawn(502 + i, 7, 100, 74 - 3 * z, 28 - 3 * x);
      m.input(0, 502 + i, 42, 2, 1, 0, z, x);
    }
    m.advance(100);
    int pressure = 0;
    for (const auto& event : m.m_frame.m_events)
      if (event.stage() == 2)
        for (const auto& hit : event.result().hits())
          pressure += hit.pressure();
    Check(pressure == 100 && m.stamina(501) == 0 && m.hp(501) == 27,
          "同刻多次受压重复使用剩余体力");
    // 501 既在视野内又是受击者，502 出手一次并旁观另外五发。
    for (const auto& [id, rows] : m.m_frame.m_contacts) {
      Check(rows.size() == 6, "同刻六发接触漏发或重复投递");
      if (const auto* folder = std::getenv("GODOGS_PUBLICATION_DIR");
          folder && *folder) {
        const auto& events = m.m_frame.m_streams.at(id);
        wire::ObserverView view;
        view.set_space_id(101);
        std::size_t end = 0;
        for (std::size_t i = 0; i < events.size(); ++i)
          CopyPublishedEvent(events, 1, i, end, *view.add_combat_events());
        const auto file = std::filesystem::path(folder) /
                          (std::to_string(id) + ".publication");
        std::ofstream output(file, std::ios::binary);
        Check(view.SerializeToOstream(&output) && output.flush(),
              "无法导出双方的同刻六发事件");
      }
      Id previous = 0;
      for (const auto& row : rows) {
        const auto& owner = m.event(row.root_id(), 2);
        Check(row.commit_seq() > previous &&
                  row.commit_seq() == owner.commit_seq() &&
                  row.publication().revision() == owner.publication().revision() &&
                  row.final_poses_size() == 2 &&
                  row.final_poses(0).entity_id() == owner.actor_id() &&
                  row.final_poses(1).entity_id() == 501 &&
                  row.final_poses(1).hp() == 27 &&
                  row.result().hits_size() == owner.result().hits_size(),
              "同刻六发接触投影次序或目标数错误");
        previous = row.commit_seq();
        const bool self = id == owner.actor_id();
        if (!self)
          Check(!row.binding() && !row.intent_seq() && !row.stamina_before(),
                "观察者收到了出手者的私有字段");
        for (int i = 0; i < owner.result().hits_size(); ++i) {
          const auto& hit = owner.result().hits(i);
          const auto& seen = row.result().hits(i);
          const bool entitled = self || hit.victim_id() == id;
          Check(seen.victim_id() == hit.victim_id() &&
                    seen.pressure() == (entitled ? hit.pressure() : 0),
                "同刻六发的目标或防御耗体投影错误");
        }
      }
    }
    std::cout << "同刻六发\t防御耗体 " << pressure << "\t剩余生命 27\n";
  }
  {
    Match m(map, road, rules);
    m.spawn(501, 4, 100, 72);
    m.spawn(502, 0, 100, 74);
    const Id charge = m.input(0, 501, 41, 2);
    m.advance(0);
    Check(m.m_frame.m_actors.at(501).m_motionState.m_charging, "蓄势未显示等待松手");
    m.input(250, 502, 30, 2, 1, 0, -1);
    m.input(300, 501, 41, 1, 2, charge);
    m.advance(300);
    Check(!m.m_frame.m_actors.at(501).m_motionState.m_charging, "已登记松手仍显示蓄势");
    m.advance(400);
    const auto motion = m.m_frame.m_actors.at(501).m_motionState;
    Check(motion.m_rootId == charge && motion.m_nextMs == m.event(charge, 2).due_ms() &&
          motion.m_endMs == m.event(charge, 2).end_ms(), "蓄势收势时刻与释放不一致");
    Check(m.hp(501) == 83 && m.hp(502) == 62 &&
          m.event(charge, 2).result().stagger_ms() == 0,
          "蓄势释放和轻击同刻时丢失接触前抗轻击状态");
    std::cout << "蓄势释放同刻受轻击\t双方承伤\t释放者无失衡\n";
  }
  for (int hp : {10, 50}) {
    Match m(map, road, rules);
    m.spawn(501, 0, hp, 74);
    m.spawn(502, 7, 100, 72);
    const Id medicine = m.input(0, 501, 45, 2);
    m.input(1100, 502, 42, 2);
    m.advance(1200);
    const auto& group = m.m_log->m_groups.at(0);
    Check(m.hp(501) == std::max(0, hp - 23) && m.event(medicine, 3).source_id() == 502 &&
          group.size() == 1 && group.front().m_intent.op() == 42,
          "受击同刻用药错误扣药或恢复生命");
    std::cout << "同刻用药\t原生命 " << hp << "\t剩余 " << m.hp(501)
              << "\t没有用药单\n";
  }
  {
    Match m(map, road, rules);
    m.spawn(501, 5, 100, 72);
    m.spawn(502, 4, 100, 74);
    const Id moon = m.input(0, 501, 50, 2);
    m.input(150, 502, 40, 2, 1, 0, -1);
    m.advance(300);
    m.advance(750);
    const auto& rise = m.event(moon, 2);
    const auto& cancel = m.event(moon, 3, 2);
    Check(m.hp(501) == 82 && m.hp(502) == 87 &&
          rise.commit_seq() < cancel.commit_seq() && cancel.source_id() == 502,
          "上挑同刻互击错误抹去本段或未中断下压");
    std::cout << "上挑同刻互击\t先通知上挑\t再中断下压\n";
  }
  {
    Match m(map, road, rules);
    m.spawn(501, 5, 100, 72);
    m.spawn(502, 0, 100, 74);
    m.m_log->m_ready = false;
    m.input(0, 501, 50, 0);
    m.advance(1);
    Check(m.stamina(501) == 100, "记录不足时起手仍然扣体");
    m.m_log->m_ready = true;
    const Id moon = m.input(2, 501, 50, 2);
    m.advance(302);
    m.m_log->m_ready = false;
    m.advance(752);
    m.m_log->m_ready = true;
    m.advance(800);
    Check(m.hp(502) == 87 && m.stamina(501) == 65 &&
          m.event(moon, 3, 2).stage() == 3, "无法交付的下压仍然结算");
    std::cout << "记录不可用\t起手前不扣体\t下压中止后不补打\n";
  }
}

}  // namespace
}  // namespace pop::haul

// 参数顺序为场景地图、道路、规则配置、Lua 规则。
int main(int argc, char** argv) {
  if (argc != 5) return 2;
  try {
    const auto map = pop::SpatialMap::Load(argv[1]);
    const auto package = pop::LoadRulePackage(argv[3], argv[4]);
    auto vm = pop::CreateLuaVm();
    pop::SpaceRules rules(vm.get(), 101, package);
    pop::haul::Moon(*map, argv[2], rules);
    pop::haul::Boundaries(*map, argv[2], rules);
    pop::haul::Duel(*map, argv[2], rules);
    pop::haul::HuntTie(*map, argv[2], rules, false);
    pop::haul::HuntTie(*map, argv[2], rules, true);
    pop::haul::Conflicts(*map, argv[2], rules);
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
