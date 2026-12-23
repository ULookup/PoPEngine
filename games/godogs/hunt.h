// 矿道公开遭遇。生命、移动、预警和命中由 Scene 逐步推进。
// 出生、回巢和委托资格只由当前场景推进，后台接收既成事实。
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "godogs/combat.h"
#include "godogs/courtyard.h"
#include "realtime.pb.h"
#include "space_checkpoint.pb.h"

namespace pop::haul {

// 每个实例沿用原始编号和出生地，本次生命变化与相关任务共用同一战斗记录。
class Hunt {
  // 公开姿态、出生地与这一轮动作进度。
  struct Animal {
    wire::Beast m_body;
    Position m_home{};
    TimePoint m_until{}, m_lastHit{}, m_blocked{};
    int m_cycle = 0;
    bool m_reset = false;
    bool m_returning = false;
    bool m_enraged = false;
  };
  std::map<Id, Animal> m_animals;
  std::map<Id, std::pair<Id,int>> m_saved;  // 接管后尚待业务核实的代次与剩余生命。
  TimePoint m_previous{};                   // 上一步 AI 的单调时刻。
  checkpoint::GodogsBounty m_bounty;        // 本场最新一份公开委托。
  bool m_changed = false;  // 已随此次战斗预留，尚待追加的委托结果。

  // 只以本次机会的持久标识初始化随机源，恢复同一机会时结果相同。
  static bool Appears(const wire::Beast& b) {
    std::seed_seq seed{unsigned(b.entity_id()), unsigned(b.entity_id() >> 32),
                       unsigned(b.life_id()),   unsigned(b.life_id() >> 32),
                       unsigned(b.next_ms()),   unsigned(b.next_ms() >> 32)};
    std::mt19937 random(seed);
    return std::uniform_int_distribution<int>(0, 99)(random) < 16;
  }

  // 新生命清除旧仇恨、动作、目标和已耗血量；失效委托的回巢精英直接回收。
  static void Born(Animal& a, bool retired = false) {
    auto& b = a.m_body;
    const Id id = b.entity_id();
    const Id life = b.life_id() + 1;
    const int kind = b.kind();
    const int health = b.max_hp();
    a = {};
    a.m_home = Home(kind);
    b.set_entity_id(id);
    b.set_life_id(life);
    b.set_kind(kind);
    b.set_max_hp(health);
    b.set_hp(retired ? 0 : health);
    b.set_action(retired ? 6 : 0);
    b.set_phase(1);
    b.set_x(a.m_home.m_x);
    b.set_y(a.m_home.m_y);
    b.set_z(a.m_home.m_z);
    b.set_dir_z(-1);
  }

  // 只有当前委托生命代次中的首次有效命中或防御赋予资格。
  void participate(Id hunter, Id generation, Id actor_life) {
    if (m_bounty.stage() != 2 || m_bounty.hunter() != hunter ||
        m_bounty.life() != generation || m_bounty.actor_life() != actor_life)
      return;
    m_changed = true;
    m_bounty.set_stage(3);
    m_bounty.set_note("已参与，留在活动区等待击败");
  }

  // 完成时只声明已符合资格，到账由平台回执确认。
  void finish(Id at, bool pay, const char* reason) {
    m_changed = true;
    m_bounty.set_stage(pay ? 4 : 5);
    m_bounty.set_next_ms(at + 30000);
    m_bounty.set_note(reason);
  }

  // 这四个遭遇位于平坦路段，绕行和追逐仍检查道路与动态车身。
  static Position Home(int kind) {
    if (kind == 1) return {24,4.6f,71};
    if (kind == 2) return {34,4.6f,89};
    if (kind == 3) return {40,4.6f,112};
    return {54,4.6f,145};
  }
  static Position Feet(const wire::Beast& b) { return {b.x(),b.y(),b.z()}; }
  static float Range(Position a, Position b) {
    return std::hypot(a.m_x-b.m_x,a.m_z-b.m_z);
  }
  static void Start(Animal& beast, int action, int duration, TimePoint now) {
    auto& b = beast.m_body;
    b.set_action(action);
    b.set_duration_ms(duration);
    b.set_remaining_ms(duration);
    beast.m_until = now + Milliseconds(duration);
  }
  static void Face(wire::Beast& b, Position dest) {
    const auto d = Range(Feet(b),dest);
    if (d < .01f) return;
    b.set_dir_x((dest.m_x-b.x())/d);
    b.set_dir_z((dest.m_z-b.z())/d);
  }

