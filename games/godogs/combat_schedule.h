// 日志后台按 Scene 发布次序登记依赖。仅在交付器的调度锁内操作待提交队列。
#pragma once

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "combat_batch.pb.h"
#include "godogs/combat_delivery.h"

namespace pop::journal {

// 对应 Platform 收件过程的三种影响范围。一次裁定始终只有一个提交任务。
enum class Access {
  Characters,  // 能从裁定列全的角色、怪物和合同。
  Space,       // 兼容旧日志，参与者由数据库补齐。
  World,       // 格式无效，无法确定影响范围。
};

// 角色与成长分开排序。数字与 godogs_combat_subject 的 kind 对应。
enum class Subject : int {
  Character = 1,  // 生命和资产，跨场交接仍使用原角色号。
  Creature = 2,   // 怪物实体，重生前后仍按同一个对象保序。
  Contract = 3,   // 同一份合同的名额与预存。
  Bounty = 4,     // 单张公开委托。
  Practice = 5,   // 独立成长，以最高分合并。
};

// 同一裁定在 Worker 和 Platform 使用相同的角色、物品及目标依赖。
struct Impact {
  SpaceId m_space = 0;             // 裁定来源场景。
  bool m_growth = false;           // 仅独立熟练度使用成长投递线路。
  Access m_scope = Access::World;  // 未知格式默认阻挡跨场交错。
  std::set<std::pair<Subject, Id>> m_keys;  // 全部冲突对象，按种类和编号去重。

