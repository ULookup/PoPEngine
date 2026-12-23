// 显式给定现场时间和位姿，验证护送成员、怪物代次及委托资格。独立于线上部署。
#include <array>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "godogs/escort.h"
#include "godogs/hunt.h"

namespace pop::haul {
namespace {

// 测试使用真实场景模块读取的最小成员信息。
struct Actor {
  Position m_position{};  // 本步已合并的现场位姿。
  FootState m_foot{};     // 断线与保护状态。
};

// 只提供现场人物的生命代次和交锋截止。
struct Job {
  wire::MiningActor m_view;  // 当前生命。
  Id m_pvp = 0;              // 交锋截止 Unix 毫秒。
};

using Actors = std::map<Id, Actor>;
using Jobs = std::map<Id, Job>;

// 直接记录未满足的玩家结果，不依赖构建配置中的断言选项。
void Expect(bool observed, const char* message) {
  if (!observed) throw std::runtime_error(message);
  std::cout << "ok\t" << message << '\n';
}

// 沿用现有合同的双人名额、距离和计时。
Escort Crew() {
  checkpoint::GodogsWorld state;
  for (int index = 1; index <= 2; ++index) {
    auto& seat = *state.add_escort();
    seat.set_id(70);
    seat.set_boss(501);
    seat.set_guard(501 + index);
    seat.set_seat(index);
    seat.set_site(2);
    seat.set_fee(25);
    seat.set_start_z(12000);
    seat.set_start_x(5200);
    seat.set_goal_z(16900);
    seat.set_goal_x(5200);
    seat.set_near_cm(2200);
    seat.set_far_cm(3500);
    seat.set_circle_cm(1000);
    seat.set_stage(1);
    seat.set_deadline(301000);
    seat.set_last_ms(1000);
    seat.set_grace(30000);
    seat.set_grace_ms(30000);
    seat.set_restore_ms(5000);
    seat.set_term_ms(900000);
  }
  Escort trip;
  trip.install(state);
  return trip;
}

// 通过正式命令完成就绪和出发。
void Depart(Escort& trip, const Actors& actors, const Jobs& jobs) {
  wire::MiningRequest req;
  wire::MiningReply result;
  EscortChanges changes;
  req.set_contract_id(70);
  req.set_op(37);
  for (Id id : {502, 503}) {
    if (trip.command(id, req, actors, jobs, 1000, changes, result) != 1)
      throw std::runtime_error("护卫未能就绪");
  }
  req.set_op(38);
  if (trip.command(501, req, actors, jobs, 1050, changes, result) != 2)
    throw std::runtime_error("雇主未能出发");
}

// 同一份合同内逐人追赶、重连、抵达、退款并解除关系。
void EscortCases() {
  Actors actors{
      {501, {{52, 0, 120}}}, {502, {{51, 0, 119}}}, {503, {{53, 0, 119}}}};
  Jobs jobs;
  auto crew = Crew();
  Expect(!crew.allied(501, 502), "招募期不免伤");
  Depart(crew, actors, jobs);
  Expect(crew.allied(501, 502) && crew.allied(502, 503),
         "出发后全体成员互免伤");
  const auto advance = [&](Id at) {
    std::string result;
    crew.step(
        actors, jobs, at, [] { return true; },
        [&](const EscortChanges& changes) { result = changes.facts(); });
    return result;
  };
  actors[501].m_position.m_z = 157;
  advance(2000);
  actors[503].m_foot.m_control = 1;
  advance(3000);
  actors[502].m_position.m_z = 138;
  advance(31999);
  checkpoint::GodogsWorld image;
  crew.save(image);
  Expect(image.escort(0).stage() == 3 && image.escort(0).grace() == 1 &&
             image.escort(1).stage() == 4 && image.escort(1).paused(),
         "追赶剩余 1ms 归队，另一护卫断线暂停");
  Escort resumed;
  resumed.install(image);
  crew = std::move(resumed);
  actors[503].m_foot.m_control = 0;
  advance(37000);
  checkpoint::GodogsWorld after;
  crew.save(after);
  Expect(after.escort(0).grace() == 30000 && after.escort(1).grace() == 30000,
         "重建现场后连续随行 5s 恢复宽限，重连不扣暂停时间");
  actors[501].m_position.m_z = 161;
  const auto paid = advance(37100);
  Expect(paid.find("随雇主抵达") != std::string::npos &&
             !crew.allied(501, 502) && crew.allied(501, 503),
         "一人抵达只支付本人并即时解除其免伤");
  const auto returned = advance(67000);
  Expect(returned.find("追赶超时") != std::string::npos &&
             !crew.contract(501) && !crew.contract(503) &&
             advance(68000).empty(),
         "另一名额归队超时，退款只产生一次");

  auto next = Crew();
  actors[501].m_position.m_z = 120;
  actors[502].m_position.m_z = 119;
  Depart(next, actors, jobs);
  EscortChanges fallen;
  next.end(502, 3, 0, actors, jobs, 1200, fallen);
  Expect(!next.allied(501, 502) && next.allied(501, 503) &&
             fallen.facts().find("护卫死亡") != std::string::npos,
         "死亡名额失去资格，另一名额独立");
  jobs[503].m_pvp = 3000;
  wire::MiningRequest req;
  wire::MiningReply result;
  req.set_op(39);
  req.set_contract_id(70);
  EscortChanges cancelled;
  next.command(501, req, actors, jobs, 1500, cancelled, result);
  actors[503].m_position.m_z = 80;
  const auto settled = [&](const EscortChanges& changes) {
    cancelled = changes;
  };
  next.step(actors, jobs, 2000, [] { return true; }, settled);
  next.step(actors, jobs, 3000, [] { return true; }, settled);
  Expect(cancelled.facts().find("脱战后解约，支付报酬") != std::string::npos &&
             !next.contract(501),
         "延后解约按发起时资格支付");
}

// SQL 已占位但护卫尚未回投。分别覆盖雇主失联、提前出发与同时两份合同到期。
void RegistrationCases() {
  Actors actors{{501, {{52, 0, 120}}},
                {502, {{51, 0, 119}}},
                {503, {{53, 0, 119}}},
                {601, {{52, 0, 120}}}};
  Jobs jobs;
  checkpoint::GodogsWorld seats, registration;
  Crew().save(seats);
  *registration.add_escort() = seats.escort(1);
  auto& vacant = *seats.mutable_escort(1);
  vacant.clear_guard();
  vacant.set_stage(0);
  Escort paused;
  paused.install(seats);
  actors[501].m_foot.m_control = 1;
  paused.step(
      actors, jobs, 2000, [] { return true; }, [](const EscortChanges&) {});
  Expect(
      !paused.recruiting(70, 2000) && paused.install(registration, 36, 503, 70),
      "预存占位已成功，雇主暂停后仍能核对本人席位");
  checkpoint::GodogsWorld image;
  paused.save(image);
  Expect(image.escort(1).guard() == 503 && image.escort(1).stage() == 1 &&
             image.escort(1).paused() && image.escort(1).deadline() == 302000,
         "迟到登记保留暂停和已延续的集合时间");

  actors[501].m_foot.m_control = 0;
  Escort departing;
  departing.install(seats);
  wire::MiningRequest req;
  req.set_contract_id(70);
  req.set_op(37);
  wire::MiningReply reply;
  EscortChanges actions;
  departing.command(502, req, actors, jobs, 1500, actions, reply);
  req.set_op(38);
  const auto count =
      departing.command(501, req, actors, jobs, 1600, actions, reply);
  Expect(
      count == 1 && !departing.install(registration, 36, 503, 70) &&
          !departing.contract(503) && departing.allied(501, 502) &&
          actions.facts().find("出发时未随行，退还预存") != std::string::npos,
      "雇主出发先于占位回投，空位退款，旧回投不复活名额或免伤");

  auto second = vacant;
  second.set_id(80);
  second.set_boss(601);
  *seats.add_escort() = second;
  Escort parallel;
  parallel.install(seats);
  std::vector<std::string> batches;
  int permits = 0;
  parallel.step(
      actors, jobs, 301000,
      [&] {
        ++permits;
        return true;
      },
      [&](const EscortChanges& changes) {
        batches.push_back(changes.facts());
      });
  Expect(permits == 2 && batches.size() == 2 &&
             batches[0].find("601") == std::string::npos &&
             batches[1].find("501") == std::string::npos &&
             batches[1].find("502") == std::string::npos,
         "同毫秒两份合同到期分别投递，同雇主的两个席位一起处理");
}

// 空场的普通复生、自然精英机会和接单人的公开遭遇均使用正式世界事件入口。
void HuntCases() {
  wire::MiningReply initial;
  for (int k : {1, 3, 4}) {
    auto* animal = initial.add_beasts();
    animal->set_entity_id(900001010 + k);
    animal->set_kind(k);
    animal->set_max_hp(k == 1 ? 60 : k == 3 ? 180 : 145);
    if (k == 1) {
      animal->set_life_id(1);
      animal->set_hp(60);
    } else if (k == 4)
      animal->set_next_ms(91000);
  }
  Actors actors;
  Jobs jobs;
  Hunt h;
  h.install(initial);
  const auto tick = [&](Hunt& field, Id at, bool available = true) {
    std::string result = "[]";
    const auto nearby = [&](Position, float) {
      std::vector<Id> candidates;
      for (const auto& item : actors) candidates.push_back(item.first);
      return candidates;
    };
    field.facts(
        Clock::now(), at, actors, jobs, [](Position, Position) { return true; },
        [](Id, Position, Position, int, int, bool) {
          return std::pair{std::array<int, 3>{}, false};
        },
        [](Id, Id, Position, std::array<int, 3>&) {},
        [&](bool) { return available; }, [](Id) { return false; }, nearby,
        [&](const std::string& events) { result = events; });
    return result;
  };
  constexpr Id NORMAL = 900001011;
  constexpr Id ELITE = 900001013;
  int amount = 60;
  h.damage(NORMAL, 502, 1, amount, 1000, 1, actors);
  Expect(!h.targets().contains(NORMAL) && tick(h, 32999) == "[]",
         "死亡即不可选中，32s 前不复生");
  Expect(tick(h, 33000, false) == "[]" && h.life(NORMAL) == 1,
         "无可靠名额时保留本次复生");
  const auto next = tick(h, 33050);
  Expect(next.find("spawn") != std::string::npos && h.life(NORMAL) == 2 &&
             h.health(NORMAL) == 60 && tick(h, 33100) == "[]",
         "空场恢复名额后只复生一次，代次增加");
  checkpoint::SpaceImage image;
  h.save(image);
  Hunt resumed;
  resumed.restore(image);
  const auto random = tick(h, 91000);
  Expect(random != "[]" && tick(resumed, 91000) == random &&
             tick(resumed, 91001) == "[]",
         "自然精英同一机会恢复后结果一致且不重复");
  checkpoint::GodogsBounty order;
  order.set_id(12);
  order.set_hunter(502);
  order.set_actor_life(1);
  order.set_deadline(601000);
  order.set_stage(1);
  h.accept(order);
  actors[502].m_position = {40, 0, 97};
  jobs[502].m_view.set_life_id(1);
  jobs[502].m_view.set_hp(100);
  Expect(tick(h, 92000) == "[]", "接单人尚未进入触发范围");
  actors[502].m_position.m_z = 98;
  const auto appeared = tick(h, 92050);
  Expect(appeared.find("spawn") != std::string::npos && h.life(ELITE) == 1 &&
             h.decision().find("已触发") != std::string::npos,
         "14m 边界触发委托精英");
  amount = 30;
  h.damage(ELITE, 502, 2, amount, 93000, 1, actors);
  Expect(h.decision().find("已参与") != std::string::npos,
         "同生命接单人有效命中获得资格");
  amount = 200;
  h.damage(ELITE, 503, 3, amount, 94000, 1, actors);
  h.end(502, 94000, true);
  Expect(h.decision().find("赏金结算中") != std::string::npos && !h.changed(),
         "同击死亡保留已参与资格，不提前声明赏金到账");
}

}  // namespace
}  // namespace pop::haul

// 独立运行本次变更直接涉及的两个场景。
int main() {
  pop::haul::EscortCases();
  pop::haul::RegistrationCases();
  pop::haul::HuntCases();
}
