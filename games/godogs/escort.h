// 主场景在乘员位姿发布后逐名额推进护送，攻击与合同投影共用同一份成员索引。
#pragma once

#include <algorithm>
#include <cmath>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "engine/core/types.h"
#include "realtime.pb.h"
#include "space_checkpoint.pb.h"

namespace pop::haul {

// 本步已预留可靠日志的名额变更。原因只来自预定义的履约结果。
class EscortChanges {
 public:
  // 每条变化同时保留受影响的角色，交给后台按人物冲突保序。
  void add(const checkpoint::GodogsEscort& s, const char* cause) {
    if (!m_rows.empty()) m_rows += ",";
    m_rows += "{\"id\":" + std::to_string(s.id()) +
              ",\"seat\":" + std::to_string(s.seat()) +
              ",\"boss\":" + std::to_string(s.boss()) +
              ",\"guard\":" + std::to_string(s.guard()) +
              ",\"stage\":" + std::to_string(s.stage()) +
              ",\"deadline\":" + std::to_string(s.deadline()) +
              ",\"paused\":" + std::to_string(s.paused()) +
              ",\"grace\":" + std::to_string(s.grace()) +
              ",\"stable\":" + std::to_string(s.stable()) +
              ",\"deferred\":" + std::to_string(s.deferred()) +
              ",\"eligible\":" + std::to_string(s.eligible()) +
              ",\"reason\":\"" + cause + "\"}";
  }

  // 无变更时不向投递队列申请额外名额。
  bool empty() const { return m_rows.empty(); }

  // 同次伤害影响多个合同时，共用原攻击或世界事件的事务。
  std::string facts() const { return ",\"escort\":[" + m_rows + "]"; }

 private:
  std::string m_rows;  // 本批已裁定的名额。
};

// 本场活跃合同。预存和玩家余额由平台核验，履约时序只看场景内成员和位姿。
class Escort {
  using Seat = checkpoint::GodogsEscort;
  using Trip = std::map<int, Seat>;

  // 护送规则使用厘米制，距离及坐标取整沿用合同口径。
  struct Member {
    int m_x = 0;            // 横向厘米。
    int m_z = 0;            // 纵向厘米。
    bool m_online = false;  // 失联和重连保护期均暂停。
    bool m_left = false;    // 已离场或断线到期。
    Id m_pvp = 0;           // 最近交锋截止，Unix 毫秒。

    // 终点和集合点使用未取整的直线距离。
    bool within(int x, int z, int radius) const {
      return std::hypot(m_x - x, m_z - z) <= radius;
    }
  };

  // 只按合同给定的成员号取数，无关玩家不参与。
  static Member Locate(Id id, const auto& actors, const auto& jobs, Id at) {
    const auto it = actors.find(id);
    if (it == actors.end()) return {.m_left = true};
    const auto& foot = it->second.m_foot;
    const auto& p = it->second.m_position;
    const auto job = jobs.find(id);
    return {.m_x = static_cast<int>(std::lround(p.m_x * 100)),
            .m_z = static_cast<int>(std::lround(p.m_z * 100)),
            .m_online = !foot.m_control,
            .m_left = foot.m_control == 4 ||
                      (foot.m_deadline > 0 && Id(foot.m_deadline) <= at),
            .m_pvp = job == jobs.end() ? 0 : job->second.m_pvp};
  }

  // 终态从活动索引中移除，后台按原名额发放或解冻预存。
  static const char* Finish(Seat& s, bool pay, const char* cause) {
    s.set_stage(pay && s.guard() ? 6 : 7);
    return cause;
  }

  // 时间只推进至当前现场采样。一次失联只暂停相关名额。
  static const char* Advance(Seat& s, Member boss, Member guard, Id at) {
    const Id stamp = std::max(at, s.last_ms());
    Id elapsed = stamp - s.last_ms();
    s.set_last_ms(stamp);
    const bool offline = !boss.m_online || (s.guard() && !guard.m_online);
    if (offline || s.paused()) {
      s.set_deadline(s.deadline() + elapsed);
      elapsed = 0;
      s.set_paused(offline);
      if (offline) return "";
    }
    if (s.stage() <= 2) {
      if (at >= s.deadline()) return Finish(s, false, "集合逾期，退还预存");
      return "";
    }
    const int distance = static_cast<int>(
        std::lround(std::hypot(boss.m_x - guard.m_x, boss.m_z - guard.m_z)));
    if (s.stage() == 4) {
      // 严格按本步到达时刻裁定，后台付款排队不会继续扣除宽限。
      if (elapsed >= Id(s.grace()))
        return Finish(s, false, "追赶超时，退还预存");
      s.set_grace(s.grace() - static_cast<int>(elapsed));
      if (distance <= s.near_cm()) {
        s.set_stage(3);
        s.set_stable(0);
      }
    } else if (distance > s.far_cm()) {
      s.set_stage(4);
      s.set_stable(0);
    } else if (distance <= s.near_cm()) {
      s.set_stable(
          static_cast<int>(std::min<Id>(s.restore_ms(), s.stable() + elapsed)));
      if (s.stable() == s.restore_ms()) s.set_grace(s.grace_ms());
    } else {
      s.set_stable(0);
    }
    if (s.stage() == 3 && boss.within(s.goal_x(), s.goal_z(), s.circle_cm()))
      return Finish(s, true, "随雇主抵达，支付报酬");
    if (at >= s.deadline())
      return Finish(
          s, s.stage() == 3,
          s.stage() == 3 ? "履约到期，支付报酬" : "到期未归队，退还预存");
    if (s.deferred() && guard.m_pvp <= at)
      return Finish(
          s, s.eligible(),
          s.eligible() ? "脱战后解约，支付报酬" : "脱战后解约，退还预存");
    return s.deferred() ? "交锋中，脱战后解除" : "";
  }