  // 业务按角色等待已声明的依赖。旧日志交给 Platform 时补读其真实参与者。
  bool affects(CombatScope scope) const {
    if (m_growth && scope.m_criticalOnly) return false;
    const bool here = !scope.m_space || scope.m_space == m_space;
    if (m_scope == Access::World) return true;
    if (!scope.m_character) return here;
    return (here && m_scope == Access::Space) ||
           m_keys.contains({Subject::Character, scope.m_character}) ||
           (!scope.m_criticalOnly &&
            m_keys.contains({Subject::Practice, scope.m_character}));
  }
};

// 仅由记录线程解读 Scene 生成的 JSON。坐标观察者没有资产依赖。
inline Impact MemberImpact(
    const Decision& event,
    std::vector<std::pair<Subject, Id>>* contacts = nullptr) {
  Impact impact;
  impact.m_space = event.space();
  try {
    const int op = event.intent().op();
    impact.m_growth = op == -3;
    const auto facts = YAML::Load(event.facts());
    const auto practice = facts["practice"];
    if (!practice.IsSequence()) return impact;
    for (const auto& item : practice)
      impact.m_keys.emplace(Subject::Practice, item["id"].as<Id>());

    if (op != -3) {
      const auto hunt = facts["hunt"];
      if (!hunt.IsSequence()) return impact;
      const bool scene = facts["world"].as<int>(0) == 1;
      bool legacy = false;
      if (op == -2) {
        for (const auto& item : hunt) {
          impact.m_keys.emplace(Subject::Creature, item["id"].as<Id>());
          if (const auto victim = item["victim"])
            impact.m_keys.emplace(Subject::Character, victim.as<Id>());
        }
        legacy = !scene;
      } else {
        if (op != 30 && !(scene && op >= 37 && op <= 39) && op != 40 &&
            op != 41 && op != 42 && op != 44 && op != 45 && op != 50 &&
            op != 51)
          return impact;
        impact.m_keys.emplace(Subject::Character, event.character());
        const auto hits = facts["hits"];
        if (!hits.IsSequence() || hunt.size()) return impact;
        // 多人争同一生命时，非致死贡献也关联本批结算，但不会让普通受击者
        // 额外占用资产锁。闪避、反制和没有出手损失的旁观者不在其中。
        if (contacts && facts["receipt"]) {
          for (const auto& hit : facts["receipt"]["hits"]) {
            if (hit["damage"].as<int>(0) <= 0 &&
                hit["pressure"].as<int>(0) <= 0)
              continue;
            const auto id = hit["victim_id"].as<Id>();
            contacts->emplace_back(id >= 900000000 ? Subject::Creature
                                                    : Subject::Character,
                                   id);
          }
        }
        for (const auto& item : hits) {
          const auto victim = item["victim"].as<Id>();
          const auto kind = item["kind"].as<int>();
          impact.m_keys.emplace(kind ? Subject::Creature : Subject::Character,
                                victim);
          // 仅旧式死亡和委托缺少参与者，普通怪死亡不涉及任何额外角色。
          if (!scene && (!kind || kind == 3)) legacy = true;
        }
      }
      if (const auto seats = facts["escort"]) {
        if (!seats.IsSequence()) return impact;
        for (const auto& seat : seats) {
          impact.m_keys.emplace(Subject::Contract, seat["id"].as<Id>());
          impact.m_keys.emplace(Subject::Character, seat["boss"].as<Id>());
          if (const Id guard = seat["guard"].as<Id>(0))
            impact.m_keys.emplace(Subject::Character, guard);
        }
      }
      if (const auto bounty = facts["bounty"]) {
        impact.m_keys.emplace(Subject::Bounty, bounty["id"].as<Id>());
        impact.m_keys.emplace(Subject::Character, bounty["hunter"].as<Id>());
      }
      if (legacy) impact.m_scope = Access::Space;
    }
    if (impact.m_keys.empty()) return impact;
    for (const auto& [kind, id] : impact.m_keys)
      if (!id)
        return Impact{
            .m_space = event.space(), .m_growth = op == -3, .m_keys = {}};
    if (impact.m_scope != Access::Space) impact.m_scope = Access::Characters;
  } catch (const YAML::Exception&) {
    // 格式不完整时拒绝接收，不以部分依赖表执行资产操作。
    impact.m_scope = Access::World;
  }
  return impact;
}

// 恢复和收件重新从决定本身提取依赖。禁止嵌套、跨场、跨代或夹带成长。
inline Impact ReadImpact(const Decision& event) {
  auto impact = MemberImpact(event);
  if (event.peers().empty()) return impact;
  for (const auto& peer : event.peers()) {
    const auto part = MemberImpact(peer);
    if (impact.m_scope != Access::Characters ||
        part.m_scope != Access::Characters || part.m_growth ||
        impact.m_growth || peer.space() != event.space() ||
        peer.epoch() != event.epoch() || peer.peers_size() ||
        !peer.accepted() || !peer.intent().request_id()) {
      impact.m_scope = Access::World;
      return impact;
    }
    impact.m_keys.insert(part.m_keys.begin(), part.m_keys.end());
  }
  return impact;
}

// 写线程按相同生命、怪物、合同和委托的传递关系拆分同刻决定。
// 不在场景线程解析 JSON。每组首个成员作为稳定标识，其余成员保留场景顺序。
inline void SplitDecisions(const Decision& event, Batch& batch,
                           std::vector<Impact>& effects) {
  const auto count = static_cast<std::size_t>(event.peers_size()) + 1;
  if (count == 1) {
    *batch.add_rows() = event;
    effects.push_back(MemberImpact(event));
    return;
  }
  const auto member = [&](std::size_t i) -> const Decision& {
    return i ? event.peers(static_cast<int>(i - 1)) : event;
  };
  std::vector<Impact> parts;
  std::vector<std::size_t> roots(count);
  std::map<std::pair<Subject, Id>, std::size_t> seen;
  const auto root = [&](std::size_t i) {
    while (roots[i] != i) {
      roots[i] = roots[roots[i]];
      i = roots[i];
    }
    return i;
  };
  for (std::size_t i = 0; i < count; ++i) {
    roots[i] = i;
    std::vector<std::pair<Subject, Id>> contacts;
    parts.push_back(MemberImpact(member(i), &contacts));
    if (parts.back().m_scope != Access::Characters) {
      // 无法确定影响范围时保留完整原文，由收件端拒绝执行。
      *batch.add_rows() = event;
      effects.push_back(ReadImpact(event));
      return;
    }
    contacts.insert(contacts.end(), parts.back().m_keys.begin(),
                    parts.back().m_keys.end());
    for (const auto& key : contacts) {
      if (key.first == Subject::Practice) continue;
      const auto [it, added] = seen.emplace(key, i);
      if (!added) {
        const auto left = root(it->second);
        const auto right = root(i);
        roots[std::max(left, right)] = std::min(left, right);
      }
    }
  }
  std::vector<int> group(count);
  for (std::size_t i = 0; i < count; ++i) {
    const auto first = root(i);
    if (first == i) {
      group[i] = batch.rows_size();
      auto* row = batch.add_rows();
      *row = member(i);
      row->clear_peers();
      effects.push_back(std::move(parts[i]));
    } else {
      *batch.mutable_rows(group[first])->add_peers() = member(i);
      effects[group[first]].m_keys.merge(parts[i].m_keys);
    }
  }
}

// 登记时即保留所有相关角色的位置，等待或重试的多人事件也不能被后单越过。
class CombatSchedule {
 public:
  // 单写线程从小到大登记。每个角色只需等待自己的最后一笔未决事务。
  void add(Id seq, Impact impact) {
    auto& task = m_active[seq];
    task.m_impact = std::move(impact);
    const auto& effect = task.m_impact;
    const auto space = effect.m_space;
    const auto link = [&](Id prior) {
      if (!prior) return;
      auto& next = m_active.at(prior).m_next;
      if (!next.empty() && next.back() == seq) return;
      next.push_back(seq);
      ++task.m_waiting;
    };
    if (effect.m_scope == Access::World) {
      // 上一个全局事件已覆盖更早的所有事务。
      for (auto it = m_active.lower_bound(m_world); it->first < seq; ++it)
        link(it->first);
      m_world = seq;
    } else {
      link(m_world);
      auto& barrier = m_spaces[space];
      if (effect.m_scope == Access::Space) {
        auto it = m_active.lower_bound(std::max(barrier, m_world));
        for (; it->first < seq; ++it)
          if (it->second.m_impact.m_space == space) link(it->first);
        barrier = seq;
      } else {
        link(barrier);
      }
      // 成长按最高分幂等更新。仍纳入离场等待，但不串联成长和关键事实。
      for (const auto& key : effect.m_keys)
        if (key.first != Subject::Practice)
          link(std::exchange(m_roles[key], seq));
    }
    if (!task.m_waiting) m_ready[effect.m_growth].emplace(Clock::now(), seq);
  }