 public:
  // 保留原存活代次兼容读者，也保存死亡后的复生时间和委托结果。
  void save(checkpoint::SpaceImage& image) const {
    auto* world = image.mutable_godogs_world();
    if (m_bounty.id()) *world->mutable_bounty() = m_bounty;
    for (const auto& [id, previous] : m_saved) {
      auto* row = image.add_godogs_beasts();
      row->set_character(id);
      row->set_life(previous.first);
      row->set_hp(previous.second);
    }
    for (const auto& [id, animal] : m_animals) {
      const auto& body = animal.m_body;
      wire::Beast record;
      record.set_entity_id(id);
      record.set_kind(body.kind());
      record.set_life_id(body.life_id());
      record.set_max_hp(body.max_hp());
      record.set_hp(body.hp());
      record.set_next_ms(body.next_ms());
      record.set_hit_id(body.hit_id());
      record.set_last_by(body.last_by());
      world->add_beasts(record.SerializeAsString());
      if (!body.hp()) continue;
      auto* row = image.add_godogs_beasts();
      row->set_character(id);
      row->set_life(body.life_id());
      row->set_hp(body.hp());
    }
  }

  // 旧快照无死亡计时，接管时仍以可靠记录对应的代次为准。
  void restore(const checkpoint::SpaceImage& image) {
    for (const auto& row : image.godogs_beasts()) {
      if (!row.character() || !row.life() || row.hp() <= 0 ||
          !m_saved.emplace(row.character(), std::pair{row.life(),row.hp()}).second)
        throw std::invalid_argument("invalid Godogs beast life image");
    }
    wire::MiningReply saved;
    for (const auto& row : image.godogs_world().beasts()) {
      auto* b = saved.add_beasts();
      if (!b->ParseFromString(row) || !b->entity_id() || b->hp() < 0 ||
          b->hp() > b->max_hp() || b->kind() < 1 || b->kind() > 4)
        throw std::invalid_argument("invalid beast timer");
    }
    install(saved);
    m_bounty = image.godogs_world().bounty();
  }

  // 提供给玩家攻击的当步候选。旧生命的延迟命中不可用于刷新后的怪物。
  std::map<Id,Position> targets() const {
    std::map<Id,Position> result;
    for (const auto& [id,a] : m_animals) {
      if (a.m_body.hp() && !a.m_returning) result.emplace(id, Feet(a.m_body));
    }
    return result;
  }
  // 与造型一致的受击外形分类。
  int kind(Id id) const { return m_animals.at(id).m_body.kind(); }
  int health(Id id) const { return m_animals.at(id).m_body.hp(); }
  Id life(Id id) const {
    auto it = m_animals.find(id);
    return it == m_animals.end() ? 0 : it->second.m_body.life_id();
  }

  // 命中试算完成后在同一个场景调用内扣血，掉落和赏金跟随该次决议异步处理。
  int damage(Id id, Id source, Id request, int& amount, Id at, Id actor_life,
             const auto& actors, TimePoint now) {
    auto& a = m_animals.at(id);
    auto& b = a.m_body;
    amount = std::min(amount, b.hp());
    b.set_hp(b.hp() - amount);
    b.set_last_by(source);
    b.set_hit_id(request);
    a.m_lastHit = now;
    if (!b.hp()) {
      b.set_action(6);
      b.set_next_ms(at + (b.kind() == 4 ? 90000 : 32000));
    }
    if (b.kind() == 3 && amount > 0 && m_bounty.life() == b.life_id() &&
        (m_bounty.stage() == 2 || m_bounty.stage() == 3)) {
      if (at >= m_bounty.deadline()) {
        finish(at, false, "委托已过期");
      } else {
        participate(source, b.life_id(), actor_life);
        if (!b.hp()) {
          const auto it = actors.find(m_bounty.hunter());
          if (m_bounty.stage() != 3)
            finish(at, false, "未有效参与，未获得赏金");
          else if (it == actors.end() || !InArea(it->second.m_position, 3500))
            finish(at, false, "击败时已离开区域，未获得赏金");
          else
            finish(at, true, "精英已击败，赏金结算中");
        }
      }
    }
    return b.hp();
  }

  // 活跃委托只属于接取时的本人生命。
  Id hunter() const {
    return m_bounty.stage() >= 1 && m_bounty.stage() <= 3 ? m_bounty.hunter()
                                                          : 0;
  }

  // 恢复时只允许终止同一接单人的同一份未结委托。
  Id activeOrder(Id person) const {
    return person && person == hunter() ? m_bounty.id() : 0;
  }

