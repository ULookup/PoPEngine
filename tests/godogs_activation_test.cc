// 输入为隔离库 godogs_scene_recover 输出的三行
// JSON。验证全空场激活之后的第一次活动步。
#include <array>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "engine/scene/map_simulation.h"
#include "engine/script/space_rules.h"
#include "godogs/vehicle_scene.h"

namespace pop::haul {
namespace {

// 只观察场景产生的事件，不向平台提交，也不伪造持久确认。
class Capture final : public CombatPort {
 public:
  bool reserve(bool) override { return m_available; }
  bool healthy() const override { return m_available; }
  // 只捕获现场原文，不代替真实的交付与收件过程。
  void publishGroup(std::vector<CombatMember>& members) override {
    for (auto& row : members)
      publish(false, row.m_space, row.m_epoch, row.m_account, row.m_character,
              row.m_session, row.m_intent, row.m_reply);
  }
  void release(bool) override {}
  void publish(bool, SpaceId zone, Id epoch, Id account, Id actor, Id session,
               const wire::MiningRequest& req,
               wire::MiningReply& out) override {
    if (req.op() != -2 || account || actor || session || epoch != 2 ||
        zone != out.space_id() || !req.request_id())
      throw std::runtime_error("世界记录借用玩家身份或代次错误");
    m_events.push_back(YAML::Load(out.scene_facts()));
  }
  bool recall(Id, const wire::MiningRequest&, wire::MiningReply&) override {
    return false;
  }
  bool query(Id, Id, wire::MiningReply&) override { return false; }
  void remember(Id, const wire::MiningRequest&,
                const wire::MiningReply&) override {}
  void mark(Id, Id) override {}
  Id published() const override { return m_events.size(); }
  std::string recoverScene(SpaceId, Id) override { return {}; }
  bool recorded(SpaceId, Id, Id, TimePoint) override { return false; }
  bool drain(TimePoint, CombatScope) override { return false; }

  bool m_available = true;           // 模拟本步有无记录名额。
  std::vector<YAML::Node> m_events;  // 保留每次主场提交给日志的原始事实。
};

// 人员始终为空，因此第一步没有移动、技能、客户端轮询或提交库存。
struct EmptyFrame {
  struct Person {
    EntityBinding m_binding{};  // 角色、生命与会话。
    Position m_position{};      // 世界坐标。
    FootState m_foot{};         // 控制状态。
    int m_health = 0;           // 已发布生命值。
    int m_resource = 0;         // 已发布体力。
    Id m_actionId = 0;          // 动作号。
  };
  std::map<Id, Person> m_actors;
  SpatialGrid m_grid{2};
  const SpatialGrid& grid() const { return m_grid; }
};

// 观察描述直接说明发生变化的玩家或现场条件。
void Expect(bool value, const char* message) {
  if (!value) throw std::runtime_error(message);
  std::cout << "ok\t" << message << '\n';
}

// 由实际 SQL 返回的数据驱动。第二个输入只有第二只普通怪已到复生时刻。
void Exercise(const SpatialMap& geometry, const char* road,
              const char* source) {
  std::array<std::string, 3> rows;
  std::ifstream data(source);
  for (auto& row : rows)
    if (!std::getline(data, row)) throw std::runtime_error("缺少实际恢复视图");
  auto log = std::make_shared<Capture>();
  g_combatPort = log;
  EmptyFrame frame;
  CombatSpace combat(geometry, 102);
  const auto step = [&](VehicleScene& scene, Tick tick, CombatSpace& local) {
    scene.beginRegions(2, tick, Clock::now());
    scene.resolveHunt(frame, local);
    checkpoint::SpaceImage image;
    scene.saveHunt(image);
    return image.godogs_world();
  };
  VehicleScene first(102, road, 2, false);
  first.activateWorld(rows[0], frame.m_actors);
  auto fresh = step(first, 1, combat);
  Expect(fresh.beasts_size() == 4,
         "空白 102 不经任何角色请求，首个活动步已有四个遭遇位");

  VehicleScene partial(102, road, 2, false);
  partial.activateWorld(rows[1], frame.m_actors);
  log->m_events.clear();
  const auto restored = step(partial, 1, combat);
  const auto generation = [](const auto& state) {
    for (const auto& bytes : state.beasts()) {
      wire::Beast body;
      if (body.ParseFromString(bytes) && body.kind() == 2 && body.hp() == 70)
        return body.life_id();
    }
    return Id{0};
  };
  Expect(generation(restored) == 7 && !log->m_events.empty(),
         "无人 102 的普通怪从已死亡第 6 代复生为第 7 代，产生世界记录");
  log->m_events.clear();
  Expect(generation(step(partial, 2, combat)) == 7 && log->m_events.empty(),
         "无人场景紧随一步不重发已完成的复生记录");

  CombatSpace previous(geometry, 101);
  for (bool reconciled : {false, true}) {
    VehicleScene existing(101, road, 2, false);
    checkpoint::SpaceImage image;
    image.mutable_godogs_world()->set_recovery_json(rows[2]);
    existing.restoreHunt(image);
    existing.activateWorld({}, frame.m_actors, reconciled);
    log->m_events.clear();
    log->m_available = false;
    const auto waiting = step(existing, 1, previous);
    Expect(waiting.escort_size() == 2 && waiting.bounty().stage() == 2 &&
               log->m_events.empty(),
           "无记录名额时保留原合同和委托，不修改支付资格");
    log->m_available = true;
    const auto done = step(existing, 2, previous);
    Expect(done.bounty().stage() == 5 && done.bounty().note() == "接单人已死亡",
           "委托人死亡与到期同时被发现，仅按已确认的死亡终止一次");
    if (reconciled)
      Expect(done.escort_size() == 0, "成员核对完成，解除已离场成员的空合同");
    else
      Expect(done.escort_size() == 1 && done.escort(0).paused(),
             "未做名单核对，不从缺席推断离场，保留断线暂停");
    log->m_events.clear();
    step(existing, 3, previous);
    Expect(log->m_events.empty(), "死亡和离场后的下一步没有重复终止或发奖");
  }
  g_combatPort.reset();
}

}  // namespace
}  // namespace pop::haul

// 加载正式几何资源，测试期间不依赖其他进程、网络或外部时钟修改。
int main(int argc, char** argv) {
  if (argc != 4) return 2;
  try {
    auto map = pop::SpatialMap::Load(argv[1]);
    pop::haul::Exercise(*map, argv[2], argv[3]);
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