  // 解除后的移除只影响该名额。最后一名护卫结束后再清雇主索引。
  void compact(Trip& trip, Id boss) {
    for (auto it = trip.begin(); it != trip.end();) {
      if (it->second.stage() < 6) {
        ++it;
      } else {
        m_members.erase(it->second.guard());
        it = trip.erase(it);
      }
    }
    if (trip.empty()) m_members.erase(boss);
  }

 public:
  // 同一玩家最多持有一份有效合同，招募期不产生战斗关系。
  Id contract(Id id) const {
    const auto it = m_members.find(id);
    return it == m_members.end() ? 0 : it->second;
  }

  // 激活时只复核活动席位中的实际成员，不从观察列表推断谁已经离场。
  void visitMembers(const auto& visit) const {
    for (const auto& [person, id] : m_members) visit(person, id);
  }

  // 随行、追赶及断线暂停时保留免伤，名额终结即刻解除。
  Id team(Id id) const {
    const auto cid = contract(id);
    if (!cid) return 0;
    return m_trips.at(cid).begin()->second.stage() >= 3 ? cid : 0;
  }

  // 本人与目标是否处于同一份已出发的护送合同。
  bool allied(Id first, Id second) const {
    const Id cid = team(first);
    return cid && cid == contract(second);
  }

  // 仅允许认领已经在主场发布且尚在招募的名额。实际占位仍须由登记原单确认。
  bool recruiting(Id target, Id at) const {
    const auto trip = m_trips.find(target);
    return trip != m_trips.end() &&
           std::any_of(
               trip->second.begin(), trip->second.end(), [&](const auto& item) {
                 const auto& seat = item.second;
                 return !seat.stage() && !seat.paused() && seat.deadline() > at;
               });
  }

  // 首次恢复全部活动名额。此后仅接受预存成功的新合同及实际占用的空位。
  bool install(const checkpoint::GodogsWorld& state, int op = 0, Id actor = 0,
               Id target = 0) {
    if (op && contract(actor)) return false;
    bool installed = false;
    for (const auto& s : state.escort()) {
      if (op == 35 && (s.boss() != actor || s.stage() != 0)) continue;
      if (op == 36 &&
          (s.id() != target || s.guard() != actor || s.stage() != 1))
        continue;
      if (!s.id() || !s.boss() || s.seat() < 1 || s.stage() < 0 ||
          s.stage() > 4 || !s.deadline() || (s.stage() && !s.guard()) ||
          s.grace() < 0 || s.restore_ms() < 0 || s.near_cm() > s.far_cm())
        throw std::invalid_argument("invalid escort state");
      if (op == 36 && !m_trips.contains(s.id())) continue;
      auto& trip = m_trips[s.id()];
      const auto prior = trip.find(s.seat());
      if (op == 36) {
        // 登记期间可能已出发、退款或暂停。只能占用仍在招募的同一席位，
        // 不以登记时的旧视图回拨雇主失联期间的集合计时。
        if (prior == trip.end() || prior->second.stage() ||
            prior->second.boss() != s.boss())
          continue;
        auto& seat = prior->second;
        seat.set_guard(s.guard());
        seat.set_stage(1);
        seat.set_last_ms(std::max(seat.last_ms(), s.last_ms()));
      } else {
        if (prior != trip.end()) continue;
        trip[s.seat()] = s;
      }
      m_members[s.boss()] = s.id();
      if (s.guard()) m_members[s.guard()] = s.id();
      installed = true;
    }
    return installed;
  }

