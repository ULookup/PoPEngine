// Godogs 动作表、角色属性、限时效果与被动规则。只有所属 Scene 能修改临时战斗状态。
#pragma once

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "engine/core/types.h"
#include "engine/scene/combat_space.h"
#include "engine/scene/combat_effects.h"
#include "engine/spatial/spatial_map.h"

namespace pop::haul {

// 范围技能各自占用一次独立动作，流月的两斩共用起手时钟。
inline bool AreaMove(int op) { return op == 50 || op == 51; }

// 只为能产生接触的动作采集完整战斗事实。
inline bool StrikeMove(int op) {
  return op == 30 || (op >= 40 && op <= 42) || AreaMove(op);
}

// 各时点距起手的毫秒数。范围、角度用于沿地形和遮挡筛选现场候选。
struct MoveSpec {
  int m_impact;      // 最早生效。
  int m_duration;    // 下一次动作的最早时间。
  int m_commit;      // 确定点，蓄势为最迟释放，反制和短闪为保护结束。
  int m_damage;      // 基础效果。
  int m_pressure;    // 正面承受时所需体力。
  float m_range;     // 可达距离，米。
  float m_halfArc;   // 宽弧半角，度。0 表示沿指向。
  int m_cost = 0;            // 独立技能在受理起手时消耗的体力。
  int m_second = 0;          // 同一动作内下一次接触的绝对时点，0 表示单段。
  int m_secondDamage = 0;    // 流月下压的基础伤害。
  float m_secondRange = 0;   // 下压的扇形半径，米。
  float m_secondArc = 0;     // 下压的扇形半角，度。
  float m_offset = 0;        // 裂地圆心距接触时脚底的前向偏移，米。
  float m_halfWidth = 0;     // 断水中线两侧各自的宽度，米。
};

// 按服务端装备选择规则。动作形状与转向约束来自共享表，时点、消耗和伤害来自引擎规则包。
inline std::optional<MoveSpec> MoveGeometry(int op, int kind, bool focused) {
  struct Entry {
    MoveSpec m_spec{};  // 本次接触的几何与保护参数。
    float m_focused{};  // 纵击或精瞄半角。
  };
  static const auto moves = [] {
    std::map<std::pair<int,int>, Entry> table;
    const auto* path = std::getenv("GODOGS_MOVES");
    if (!path) throw std::invalid_argument("Missing combat table");
    std::ifstream source(path);
    std::string line;
    std::getline(source,line);
    while (std::getline(source,line)) {
      if (line.empty() || line == "\r") continue;
      std::replace(line.begin(),line.end(),',',' ');
      std::istringstream row(line);
      int action, equipment, ignored;
      float ignoredRange;
      Entry e;
      auto& s = e.m_spec;
      if (!(row >> action >> equipment >> ignored >> ignored >> s.m_commit
                >> ignored >> ignored >> s.m_pressure >> ignoredRange >> s.m_halfArc >> e.m_focused))
        throw std::invalid_argument("Invalid combat row");
      if (AreaMove(action)) {
        if (!(row >> ignored >> s.m_second >> ignoredRange >> s.m_secondArc
                  >> s.m_offset >> s.m_halfWidth))
          throw std::invalid_argument("Invalid melee area row");
      }
      table.emplace(std::pair{action,equipment},e);
    }
    return table;
  }();
  const auto found = moves.find({op, kind});
  if (found == moves.end()) return std::nullopt;
  auto spec = found->second.m_spec;
  if (focused) spec.m_halfArc = found->second.m_focused;
  return spec;
}

// 动作切片相对起点的累计横向、纵向位移，单位毫米。从游戏动作资源读取。
struct SwordTravel {
  // 单个动作采样。蓄势期间使用负时间，松手后从零继续。
  struct Sample {
    int m_ms;  // 采样毫秒。
    int m_x;   // 向右的累计毫米。
    int m_z;   // 向前的累计毫米。
  };
  using Curve = std::vector<Sample>;
  using Key = std::array<int,5>;  // 装备、动作、纵击、段次、起手是否离地。
  const Curve* m_curve = nullptr;  // 只借用进程内的静态曲线，遇阻或走完即清空。
  std::size_t m_next = 1;          // 下一个尚未到达的关键点。
  int m_ms = 0;                    // 已经应用的位移时刻，毫秒。
  bool m_locked = false;           // 碰阻后仍锁定键盘，直到动作收势。