  // 人物和精英同时死亡的范围攻击先完成整段，再结算接单人死亡。
  void end(Id person, Id at, bool death) {
    if (person && hunter() == person)
      finish(at, false, death ? "接单人已死亡" : "接单人已离场");
  }

  // 触发和领奖沿用厘米取整的活动半径。
  static bool InArea(Position p, int radius) {
    return std::hypot(std::lround(p.m_x * 100) - 4000,
                      std::lround(p.m_z * 100) - 11200) <= radius;
  }

  // 是否已产生需随当前记录提交的任务变化。
  bool changed() const { return m_changed; }

  // 发布前消费本次最终状态，合并同一攻击的首次参与和击杀。
  std::string decision() {
    if (!std::exchange(m_changed, false)) return {};
    const auto& b = m_bounty;
    return ",\"bounty\":{\"id\":" + std::to_string(b.id()) +
           ",\"hunter\":" + std::to_string(b.hunter()) +
           ",\"actor_life\":" + std::to_string(b.actor_life()) +
           ",\"life\":" + std::to_string(b.life()) +
           ",\"stage\":" + std::to_string(b.stage()) +
           ",\"next_ms\":" + std::to_string(b.next_ms()) + ",\"note\":\"" +
           b.note() + "\"}";
  }

  // 在模拟步内追逐。预告开始后落点固定，冲出圆或利用车体遮挡都能躲避。
  void tick(const auto& actors, const auto& jobs, const auto& visible,
            const auto& seated, const auto& nearby, TimePoint now,
            const auto& telegraph) {
    const float dt = std::clamp(
        std::chrono::duration<float>(now - m_previous).count(), 0.f, .1f);
    m_previous = now;
    for (auto& [id,a] : m_animals) {
      auto& b = a.m_body;
      const auto p = Feet(b);
      if (!b.hp()) continue;
      const bool elite = b.kind() >= 3;
      const bool fury = elite && 2*b.hp() <= b.max_hp();
      const bool ranged = b.kind() == 2 || (elite && a.m_cycle % (fury ? 2 : 3) == 1);
      b.set_remaining_ms(std::max(0,static_cast<int>(
          std::chrono::duration_cast<Milliseconds>(a.m_until-now).count())));
      if (b.action() == 2 || b.action() == 3 ||
          (b.action() == 4 && now < a.m_until)) continue;
      if (fury && !a.m_enraged) {
        a.m_enraged = true;
        b.set_phase(2);
        Start(a, 4, 1050, now);
        continue;
      }

      Id best = 0;
      Position goal = a.m_home;
      float score = 1e6f;
      const float leash = elite ? 23.f : 14.f;
      if (!a.m_returning) {
        for (Id other : nearby(a.m_home, leash)) {
          const auto& actor = actors.at(other);
          const auto at = actor.m_position;
          const auto entry = jobs.find(other);
          if (entry == jobs.end() || seated(other) ||
              actor.m_foot.m_control >= 2 || entry->second.m_view.hp() <= 0 ||
              at.m_z <= 34)
            continue;
          const bool attacker = b.last_by() == other && now-a.m_lastHit < Milliseconds(4500);
          const bool chasing = b.target_id() == other || attacker;
          if (Range(at, a.m_home) > (chasing ? leash
                                     : elite ? 12.f
                                             : 7.f) ||
              !visible(p, at))
            continue;
          const auto weight = Range(p,at) - (attacker ? 3.f : 0.f) -
                              (b.target_id() == other ? 1.6f : 0.f);
          if (weight < score || (weight == score && other < best)) {
            best = other;
            goal = at;
            score = weight;
          }
        }
      }
      if (b.target_id() && !best) a.m_returning = true;
      b.set_target_id(best);
      if (!best) {
        if (a.m_returning || b.hp() < b.max_hp()) {
          a.m_returning = true;
          b.set_action(5);
          if (Range(p,goal) < .3f) a.m_reset = true;
          if (a.m_reset) continue;
        } else {
          b.set_action(0);
          const float t = std::chrono::duration<double>(now.time_since_epoch()).count();
          goal.m_x += 1.35f*std::cos(t*.53f+b.kind());
          goal.m_z += 1.55f*std::sin(t*.39f);
        }
      } else b.set_action(1);
      Face(b,goal);
      const float d = Range(p,goal);
      if (best && d <= (ranged ? 7.f : 2.15f)) {
        b.set_target_x(ranged ? goal.m_x : p.m_x+1.15f*b.dir_x());
        b.set_target_z(ranged ? goal.m_z : p.m_z+1.15f*b.dir_z());
        b.set_radius(ranged ? (elite ? 3.15f : 2.35f) : 1.42f);
        const int windup = ranged ? (fury ? 1150 : 1550) : (fury ? 680 : 880);
        // 从发出预警到完成接触一直持有对应记录额度。
        if (telegraph(b, ranged, now + Milliseconds(windup)))
          Start(a, ranged ? 3 : 2, windup, now);
        continue;
      }
      const float step = std::min(d,dt*(a.m_returning ? 4.8f : !best ? 1.2f : fury ? 4.15f : 3.45f));
      const Position next{p.m_x+step*b.dir_x(),4.6f,p.m_z+step*b.dir_z()};
      if (visible(p,next)) {
        b.set_x(next.m_x);
        b.set_z(next.m_z);
        a.m_blocked = {};
      } else if (a.m_blocked == TimePoint{}) a.m_blocked = now;
      else if (now-a.m_blocked > Milliseconds(3500)) {
        // 动态障碍长期封路时结束追逐，本轮不产生收益。
        a.m_returning = a.m_reset = true;
      }
    }
  }