  // 恢复后优先采纳重放完成的合同集合，仅保留同一次活动中更新的连续计时。
  void recover(checkpoint::GodogsWorld& state) {
    for (auto& s : *state.mutable_escort()) {
      const auto trip = m_trips.find(s.id());
      if (trip == m_trips.end()) continue;
      const auto slot = trip->second.find(s.seat());
      if (slot == trip->second.end()) continue;
      const auto& old = slot->second;
      if (old.last_ms() > s.last_ms() && old.guard() == s.guard() &&
          old.stage() == s.stage() && old.deferred() == s.deferred() &&
          old.paused() == s.paused())
        s = old;
    }
    m_members.clear();
    m_trips.clear();
    install(state);
  }

  // 随场景保存每个名额的剩余宽限、暂停、延期解约和位置采样时刻。
  void save(checkpoint::GodogsWorld& state) const {
    for (const auto& [id, trip] : m_trips)
      for (const auto& [index, s] : trip) *state.add_escort() = s;
  }

  // 无状态切换的计时只进内存和检查点。每份合同在首次关键切换前独立预留，
  // 同一雇主下的名额一起提交，不拉入同帧的其他合同或兽群。
  void step(const auto& actors, const auto& jobs, Id at, const auto& reserve,
            const auto& submit) {
    for (auto it = m_trips.begin(); it != m_trips.end();) {
      EscortChanges changes;
      auto& trip = it->second;
      const auto boss = trip.begin()->second.boss();
      const auto employer = Locate(boss, actors, jobs, at);
      for (auto& [index, s] : trip) {
        auto next = s;
        const auto cause =
            Advance(next, employer, Locate(s.guard(), actors, jobs, at), at);
        if (s.stage() != next.stage() || s.paused() != next.paused() ||
            (s.grace() < s.grace_ms() && next.grace() == s.grace_ms())) {
          if (changes.empty() && !reserve()) continue;
          changes.add(next, cause);
        }
        s = std::move(next);
      }
      compact(trip, boss);
      if (trip.empty())
        it = m_trips.erase(it);
      else
        ++it;
      if (!changes.empty()) submit(changes);
    }
  }

  // 死亡、退出、失联到期和护卫夺车分别按名额裁定，使用已预留的本次事件。
  void end(Id person, int outcome, Id former_owner, const auto& actors,
           const auto& jobs, Id at, EscortChanges& changes) {
    const auto cid = contract(person);
    if (!cid) return;
    auto& trip = m_trips.at(cid);
    const Id boss = trip.begin()->second.boss();
    for (auto& [index, s] : trip) {
      if (person != boss && person != s.guard()) continue;
      if (outcome == 4 &&
          (person != s.guard() || former_owner != boss || s.stage() < 3))
        continue;
      const bool pay = outcome <= 2 && person == boss && s.stage() == 3 &&
                       !Locate(s.guard(), actors, jobs, at).m_left;
      const char* cause;
      if (outcome == 4)
        cause = "护卫夺取雇主车辆，退还预存";
      else if (outcome == 3)
        cause = person == boss ? "雇主死亡，退还预存" : "护卫死亡，退还预存";
      else if (person != boss)
        cause = outcome == 2 ? "护卫断线到期，退还预存" : "护卫离场，退还预存";
      else if (pay)
        cause = outcome == 2 ? "雇主断线到期，支付报酬" : "雇主离场，支付报酬";
      else
        cause = "雇主离场，退还未履约名额";
      changes.add(s, Finish(s, pay, cause));
    }
    compact(trip, boss);
    if (trip.empty()) m_trips.erase(cid);
  }