  // 每次起手先丢弃旧轨迹，再按起手姿态选取本次曲线。
  void begin(int kind, int op, bool vertical, int combo, bool airborne) {
    *this = {};
    if ((kind != 4 && kind != 5) || (op != 40 && op != 41 && !AreaMove(op))) return;
    const char* path = std::getenv("GODOGS_SWORD_TRAVEL");
    if (!path) return;
    static const auto curves = [path] {
      std::map<Key,Curve> table;
      std::ifstream source(path);
      std::string line;
      if (!std::getline(source,line)) throw std::invalid_argument("Missing sword travel table");
      while (std::getline(source,line)) {
        if (line.empty() || line == "\r") continue;
        std::replace(line.begin(),line.end(),',',' ');
        std::istringstream row(line);
        Key key{};
        Sample s{};
        if (!(row >> key[0] >> key[1] >> key[2] >> key[3] >> key[4]
                  >> s.m_ms >> s.m_x >> s.m_z))
          throw std::invalid_argument("Invalid sword travel row");
        auto& curve = table[key];
        if (!curve.empty() && s.m_ms <= curve.back().m_ms)
          throw std::invalid_argument("Sword travel times must increase");
        curve.push_back(s);
      }
      return table;
    }();
    m_locked = true;
    const auto it = curves.find({kind,op,vertical,combo,airborne});
    if (it == curves.end() || it->second.size() < 2) return;
    m_curve = &it->second;
    m_ms = m_curve->front().m_ms;
  }

  // 按折线依次走完本步跨过的关键点，避免跨帧直接切过拐角。
  void advance(int ms, const auto& move) {
    while (m_curve && ms > m_ms) {
      const auto& a = (*m_curve)[m_next-1];
      const auto& b = (*m_curve)[m_next];
      const int end = std::min(ms, b.m_ms);
      const float scale = .001f * (end - m_ms) / (b.m_ms - a.m_ms);
      m_ms = end;
      if (!move((b.m_x - a.m_x) * scale, (b.m_z - a.m_z) * scale) ||
          (end == b.m_ms && ++m_next == m_curve->size()))
        m_curve = nullptr;
    }
  }
};

// Scene 持有体力，装备和熟练度来自 Player 已安装的结果。生命和熟练度增长仍由原事务决定。
struct CombatAttributes {
  float m_stamina = 100.f;  // 疾跑、重击、短闪和防御共用体力。
  int m_armorKind = 0;      // 防具栏的当前装备类别，0 表示空槽。
  int m_mastery = 0;        // 当前手持大类的熟练度，0 到 100。
};

// 只在既有裁定点触发，协议请求、查询和回执重放均不直接触发被动。
enum class CombatTrigger {
  AfterGuard,    // 接触已扣除格挡吸收量，尚未提交伤害。
  BeforeCommit,  // 动作确定前，按本步输入裁定最大转向。
  OnShot,        // 本次射击实际释放，计算准星回稳时长。
};

// 每段、每个目标独享本次结果，不把临时修正累加回角色基础属性。
struct CombatModifiers {
  int m_damage = 0;          // 格挡后的实际伤害，按原规则四舍五入。
  float m_turnLimit = 18.f;  // 默认允许转向角度。
  int m_recoveryMs = 500;    // 默认回稳时间，毫秒。
};

// 同一触发中的被动按固定顺序执行。防具占槽 0，当前武器大类的熟练度占槽 1。
inline CombatModifiers ApplyPassives(CombatTrigger trigger, const CombatAttributes& attributes,
                                     int damage = 0) {
  using Event = PassiveEvent<CombatTrigger, CombatAttributes, CombatModifiers>;
  static constexpr std::array<Event::Rule, 3> RULES{{
      {CombatTrigger::AfterGuard, 0, [](const CombatAttributes& a, CombatModifiers& out) {
         const int scale = a.m_armorKind == 12 ? 80 : a.m_armorKind == 11 ? 90 : 100;
         out.m_damage = (out.m_damage * scale + 50) / 100;
       }},
      {CombatTrigger::BeforeCommit, 1, [](const CombatAttributes& a, CombatModifiers& out) {
         out.m_turnLimit += 5.f * std::sqrt(a.m_mastery * .01f);
       }},
      {CombatTrigger::OnShot, 1, [](const CombatAttributes& a, CombatModifiers& out) {
         out.m_recoveryMs -= static_cast<int>(65.f * std::sqrt(.01f * a.m_mastery));
       }},
  }};
  Event event(trigger, CombatModifiers{.m_damage = damage});
  return event.dispatch(attributes, RULES);
}

// 当前四类状态均使用单层覆盖，类型仅在游戏侧定义。
enum class CombatBuff {
  Dodge,    // 短闪的免伤窗口。
  Counter,  // 迎击方向判定窗口。
  Stagger,  // 禁用移动和新动作。
  Stable,   // 连续失衡保护。
  Count,    // 槽位数量。
};

// 不包含生命、资产或装备归属，只读使用 Player 最近一次已安装的实例。
struct CombatState {
  SkillExecution m_skill;          // 由 CombatSpace 准备并冻结的动作与分段原单。
  CombatAttributes m_attributes{};  // 本生命的临时战斗属性和已安装的装备属性。
  MoveSpec m_move{};              // 本次动作的不可变参数。
  SwordTravel m_sword{};         // 由本次起手选取，落地或切换目标不换曲线。
  TimePoint m_begin{};            // 动作起手。
  BuffSet<CombatBuff, TimePoint> m_buffs;  // 在本生命内由场景分片独占。
  TimePoint m_nextCounter{};      // 反制起手频率不因成功、取消或重试而刷新。
  TimePoint m_restoreAt{};        // 停止消耗后的回复时点。
  TimePoint m_lastLight{};        // 上一段轻击的结束时点。
  TimePoint m_lastShot{};         // 准星回稳起点。
  TimePoint m_lastSprint{};       // 最近疾跑步，允许先松开疾跑再发滑步。
  Position m_pullStart{};         // 牵引起点取服务器脚底坐标。
  Position m_pullEnd{};           // 牵引终点取服务器锚点。
  Position m_areaStart{};         // 断水的后端取实际起步点，遇阻不补足整条位移。
  Id m_equipped = 0;              // 最近确认的手持实例。
  int m_loaded = 0;               // 随实例的可用量。
  int m_capacity = 0;             // 此实例上限。
  int m_spare = 0;                // 本人随身备用。
  int m_medicine = 0;             // 本人已持有的恢复品。
  int m_previousKind = 0;         // 允许接续的轻击大类。
  int m_previousCombo = 0;        // 上一段编号。
  int m_forwardSteps = 0;         // 各位移动作剩余的场景步数。
  int m_airStrikes = 0;           // 同一次离地最多接两段普攻。
  int m_amplitude = 0;            // 连续使用后回稳前的偏差。
  bool m_spent = false;           // 蓄势达到最早释放时点只扣一次。
  bool m_winded = false;          // 耗尽时先回复到最低起跑量。
  bool m_focused = false;         // 最近一个输入的精瞄姿态。
  bool m_moving = false;          // 最近一步是否移动。
  float m_originYaw = 0;          // 初始指向，限制确定前的转向。
  float m_viewYaw = 0;            // 开始动作时的观察方向。