  // 场景结算前先确认本轮所有有效参与，随后才裁定精英和接单人死亡。
  void qualify(Id beast, Id person, Id actor_life, Id at) {
    if (kind(beast) == 3 && at < m_bounty.deadline())
      participate(person, life(beast), actor_life);
  }

  // 对已经收集过候选的预警只推进一次收势，不允许延迟换目标补打。
  void recoverAttack(Id beast, Id generation, TimePoint now) {
    auto& a = m_animals.at(beast);
    auto& b = a.m_body;
    if (!b.hp() || b.life_id() != generation ||
        (b.action() != 2 && b.action() != 3)) return;
    ++a.m_cycle;
    Start(a, 4, b.phase() == 2 ? 920 : 1450, now);
  }

  // 出生和回巢在固定移动步推进。预警接触由场景与玩家统一处理。
  void facts(Id at, const auto& actors, const auto& jobs, const auto& claim,
             const auto& nearby, const auto& submit) {
    std::string events = "[";
    bool reserved = false;
    const auto reserve = [&](bool growth = false) {
      reserved = claim(growth);
      return reserved;
    };
    // 不同怪物的复生和到期委托各自提交，避免形成不相关的资产依赖。
    const auto flush = [&] {
      if (!reserved) return;
      events += ']';
      submit(events);
      events.resize(1);
      reserved = false;
    };
    auto add = [&](const std::string& row) {
      if (events.size() > 1) events += ",";
      events += row + "}";
    };
    if (hunter() && at >= m_bounty.deadline() && reserve())
      finish(at, false, "委托已过期");
    for (auto& [id, a] : m_animals) {
      flush();
      auto& b = a.m_body;
      if (!b.hp()) {
        if (b.kind() == 3) {
          if (m_bounty.stage() != 1 || at >= m_bounty.deadline()) continue;
          const auto owner = actors.find(hunter());
          const auto job = jobs.find(hunter());
          if (owner == actors.end() || job == jobs.end() ||
              job->second.m_view.life_id() != m_bounty.actor_life() ||
              job->second.m_view.hp() <= 0 ||
              !InArea(owner->second.m_position, 1400))
            continue;
        } else if (!b.next_ms() || b.next_ms() > at) {
          continue;
        }
        if (!reserve()) continue;
        const auto prefix = "{\"id\":" + std::to_string(id) +
                            ",\"life\":" + std::to_string(b.life_id());
        if (b.kind() == 4 && !Appears(b)) {
          b.set_next_ms(at + 90000);
          add(prefix + ",\"next_ms\":" + std::to_string(b.next_ms()));
          continue;
        }
        add(prefix + ",\"spawn\":1");
        Born(a);
        if (b.kind() == 3) {
          m_changed = true;
          m_bounty.set_life(b.life_id());
          m_bounty.set_stage(2);
          m_bounty.set_note("已触发，请亲自命中或格挡精英");
        }
        continue;
      }
      const bool expired =
          b.kind() == 3 && m_bounty.stage() == 5 && at >= m_bounty.next_ms();
      if (!a.m_reset && !expired) continue;
      const auto prefix = "{\"id\":" + std::to_string(id) +
                          ",\"life\":" + std::to_string(b.life_id());
      const auto unoccupied = [&] {
        for (Id person : nearby(a.m_home, 25.f))
          if (Range(actors.at(person).m_position, a.m_home) <= 25.f)
            return false;
        return true;
      };
      if (expired && unoccupied()) {
        if (!reserve()) continue;
        add(prefix + ",\"despawn\":1");
        b.set_hp(0);
        b.set_action(6);
        b.set_next_ms(0);
        continue;
      }
      if (a.m_reset) {
        if (!reserve()) continue;
        const bool retire = b.kind() == 3 && m_bounty.stage() >= 4;
        add(prefix + (retire ? ",\"reset\":1,\"retired\":1" : ",\"reset\":1"));
        Born(a, retire);
        if (b.kind() == 3 && (m_bounty.stage() == 2 || m_bounty.stage() == 3)) {
          m_changed = true;
          m_bounty.set_life(b.life_id());
          m_bounty.set_stage(2);
          m_bounty.set_note("精英已回巢，请重新参与");
        }
        continue;
      }
    }
    flush();
  }

