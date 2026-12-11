// 声明可装配到一个 Space 的模拟逻辑，只在所属 Scene 分片上调用。
// 模块通过返回只读快照申请后台计算，计算线程无法访问模块实例。

#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "engine/runtime/mailbox.h"
#include "engine/scene/combat_action.h"
#include "engine/scene/economy.h"
#include "engine/scene/observer_view.h"
#include "engine/script/space_rules.h"
#include "engine/spatial/spatial_map.h"

namespace pop {

namespace checkpoint {
// 持久恢复包的私有 Protobuf 格式。
class SpaceImage;
}  // namespace checkpoint

// 场景模块对一个实体的阶段快照发起的一次只读计算。
struct WorkRequest {
  Id m_stage;                 // 模块用于区分计算阶段的标识。
  Bytes m_snapshot;           // 独立的实体阶段快照，受后台通道字节预算约束。
  QueryFunction m_compute;    // 仅依赖快照内容的计算函数。
};

// 一次实体步进对版本和后台队列的影响。
struct EntityStep {
  bool m_changed = false;             // 此步是否修改了模块持有的实体状态。
  std::optional<WorkRequest> m_work;  // 此步需要派发的任务，空值表示无工作。
};

// 每个 Space 独享的模拟模块，由 Scene 分片驱动其实体并提交结果。
class SpaceSimulation {
 public:
  // 随所属 Space 释放模块状态。
  virtual ~SpaceSimulation() = default;

  // 启用持久战斗的模拟持有本场专用邮箱，未实现该能力时拒绝装配。
  virtual void setEconomy(std::shared_ptr<SceneEconomy>) {
    throw std::invalid_argument("scene does not support durable effects");
  }

  // 分片依据最近已保存的检查点决定此步是否能发起新的经济终态。
  void allowEconomicDecisions(bool allow) { m_allowEconomicDecisions = allow; }

  // 在所属分片安装已校验代次的绑定；有出生点约束的模块可拒绝未知实体。
  virtual bool bind(EntityBinding) { return true; }

  // 在可信入场方给定的坐标创建生命周期；没有地图位置的模块拒绝此请求。
  virtual bool bindAt(EntityBinding, Position) { return false; }

  // 验证目标位置可用于动态角色入场。
  virtual bool acceptsArrival(Id, Position) const { return false; }
  // 在源场退出本实体及旧场内意图，返回由规则选定的接管状态。
  virtual std::string depart(EntityBinding, Tick) {
    throw std::logic_error("unsupported avatar departure");
  }
  // 恢复世界成员时从旧检查点移除已转出的角色。
  virtual void removeAvatar(Id) {}
  // 给刚绑定的角色安装源规则导出的临时状态。
  virtual void importAvatar(EntityBinding, Tick, const std::string&) {
    throw std::logic_error("unsupported avatar arrival");
  }

  // 当前只读地图版本，空载或不依赖地图的模块使用零。
  virtual Id resourceVersion() const { return 0; }

  // 本场模拟的规则与配置标识，未装配规则时为零。
  virtual std::pair<Id, Id> ruleVersions() const { return {}; }

  // 获取刚提交步的碰撞、规则、查询等待和观察工作量，空场返回零值。
  virtual PhaseMetrics phaseMetrics() const { return {}; }

  // 在分片线程拷贝已提交的模块状态；未声明恢复能力的模块拒绝交接。
  virtual void save(checkpoint::SpaceImage&) const {
    throw std::logic_error("simulation does not support checkpoints");
  }

  // 校验并一次性安装模块状态及匹配规则，失败时保留旧状态。
  virtual void restore(const checkpoint::SpaceImage&, const RulePackage*) {
    throw std::logic_error("simulation does not support recovery");
  }

  // 在本场编译同资源的候选规则；install 决定是否切换活动引用。
  virtual void prepareRules(const RulePackage&, bool) {
    throw std::logic_error("simulation does not support rule releases");
  }

  // 取得提交点的不可变空间索引。没有观察者状态的模块返回空指针。
  virtual std::shared_ptr<const ObservationFrame> observationFrame() {
    return {};
  }

  // 检查输入是否为此模拟支持的完整载荷；旧模块继续自行解释字节。
  virtual bool acceptsInput(std::span<const std::byte>) const { return true; }

  // 过期控制已经停止生效，向可用于预测校正的发布帧推进处理水位。
  virtual void stopInput(EntityBinding, Id) {}

  // 按一个固定步长推进绑定实体；input 仅在调用期间可借用，空值表示停止输入。
  virtual EntityStep advance(EntityBinding binding, Tick tick,
                             const ControlInput* input) = 0;

  // 在所有实体提交本步运动意图后推进战斗，包括无人输入时的在途效果。
  // 返回值与输入一一对应。未装配战斗的场景拒绝离散动作。
  virtual std::vector<CombatReceipt> finishStep(
      Tick tick, TimePoint, std::span<const CombatAction> actions) {
    return {actions.size(), CombatReceipt{InputResult::Invalid, tick}};
  }

  // 在原任务的下一提交窗口接收已校验结果，output 仅在本次调用期间有效。
  virtual void commit(EntityBinding binding, Id stage,
                      std::span<const std::byte> output) = 0;

 protected:
  bool m_allowEconomicDecisions = true;  // 仅阻止新决定，已提交的结果继续恢复。
};

// 在所属分片上为指定 Space 构造独立模块，可返回空指针以空载运行。
using SimulationFactory =
    std::function<std::unique_ptr<SpaceSimulation>(SpaceId)>;

}  // namespace pop
