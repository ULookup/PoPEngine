// 声明 Scene 分片的推进接口和每个 Space 的消息通道。
// 分片独占可变场景状态，其他线程通过通道投递消息或读取已提交快照。

#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "engine/runtime/mailbox.h"
#include "engine/scene/observer_view.h"
#include "engine/scene/scene_trace.h"
#include "engine/scene/space_command.h"
#include "engine/scene/space_simulation.h"
#include "engine/spatial/spatial_map.h"

namespace pop {

// 一个 Space 的跨线程访问入口。GameWorker 持有它直至生产者退出。
class SpaceChannel {
 public:
  // 绑定 Space 的配置，并按 budgets 创建其专属邮箱。
  SpaceChannel(SpaceConfig config, Budgets budgets);

  CombatFeedLimits m_delivery;  // 由 Worker 启动时配置，运行中只读。
  const SpaceConfig m_config;  // 固定的 Space 身份及其所属分片。
  Mailbox m_mailbox;           // 该 Space 的生产者与消费者交换消息的队列。

  // 在锁内复制最近发布的状态，调用方可在锁外读取该副本。
  Snapshot snapshot() const;

  // 校验发布代次后取统计，供来自某个已路由会话的查询使用。
  std::optional<Snapshot> routedSnapshot(Id epoch) const;

  // 返回可接收游戏消息的承载代次，只读或冻结时为零。
  Id ownerEpoch() const;

  // 在同一发布点复核观察查询的承载代次与会话绑定。
  bool matchesObserver(Id epoch, EntityBinding binding) const;

  // 核对场景承载代次及发布帧内的实体、会话代次。
  CombatSource combatSource(Id epoch, EntityBinding binding) const;

  std::shared_ptr<SceneEconomy> m_economy;  // 显式配置的非阻塞持久事务邮箱。

  // 从同一发布点读取观察者可见实体，读者在快照锁外计算可见集合。
  std::optional<ObserverView> observe(
      EntityBinding binding, Id epoch = 0,
      std::size_t max_entities = MAX_OBSERVER_BLOCKS) const;

 private:
  friend class SceneShard;

  // 仅场景写入线程调用。确定本次事件和可见帧共同使用的发布标识。
  PublicationStamp nextPublication(Id active_epoch, TimePoint logical) const;

  // 由所属 Scene 分片在提交点同时替换已发布快照和标识。
  void publish(const Snapshot& snapshot, PublicationStamp publication,
               std::shared_ptr<const ObservationFrame> frame);

  mutable std::mutex m_mutex;  // 保护快照的复制与替换。
  std::shared_ptr<const ObservationFrame>
      m_frame;                 // 与统计同时发布的空间索引。
  PublicationStamp m_publication;  // 与当前快照、读帧同一次提交。
  Snapshot m_snapshot;         // 供其他线程读取的最近一次已提交状态。
};

// 在一条 Scene 执行线程上轮流推进多个 Space，各场独立计时和提交。
class SceneShard {
 public:
  // 向指定 Space 派发快照任务，返回计算队列的投递结果。
  using Dispatch = std::function<Admission(SpaceChannel&, Work, TimePoint)>;

  // 保存计算任务的派发入口，初始时尚未承载 Space。
  explicit SceneShard(Dispatch dispatch);

  // 停服时取消已从邮箱取出、但仍在等待区域结果的回执。
  ~SceneShard();

  // 接管 channel 对应的 Space；首步在 now 加一个固定步长后到期。
  void addSpace(SpaceChannel& channel, TimePoint now,
                std::unique_ptr<SpaceSimulation> simulation = {},
                bool standby = false);

  // 在 now 推进各场已到期的步，返回所有 Space 中最早的下一截止点。
  TimePoint advance(TimePoint now);

 private:
  // 超过十秒未保存检查点时，暂停新准入和发起新的经济决定。
  static constexpr Tick MAX_CHECKPOINT_LAG =
      std::chrono::seconds(10) / TICK_STEP;

  // 一个实体的权威控制绑定、输入水位及当前结果提交窗口。
  struct Entity {
    EntityBinding m_binding;                // 已在 Scene 上安装的控制绑定。
    Id m_version = 1;                       // 输入或模拟状态改变时递增。
    Id m_inputSeq = 0;                      // 本次绑定最后处理的输入序号。
    std::optional<ControlInput> m_input{};  // 当前持续生效的完整控制状态。
    Id m_avatarEpoch = 1;                   // Avatar 当前所属地图代次。
    std::optional<WorkKey> m_pending{};     // 本实体上一 Tick 成功派发的任务。
  };

  // 单进程实例上每场的运行资格，仅 Active 可以接收输入和提交。
  enum class Placement {
    Standby,   // 启动并预热了资源，尚未确定归属。
    Prepared,  // 已恢复指定的新代次，等待持久归属确认。
    Active,    // 当前代次可以推进。
    Frozen     // 冻结证据已形成；原代次仅在持久取消后恢复。
  };

  // 本步已验证的动作和回调，所有回执在对应快照发布后通知。
  struct TickInputs {
    std::vector<CombatAction> m_actions;      // 待按规则优先级执行的动作。
    std::vector<InputReply> m_actionReplies;  // 与动作逐项对应，允许为空回调。
    std::vector<std::pair<InputReply, CombatReceipt>> m_replies;  // 已知终态。
  };

  // 分片只在两个阶段之间让出执行权，同一步的实体和战斗逻辑各执行一次。
  enum class StepPhase {
    Local,     // 本步不使用区域模拟。
    Movement,  // 等待第一阶段，尚未推进实体。
    Vehicle    // 已执行 finishStep，等待第二阶段。
  };