  // 只读投影，不因玩家查询而结算兽群攻击。
  void project(wire::MiningReply& view) const {
    view.clear_beasts();
    for (const auto& [id,a] : m_animals) {
      auto& row = *view.add_beasts();
      row = a.m_body;
      row.clear_last_by();
      row.clear_next_ms();
    }
  }

  // 业务版本只校验本人资产。怪物与委托一直由当前现场投影。
  void projectBounty(Id id, Id at, Position position,
                     wire::MiningReply& view) const {
    const auto& b = m_bounty;
    const bool paid = b.id() && b.id() == view.hunt_id() &&
                      view.hunt_status() == 4 &&
                      view.hunt_note() == "精英已击败，赏金已到账";
    view.set_hunt_id(b.id());
    view.set_bounty(b.id() ? b.prize() : 300);
    view.set_hunt_until(0);
    view.set_hunt_ready(0);
    const bool public_elite =
        std::any_of(m_animals.begin(), m_animals.end(), [](const auto& entry) {
          return entry.second.m_body.kind() == 3 && entry.second.m_body.hp();
        });
    if (!b.id() || (b.stage() >= 4 && b.next_ms() <= at && !public_elite)) {
      view.set_hunt_status(0);
      view.set_hunt_note("弯道精英委托可接取");
    } else if (b.hunter() != id) {
      view.set_hunt_status(6);
      view.set_hunt_ready(b.next_ms());
      view.set_hunt_note("本轮已有人接取");
    } else {
      // 协议中的状态 4 会触发到账提示，未确认前保留参与状态和结算中的说明。
      view.set_hunt_status(b.stage() == 4 && !paid ? 3 : b.stage());
      view.set_hunt_until(b.deadline());
      view.set_hunt_ready(b.next_ms());
      if ((b.stage() == 2 || b.stage() == 3) && !InArea(position, 3500))
        view.set_hunt_note("已离开结算区域，请返回精英附近");
      else if (!paid)
        view.set_hunt_note(b.note());
    }
  }

  // 新委托只接收更大的登记号，已结算的同号回包不能覆盖当前进度。
  bool accept(const checkpoint::GodogsBounty& current) {
    if (current.id() <= m_bounty.id()) return false;
    m_bounty = current;
    return true;
  }

  // 首次装载或恢复时以可靠日志重放后的持久代次为准，保留同代已扣的生命。
  void install(const wire::MiningReply& out) {
    for (const auto& row : out.beasts()) {
      auto& a = m_animals[row.entity_id()];
      auto& b = a.m_body;
      if (row.life_id() < b.life_id()) continue;
      if (b.entity_id() && b.life_id() == row.life_id() && row.hp()) continue;
      a = {};
      a.m_home = Home(row.kind());
      b = row;
      if (auto it = m_saved.find(row.entity_id()); it != m_saved.end()) {
        if (row.hp() && it->second.first == row.life_id())
          b.set_hp(std::min(row.hp(), it->second.second));
        m_saved.erase(it);
      }
      b.set_x(a.m_home.m_x);
      b.set_y(a.m_home.m_y);
      b.set_z(a.m_home.m_z);
      b.set_dir_z(-1);
      b.set_phase(1);
      if (!b.hp()) b.set_action(6);
    }
  }

  // 只在接管场景首次取得完整现场恢复视图时核对，运行中禁止按轮询改写资格。
  void recover(const checkpoint::GodogsWorld& state,
               const wire::MiningReply& out) {
    install(out);
    m_bounty = state.bounty();
  }
};
}  // namespace pop::haul