  // 无工作时等待入队通知。到达重试时间时，即便没有新发布也应再次提交。
  TimePoint next(bool growth) const {
    const auto& queue = m_ready[growth];
    return queue.empty() ? TimePoint::max() : queue.begin()->first;
  }

  // 一个任务出队后只能由取得它的提交线程重排或完成。
  Id take(bool growth) {
    if (next(growth) > Clock::now()) return 0;
    auto& queue = m_ready[growth];
    const auto first = queue.begin();
    const Id seq = first->second;
    queue.erase(first);
    return seq;
  }

  // 结果未知时保留依赖，稍后以原号重试。返回是否首次报告该事件的失败。
  bool retry(Id seq) {
    auto& task = m_active.at(seq);
    m_ready[task.m_impact.m_growth].emplace(Clock::now() + Milliseconds(100),
                                            seq);
    return !std::exchange(task.m_reported, true);
  }

  // 仅平台明确确认后解除后续依赖。无后续使用者的索引随任务一起释放。
  void complete(Id seq) {
    const auto& task = m_active.at(seq);
    const auto& effect = task.m_impact;
    release(task.m_next);
    if (m_world == seq) m_world = 0;
    if (effect.m_scope != Access::World) {
      for (const auto& key : effect.m_keys)
        if (key.first != Subject::Practice && m_roles.at(key) == seq)
          m_roles.erase(key);
      auto it = m_spaces.find(effect.m_space);
      if (it != m_spaces.end() && (!it->second || it->second == seq))
        m_spaces.erase(it);
    }
    m_active.erase(seq);
  }

  // 拒收时通知当前等待者。只影响该原单涉及的角色或场景。
  bool affects(Id seq, CombatScope scope) const {
    return m_active.at(seq).m_impact.affects(scope);
  }

  // 只等待截取时已有的依赖。后发布的同角色事件也不能延长本次等待。
  bool pending(Id target, CombatScope scope) const {
    for (const auto& [seq, task] : m_active) {
      if (seq > target) break;
      if (task.m_impact.affects(scope)) return true;
    }
    return false;
  }

 private:
  // 已登记且未确认的单笔事务。任务总数由环形日志预算限制。
  struct Task {
    Impact m_impact;            // 受影响的角色和场景。
    std::vector<Id> m_next;     // 依赖本次提交的后续事务。
    std::size_t m_waiting = 0;  // 仍待确认的前置事务数。
    bool m_reported = false;    // 是否已输出首次失败原因。
  };

  // 前置记录已由 Platform 接收后，只放行最后一个依赖已完成的任务。
  void release(const std::vector<Id>& successors) {
    for (Id next : successors) {
      auto& task = m_active.at(next);
      if (!--task.m_waiting)
        m_ready[task.m_impact.m_growth].emplace(Clock::now(), next);
    }
  }

  std::map<Id, Task> m_active;               // 等待、在途和待重试事务。
  std::map<std::pair<Subject, Id>, Id> m_roles;  // 每个对象最后一笔未决记录。
  std::map<SpaceId, Id> m_spaces;            // 各场景最后一笔独占事务。
  Id m_world = 0;                            // 最后一笔全局独占事务。
  // 成长独占一路，积压不会占用关键记录的提交线程。
  std::array<std::set<std::pair<TimePoint, Id>>, 2> m_ready;
};

}  // namespace pop::journal