  // 资源不会为负。体力耗尽后暂时不可再次疾跑。
  void spend(float value, TimePoint now) {
    auto& stamina = m_attributes.m_stamina;
    stamina = ChangeAttribute(stamina, -value, 100.f);
    m_restoreAt = now + Milliseconds(1000);
    if (stamina < 1) m_winded = true;
  }

  // 每个允许恢复的场景步回复一点，达到起跑线后解除力竭。
  void recover() {
    auto& stamina = m_attributes.m_stamina;
    stamina = ChangeAttribute(stamina, 1.f, 100.f);
    if (stamina >= 15.f) m_winded = false;
  }

  // 保护随动作结束，不清除独立的失衡和连续失衡保护。
  void clearProtection() {
    m_buffs.remove(CombatBuff::Dodge);
    m_buffs.remove(CombatBuff::Counter);
  }

  // 仅首次受理起手时冻结保护区间。滑步、牵引和同号重发不增加免伤时间。
  void beginProtection(int op, int combo, BuffSource source) {
    clearProtection();
    const auto begin = m_begin + Milliseconds(m_move.m_impact);
    const auto end = m_begin + Milliseconds(m_move.m_commit);
    if (op == 31) m_buffs.apply(CombatBuff::Counter, begin, end, source);
    if (op == 43 && combo == 0) m_buffs.apply(CombatBuff::Dodge, begin, end, source);
  }

  // 失衡的收势时点独立于后续的保护窗口。
  TimePoint staggerEnd() const { return m_buffs.get(CombatBuff::Stagger).m_window.m_end; }

  // 普通受击与破防受连续保护限制。迎击被打断或整招被反制时允许覆盖原状态。
  bool stagger(TimePoint now, int duration_ms, int stable_ms, bool force, BuffSource source) {
    if (!force && m_buffs.active(CombatBuff::Stable, now)) return false;
    m_buffs.apply(CombatBuff::Stagger, now, now + Milliseconds(duration_ms), source);
    m_buffs.apply(CombatBuff::Stable, now, now + Milliseconds(stable_ms), source);
    return true;
  }

  // 从同一份表推导动作占用的模拟步数。
  int motionSteps() const {
    const auto step = static_cast<int>(TICK_STEP.count());
    return std::max(1, (m_move.m_duration + step - 1) / step);
  }

  // 到达最早释放时刻先扣体，后续松手、取消均不能重复消费。
  void payCharge(TimePoint now) {
    if (!m_spent && now >= m_begin + Milliseconds(m_move.m_impact)) {
      spend(m_move.m_cost, now);
      m_spent = true;
    }
  }
};

// 当前角色自己的倒计时。所有对外数值下限为零。
inline int Remaining(TimePoint end, TimePoint now) {
  return std::max<int>(0, std::chrono::duration_cast<Milliseconds>(end - now).count());
}

// 需要由场景自动处置接触或资源生效的动作。
inline bool TimedCombat(int op) {
  return StrikeMove(op) || op == 44 || op == 45;
}

}  // namespace pop::haul
