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

  // 只有首次归属和接管完成时安装现场，调用时已完成成员核对。
  virtual void activateWorld(const std::string&, bool) {}

  // 分片依据最近已保存的检查点决定此步是否能发起新的经济终态。
  void allowEconomicDecisions(bool allow) { m_allowEconomicDecisions = allow; }

  // 在所属分片安装已校验代次的绑定；有出生点约束的模块可拒绝未知实体。
  virtual bool bind(EntityBinding) { return true; }

  // 在可信入场方给定的坐标创建生命周期；没有地图位置的模块拒绝此请求。
  virtual bool bindAt(EntityBinding, Position, const FootState&) {
    return false;
  }

  // 在所属分片原子变更控制阶段并返回当前合法站位。
  virtual std::pair<Position, FootState> presence(
      EntityBinding, Presence, std::int64_t) {
    throw std::logic_error("unsupported presence");
  }

  // 已失联或保护中时，排队的输入及离散操作也不得生效。
  virtual bool controllable(Id) const { return true; }

  // 下一次待裁定的动作时刻。无在途动作时只需按固定移动步唤醒。
  virtual TimePoint nextCombatTime() const { return TimePoint::max(); }

  // 所有角色在一次裁定中使用相同的预定时刻和已合并的位置步。
  virtual void setSceneTime(TimePoint, Tick) {}

  // 同刻位置和意图均已就绪。仅移动步允许执行按步恢复及持续消耗。
  // 发布标识由分片预先确定，历史和首发投影共同保留原值。
  virtual void advanceCombat(TimePoint, Tick, bool, PublicationStamp) {}

  // 已冻结位置时一起保存必要的游戏状态，整车成员交接与正常离场共用。
  virtual std::string offlineState(Id) const { return {}; }
  virtual void importPassenger(Id, const std::string&) {}

  // 角色绑定、账号和现场承载代次随意图到达，提交由所属分片排序。
  virtual std::string skill(EntityBinding, const std::string&,
                            const std::string&, Id, Id) {
    throw std::logic_error("no skill simulation");
  }

  // 作业与库存分别来自现场和持久结果，按角色绑定投递。
  virtual std::string mining(EntityBinding, const std::string&,
                             const std::string&, Id, Id) {
    throw std::logic_error("no production sites");
  }

  // 单车在分片边界冻结整组。未装配车辆时不能接管车辆。
  virtual std::string vehicleSnapshot() const { return {}; }
  // 交接决定前检查目标场整车落点。
  virtual bool acceptsVehicle(const std::string&) { return false; }
  // 交接声明与授权版本由场景生成，返回冻结后的 VehiclePose。
  virtual std::string freezeVehicle(Id, SpaceId) {
    throw std::logic_error("no vehicle");
  }
  // 释放撤回的同一交接号，恢复原车及座位。
  virtual void abortVehicle(Id) { throw std::logic_error("no vehicle"); }
  // 目标已提交后撤走源场实体。
  virtual void removeVehicle(Id) { throw std::logic_error("no vehicle"); }
  // 绑定所有成员后一起安装单车、车仓、许可和座位。
  virtual void installVehicle(const std::string&) {
    throw std::logic_error("no vehicle");
  }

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

  // 在本步排队前排除非驾驶者和失效许可，避免挤掉驾驶者已有的有效意图。
  virtual bool acceptsControl(const ControlInput& input) const {
    return acceptsInput(input.m_state);
  }

  // 过期控制已经停止生效，向可用于预测校正的发布帧推进处理水位。
  virtual void stopInput(EntityBinding, Id) {}

  // 本步控制和输入已采样。返回 true 时由分片驱动两次异步区域收集。
  virtual bool beginRegions(Id, Tick, TimePoint) { return false; }

  // 为每个绑定提供本步有效的输入，空指针表示无输入。借用只限本次调用。
  virtual void regionInput(EntityBinding, const ControlInput*) {}

  // 所有角色采样完成，提交本步第一阶段的区域批次。
  virtual void dispatchRegions() {}

  // 非阻塞收集当前阶段。未完成时只挂起本场，其他场继续推进。
  // 技能已到时，仅采纳已完成的结果，其余由权威场景以原始输入补算。
  virtual bool collectRegions(bool = false) { return true; }

  // 第二阶段完成后，在发布观察帧和回复本步请求前合并结果。
  virtual void publishRegions(Tick, TimePoint) {}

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