  // 就绪、出发、解约在本场完成。申请与预存必须先取得资产端的有效登记。
  int command(Id actor, const wire::MiningRequest& req, const auto& actors,
              const auto& jobs, Id at, EscortChanges& changes,
              wire::MiningReply& result) {
    const Id cid = req.contract_id();
    if (!cid || cid != contract(actor)) {
      result.set_reason("合同已结束或已变化，请刷新");
      return 0;
    }
    auto& trip = m_trips.at(cid);
    const Id boss = trip.begin()->second.boss();
    const auto at_start = [&](Id id, const Seat& s) {
      const auto person = Locate(id, actors, jobs, at);
      return person.m_online &&
             person.within(s.start_x(), s.start_z(), s.circle_cm());
    };
    int affected = 0;
    if (req.op() == 37) {
      for (auto& [index, s] : trip) {
        if (s.guard() != actor || s.stage() != 1 || s.paused() ||
            at >= s.deadline())
          continue;
        if (!at_start(actor, s)) {
          result.set_reason("请先到集合点 10 米内");
          return 0;
        }
        s.set_stage(2);
        changes.add(s, "");
        return 1;
      }
      result.set_reason("没有可就绪的名额");
      return 0;
    }
    if (req.op() == 38) {
      if (actor != boss || !at_start(actor, trip.begin()->second)) {
        result.set_reason("须由雇主在集合点确认出发");
        return 0;
      }
      for (auto& [index, s] : trip) {
        if (s.stage() != 2 || at >= s.deadline() || !at_start(s.guard(), s))
          continue;
        ++affected;
        s.set_stage(3);
        s.set_paused(0);
        s.set_last_ms(at);
        s.set_deadline(at + s.term_ms());
        changes.add(s, "");
      }
      if (!affected) {
        result.set_reason("请等待至少一名已就绪护卫到达集合点");
        return 0;
      }
      for (auto& [index, s] : trip) {
        if (s.stage() < 3)
          changes.add(s, Finish(s, false, "出发时未随行，退还预存"));
      }
    } else if (req.op() == 39) {
      for (auto& [index, s] : trip) {
        if (actor != s.guard() &&
            (actor != boss ||
             (req.target_owner() && req.target_owner() != s.guard())))
          continue;
        ++affected;
        if (actor == boss && s.stage() >= 3 &&
            Locate(s.guard(), actors, jobs, at).m_pvp > at) {
          if (!s.deferred()) s.set_eligible(s.stage() == 3);
          s.set_deferred(1);
          changes.add(s, "交锋中，脱战后解除");
        } else {
          const bool pay = actor == boss && s.stage() == 3;
          const char* cause = actor != boss ? "护卫主动退出，退还预存"
                              : pay         ? "雇主解约，支付报酬"
                                            : "雇主解约，退还预存";
          changes.add(s, Finish(s, pay, cause));
        }
      }
      if (!affected) result.set_reason("没有可解除的名额");
    }
    compact(trip, boss);
    if (trip.empty()) m_trips.erase(cid);
    return affected;
  }

  // 仅本人合同公开精确成员位置，其他招募保持十米取整和原来的 24 条上限。
  void project(Id actor, const auto& actors, const auto& jobs, Id at,
               wire::MiningReply& view) const {
    view.clear_contracts();
    const Id mine = contract(actor);
    const auto append = [&](Id cid, const Trip& trip) {
      const auto& first = trip.begin()->second;
      const bool departed = first.stage() >= 3;
      if (departed && mine != cid) return;
      auto* row = view.add_contracts();
      row->set_contract_id(cid);
      row->set_employer_id(first.boss());
      row->set_status(departed ? 2 : 1);
      row->set_site_id(first.site());
      row->set_fee(first.fee());
      row->set_slots(static_cast<int>(trip.size()));
      const auto coordinate = [&](int value) {
        return mine == cid ? value
                           : static_cast<int>(std::round(value / 1000.)) * 1000;
      };
      row->set_start_x(coordinate(first.start_x()));
      row->set_start_z(coordinate(first.start_z()));
      Member boss;
      if (mine == cid) {
        boss = Locate(first.boss(), actors, jobs, at);
        auto* member = row->add_members();
        member->set_entity_id(first.boss());
        member->set_status(boss.m_online ? (departed ? 3 : 2) : 5);
        member->set_x(boss.m_x);
        member->set_z(boss.m_z);
        member->set_pvp_until(boss.m_pvp > at ? boss.m_pvp : 0);
        member->set_reason("雇主");
      }
      for (const auto& [index, s] : trip) {
        row->set_deadline_ms(std::max(row->deadline_ms(), s.deadline()));
        if (!s.guard()) continue;
        row->set_taken(row->taken() + 1);
        if (mine != cid) continue;
        const auto guard = Locate(s.guard(), actors, jobs, at);
        auto* member = row->add_members();
        member->set_entity_id(s.guard());
        member->set_status(
            s.paused() || !guard.m_online || !boss.m_online ? 5 : s.stage());
        member->set_grace_ms(s.grace());
        member->set_distance_cm(static_cast<int>(std::lround(
            std::hypot(boss.m_x - guard.m_x, boss.m_z - guard.m_z))));
        member->set_x(guard.m_x);
        member->set_z(guard.m_z);
        member->set_pvp_until(guard.m_pvp > at ? guard.m_pvp : 0);
        if (s.deferred()) member->set_reason("交锋中，脱战后解除");
      }
    };
    if (mine) append(mine, m_trips.at(mine));
    for (auto it = m_trips.rbegin();
         it != m_trips.rend() && view.contracts_size() < 24; ++it)
      if (it->first != mine) append(it->first, it->second);
  }

 private:
  std::map<Id, Trip> m_trips;  // 按合同号、名额号稳定排序。
  std::map<Id, Id> m_members;  // 角色到本人当前合同的唯一索引。
};
}  // namespace pop::haul
