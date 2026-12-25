// 声明 GameWorker 的进程内接口，供启动入口装配分片、投递本地输入和停止运行。

#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "engine/core/config.h"
#include "engine/runtime/mailbox.h"
#include "engine/scene/combat_action.h"
#include "engine/scene/observer_view.h"
#include "engine/scene/space_command.h"
#include "engine/scene/space_simulation.h"
#include "services/admission/admission.h"

namespace pop {

// 进程入口持有的 GameWorker，管理分片的生命期并按 Space 路由进程内消息。
class GameWorker {
 public:
  // 按 config 创建通道、计算池和分片，在各分片上装配可选的模拟模块。
  explicit GameWorker(const Config& config,
                      SimulationFactory create_simulation = {},
                      bool standby = false, SceneEconomyFactory economy = {});

  // 释放 Worker 的运行资源，回收尚在运行的线程。
  ~GameWorker();

  // 安装可信绑定，核对请求指定的 Space 代次。成功回执后可读该步观察帧。
  Admission bindEntity(SpaceId space_id, BindEntity request);

  // RPC 线程将请求送入角色所属的有界 Player 分片，最多等待到单调时钟截止。
  AdmissionOutcome enterPlayer(AdmissionRequest request,
                               std::shared_ptr<const PlayerOperation> operation,
                               TimePoint deadline);

  // 将一次持久业务投给角色所属分片，执行器在截止前回投或报告结果未知。
  AdmissionCode runPlayerJob(Id character, std::function<void()> job,
                             std::size_t payload_bytes, TimePoint deadline);

  // 按目标 Space 投递完整输入，保留调用方的有效期与可选跟踪标识。
  Admission postInput(SpaceId space_id, ControlInput input,
                      std::string trace = {}, InputReply reply = {});

  // 将可靠动作投递到指定承载，不与连续输入合并。终态在发布后回送。
  Admission postAction(SpaceId space_id, CombatAction action, InputReply reply);

  // 只读场景已发布的输入绑定。额度只用于排队，不代替场景裁定。
  std::size_t skillAllowance(SpaceId space_id, Id epoch,
                             EntityBinding binding) const;

  // 只投递已绑定的技能和取消。受理后由场景或停机清理回投一次。
  // 回调只允许唤醒调度器，入队失败由调用方立即完成。
  Admission postSkill(SpaceId space_id, SpaceCommand command,
                      std::function<void(SpaceCommandResult)> done);

  // 在所属分片的安全点执行已授权命令。二进制编解码留在调用线程。
  SpaceCommandResult manageSpace(SpaceId space_id, SpaceCommand command);

  // 返回本机活动的承载代次，未知、预热或冻结时为零。
  Id ownerEpoch(SpaceId space_id) const;

  // 复制目标 Space 最近一次发布的整步统计，未知 Space 返回空值。
  std::optional<Snapshot> snapshot(SpaceId space_id, Id epoch = 0) const;

  // 仅当前发布帧仍属于原承载和原观察者绑定时允许继续回送。
  bool matchesObserver(SpaceId space_id, Id epoch, EntityBinding binding) const;

  // 按原场景和会话代次取得只读交付来源，不构造可见集合。
  CombatSource combatSource(SpaceId space_id, Id epoch,
                            EntityBinding binding) const;

  // 按可信观察者绑定读取该场最近发布的可见集合，未知或失效返回空值。
  std::optional<ObserverView> observe(
      SpaceId space_id, EntityBinding binding, Id epoch = 0,
      std::size_t max_entities = MAX_OBSERVER_BLOCKS) const;

  // 停止处理新工作并回收线程，分片的运行异常在此报告给调用方。
  void stop();

 private:
  // 进程内的分片、任务和停机状态的私有实现。
  class Runtime;
  SceneEconomyFactory m_economy;       // 后台事务执行器须存活到所有分片回收。
  std::unique_ptr<Runtime> m_runtime;  // 由此 Worker 独占的运行实例。
};

}  // namespace pop