  // 尚未发布的一步。控制消息不再扩容后才记录绑定指针，随本步共同释放。
  struct PendingStep {
    TimePoint m_now{};    // 本步首次取件时间，恢复时仍按此时刻判定输入。
    TimePoint m_start{};  // 计入总耗时的实际开始时间。
    TimePoint m_poll{};   // 单调时钟上下一次收集结果的时间。
    StepPhase m_phase = StepPhase::Local;  // 本次恢复的执行位置。
    std::vector<Delivery> m_controls;      // 控制消息及其承诺的所有权。
    std::vector<Delivery> m_skills;        // 合并全部区域后才可受理的同刻意图。
    std::vector<std::pair<BindEntity*, RequestStatus>>
        m_bindReplies;    // 待发布点复核的绑定，指向上方控制消息。
    TickInputs m_inputs;  // 已采样动作及尚未通知的回执。
    std::optional<SceneTrace> m_trace{};  // 区域等待期间保留同一固定步的阶段。
  };

  // 分片独占的一场模拟，场内实体共享时钟，各自拥有输入和任务状态。
  struct Space {
    SpaceChannel& m_channel;                        // 消息入口和快照发布位置。
    TimePoint m_nextTick;                           // 下一步的单调时钟截止点。
    std::unique_ptr<SpaceSimulation> m_simulation;  // 可选的场景模块。

    // 已冻结角色的交接号、会话和快照，直至世界确认归属。
    std::map<Id, std::pair<std::string, AvatarMember>> m_departures{};
    std::map<Id, Entity> m_entities{};  // 按实体标识排序的权威状态。
    Snapshot m_state{};                 // 本场已提交的运行统计。
    Placement m_placement = Placement::Active;  // 当前运行资格。
    Id m_epoch = INITIAL_SPACE_OWNER_EPOCH;     // 当前加载的承载代次。
    bool m_managed = false;                     // 启用持久检查点保护。
    Tick m_savedTick = 0;                       // 已确认可恢复的水位。
    Id m_decisionSeq = 0;                       // 该场最新已安装的持久发布序号。
    Tick m_capturedTick = 0;                    // 最近完整导出的水位。
    std::shared_ptr<const checkpoint::SpaceImage>
        m_frozenImage{};                // 冻结证据。
    Id m_droppedResults = 0;            // 本场丢弃的回投总数。
    std::optional<PendingStep> m_step{};  // 本场唯一尚未发布的模拟步。
    TimePoint m_open{};  // 尚未封闭的最早逻辑毫秒，晚到命令不能插入过去。
  };

  // 统一在同一毫秒处理已接纳意图和自动到期的动作，再发布完整结果。
  PublicationStamp resolveCombat(Space& space, TimePoint instant,
                                 std::vector<Delivery>& skills, bool movement,
                                 SceneTrace* trace);

  // 只在本步首次进入时安装绑定和采样，必要时提交区域移动。
  void beginStep(Space& space, TimePoint now);

  // 推进或恢复本步，未收齐区域结果时返回 false 并让出分片。
  bool step(Space& space, TimePoint now);

  // 全部计算完成后发布一次统计和观察帧，再通知本步回执。
  void publishStep(Space& space, PendingStep& current,
                   PublicationStamp publication);

  // 在前一步结果提交窗口关闭后处理本地控制动作，异常只拒绝该请求。
  void manage(Space& space, SpaceManagement& request, TimePoint now,
              TimePoint logical);

  // 依据地图归属代次安装成员。已安装该交接时保留后续战斗状态。
  void installMember(Space& space, const AvatarMember& member);

  // 收集当前完整状态与有效输入；不在 Tick 内执行序列化或 I/O。
  std::shared_ptr<const checkpoint::SpaceImage> capture(const Space& space,
                                                        TimePoint now) const;

  // 检查恢复包所有实体并原子替换运行态，目标保持只读。
  void restore(Space& space, const checkpoint::SpaceImage& image,
               const RulePackage* rules, Id new_epoch, TimePoint now);

  // 在当前结果窗口按派发顺序提交匹配项，一项最多提交一次。
  void receiveResults(Space& space, TimePoint now);

  // 采纳本步截止前的输入和离散动作，并区分不再拥有写权的路由。
  TickInputs receiveInputs(Space& space, TimePoint now);

  // 在成员或承载资格变化后更新邮箱。只复制控制身份，不暴露可变实体。
  void syncInputBindings(Space& space);

  // 按步前采样时间撤销已过期的持续输入，区域与本地推进共用此水位。
  void expireInput(Space& space, Entity& entity, TimePoint now);

  // 安装由可信控制方提交的绑定，新实体或更高代次开始新的输入序列。
  RequestStatus bindEntity(Space& space, EntityBinding binding,
                           std::optional<Position> spawn = {},
                           const FootState& stance = {});

  // 推进一场的实体状态，只派发场景模块在本步实际请求的任务。
  void advanceEntities(Space& space, TimePoint now);

  // 单生产者计时缓冲区，仅在演练启用时分配并启动写线程。
  class PhaseWriter;
  std::unique_ptr<PhaseWriter> m_phases;  // 分片线程独占生产端。
  Dispatch m_dispatch;                // 分片向计算队列投递工作的回调。
  std::map<SpaceId, Space> m_spaces;  // 按 Space 标识组织的本分片权威状态。
  std::optional<SpaceId> m_transferFirst;  // 因目标场挂起而需优先重试的源场。
};

}  // namespace pop
