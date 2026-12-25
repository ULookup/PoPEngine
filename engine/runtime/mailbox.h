// 声明每个 Space 的有界邮箱。连续输入按可信绑定和模拟步保留，
// 离散动作、控制请求、计算任务和结果各自遵守原通道限额。

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <variant>
#include <vector>

#include "engine/core/types.h"
#include "engine/runtime/skill_budget.h"
#include "engine/scene/combat_action.h"
#include "engine/spatial/spatial_map.h"
#include "godogs/foot_state.h"

namespace pop {

// 每个 Space 的消息通道。前四项对应部署预算，后两项各继承控制通道限额。
enum class Lane {
  Control,    // 由 Scene 分片处理、需要返回终态的控制请求。
  Input,      // 分片按步收取的连续控制输入和独立排队的离散动作。
  Result,     // 计算线程回投给 Scene 分片、等待校验的结果。
  Background,  // Scene 分片派发给计算线程的只读任务。
  Skill,       // 战斗意图，独立于快照和经济队列。
  Mining       // 业务取证、结果安装和观察。
};

// 一次投递的即时结果。消息入队后仍要等待消费者处理。
enum class Admission {
  Accepted,     // 新增了一条待处理消息。
  Merged,       // 新输入已替换同一绑定、同一计划步的旧输入。
  Full,         // 超过该绑定或消息通道的条数或字节上限。
  Stale,        // 输入不属于已安装的绑定，或提交的序号已经过时。
  Expired,      // 投递时已达到队列年龄上限或输入有效期。
  Invalid,      // 创建时间在未来，或绑定、输入序号、计算函数无效。
  Closed,       // 邮箱已关闭投递入口。
  UnknownSpace  // 路由时找不到目标 Space，消息尚未到达邮箱。
};

// 返回投递结果在日志中使用的名称，例如 "accepted" 或 "full"。
const char* Name(Admission admission);

// 由场景模块解释的进程内数据，自持有内存，可随消息跨线程转移。
using Bytes = std::vector<std::byte>;

// 同一绑定的较新输入可替换旧输入，载荷包含完整的连续控制状态。
struct ControlInput {
  EntityBinding m_binding;  // 输入对应的实体、生命周期代次与会话代次。
  Id m_seq;                 // 当前绑定内递增的输入序号，从正数开始。
  Bytes m_state;            // 由生产者编码、场景模块解释的完整状态。
  TimePoint m_validUntil;   // 单调时钟截止点，到达此刻就停止沿用输入。
  Id m_ownerEpoch = INITIAL_SPACE_OWNER_EPOCH;  // 网关受理时的承载代次。
  Tick m_commandTick = 0;         // 发送方估计的场景步号。本机直接投递可不指定。
  std::uint32_t m_commandMs = 0;  // 从该步边界起经过的毫秒。
};

// 连续输入在 Scene 提交或队列中终止的原因。
enum class InputResult {
  Applied,     // 本步采纳并已发布快照。
  Expired,     // 本步处理了已过期输入。
  Stale,       // 绑定或序号已经失效。
  Superseded,  // 在队列中已被较新输入覆盖。
  Cancelled,   // 停机清理了仍在排队的输入。
  Invalid,     // 模拟模块拒绝无法解释或不满足规则的输入。
  Busy         // Scene 暂无在途动作名额，调用方可按原号重试。
};

// 仅做有界非阻塞投递。Tick 为零表示消息在 Scene 采样前即已结束。
using InputReply = std::function<void(InputResult, Tick)>;

// 一个离散动作在 Scene 的终态，重试可以返回原先的权威提交步。
struct CombatReceipt {
  InputResult m_result = InputResult::Invalid;  // 本次请求的执行结果。
  Tick m_tick = 0;                              // 产生该结果的服务器 Tick。
};

// 在锁外通知输入终态。调用方的通知失败不会中断已经完成的入队或提交。
void NotifyInput(const InputReply& reply, InputResult result,
                 Tick tick) noexcept;

// 已受理的控制请求最终向发起方报告的处理结果。
enum class RequestStatus {
  Completed,      // 请求已处理。实体绑定在回执对应的发布点可用。
  Expired,        // 请求被取出时已达到队列年龄上限。
  StaleBinding,   // 请求的实体或会话代次已被更新。
  Cancelled,      // 关闭期间，仍在排队的请求被取消。
  UnknownEntity,  // 模拟模块无法在给定或配置的出生点绑定实体。
  Unavailable     // 此承载不能确认可用绑定；调用方按原身份查询或重试。
};

// 要求 Scene 分片确认处理状态的控制请求，每个请求有独立回执。
struct Inspect {
  Id m_requestId;                       // 关联请求和处理日志的标识。
  std::promise<RequestStatus> m_reply;  // 向发起方的 future 写入终态。
};

// 可信的本地控制请求，由 Scene 分片安装绑定并向发起方确认终态。
struct BindEntity {
  EntityBinding m_binding;              // 要安装的实体和控制会话代次。
  std::promise<RequestStatus> m_reply;  // 返回完成、陈旧、过期或取消。
  // 带路由的调用必须给出取得席位时的承载代次。本机调用可省略。
  std::optional<Id> m_ownerEpoch{};
  // 可信入场方选定的出生位置（米）；仅创建新的实体生命周期时使用。
  std::optional<Position> m_spawn{};
  FootState m_stance{};  // 可信存档的身体朝向与静止姿态，新角色使用默认站姿。
};

// 计算函数只接收任务自有的只读快照，返回独立的结果数据。
using ComputeFunction = Bytes (*)(std::span<const std::byte> snapshot);

// 由固定版本资源支持的只读查询。所有在途任务完成前共享持有同一实例。
class ResourceQuery {
 public:
  // 最后一个场景或任务释放引用后回收只读资源。
  virtual ~ResourceQuery() = default;
  // 在计算线程上读取快照，不访问权威分片或其他任务的工作内存。
  virtual Bytes compute(std::span<const std::byte> snapshot) const = 0;
};

// 队列条目只拥有固定大小的函数指针或资源引用，以及独立计费的快照。
using QueryFunction =
    std::variant<ComputeFunction, std::shared_ptr<const ResourceQuery>>;

// 标识一次快照计算的来源，用于阻止旧结果写入当前场景或新实体。
struct WorkKey {
  SpaceId m_space;  // 生成快照的 Space。
  Id m_ownerEpoch;  // 派发时该 Space 的承载代次。
  Tick m_tick;      // 快照所属的服务器模拟步。
  Id m_stage;       // 派发任务的模拟阶段。
  Id m_version;     // 计算所依据的实体状态版本。
  Id m_entity;      // 参与计算的实体标识。
  Id m_generation;  // 派发时该实体的生命周期代次。

  Id m_resourceVersion = 0;  // 查询固定的地图资源版本，零表示无地图依赖。

  // 逐字段比较任务身份，提交方据此识别待提交的那次计算。
  bool operator==(const WorkKey&) const = default;
};

// 发给计算线程的只读任务，包含完成计算所需的数据副本。
struct Work {
  WorkKey m_key;              // 任务身份，将原样带回结果。
  Bytes m_snapshot;           // 派发时复制或移交的只读阶段数据。
  QueryFunction m_compute;    // 计算线程在快照上执行的只读查询。
};

// 计算线程回投的候选结果，由所属 Scene 分片决定能否提交。
struct WorkResult {
  WorkKey m_key;   // 被计算的原任务身份。
  Bytes m_output;  // 等待场景分片提交的计算输出。
};

// 在快照上执行任务指定的计算，并保留全部原任务身份。
WorkResult Compute(const Work& work);

// 由分片处理的一次集群管理请求。
struct SpaceManagement;

// 消息的实际类型决定入队通道；绑定与查询共用控制预算。
using Payload =
    std::variant<Inspect, BindEntity, ControlInput, CombatAction, WorkResult,
                 Work, std::shared_ptr<SpaceManagement>>;

// 跨线程投递的一条值消息；目标 Space 由投递时选中的邮箱确定。
struct Message {
  Id m_source;          // 来源标识，同一通道按此标识分配取件配额。
  TimePoint m_created;  // 单调时钟上的创建时刻，用于计算年龄和筛选批次。
  Payload m_payload;    // 消费者要处理的请求、输入、结果或任务。
  std::string m_trace;  // 可选跟踪标识，用于关联投递与处理日志。
  InputReply m_inputReply{};  // 可选输入回执，不随持续控制状态保存。

  // 返回计入队列预算的字节数，包括消息对象以及跟踪串和载荷的容量。
  std::size_t bytes() const;
};

// 从邮箱取出的一项，消费者根据过期标志选择完成、停止输入或丢弃。
struct Delivery {
  Message m_message;  // 已从队列移交给消费者的消息。
  bool m_expired;     // 在本次取件的 now 时刻已达到年龄上限或输入截止点。
};

// 单个通道的观测值，包括当前占用和从创建起累计的事件次数。
struct QueueStats {
  std::size_t m_entries = 0;   // 当前排队条数。
  std::size_t m_bytes = 0;     // 当前排队消息占用的预算字节数。
  Milliseconds m_oldestAge{};  // 当前最老消息的年龄，空队列为零。
  Id m_merged = 0;             // 较新输入成功覆盖待处理输入的次数。
  Id m_rejected = 0;           // 邮箱拒绝投递的总次数。
  Id m_expired = 0;            // 出队时被标为过期的消息总数。
  std::size_t m_peak = 0;      // 本邮箱生存期内普通队列的最高待取条数。

  // 按 Admission 原因累计的投递拒绝次数。
  std::array<Id, static_cast<std::size_t>(Admission::UnknownSpace) + 1>
      m_rejections{};

  // 查询给定原因的拒绝次数，例如队列满或输入序号陈旧。
  Id rejectedFor(Admission reason) const {
    return m_rejections[static_cast<std::size_t>(reason)];
  }
};

// 一个 Space 的线程间消息队列。生产者按 Space 投递，Scene 分片和
// 计算线程各自消费对应通道。游戏内的玩家邮件由 MailService 负责。
class Mailbox {
 public:
  // 用四个通道各自的预算创建一个可以立即接收消息的空邮箱。
  explicit Mailbox(Budgets budgets);

  // 仅分片可安装控制绑定。保留未变化的输入，锁外通知已失效的请求。
  // next_tick 和 next_input_tick 是首个未读步的截止点与编号。零代次关闭控制。
  void setInputBindings(Id epoch, TimePoint next_tick,
                        std::span<const EntityBinding> bindings,
                        Tick next_input_tick);

  // 按通道加锁后确定可写时间。显式传入单调时刻时使用调用方的时钟。
  Admission post(Message message, std::optional<TimePoint> at = {});

  // 普通队列按来源限额取件。连续输入只取本步候选，每个绑定的候选
  // 连续排列，由分片在当前控制权限下选出至多一条。
  // 过期项也随批次返回，以 now 判定是否过期。
  std::vector<Delivery> take(Lane lane, TimePoint now, TimePoint cutoff);

  // 仅供本场决定是否提前结束分区等待。取件仍须经过控制屏障。
  bool hasSkill() const;

  // 首条未受交接阻塞的技能的目标时刻。本轮采样后入队的留给下一轮。
  std::optional<TimePoint> firstSkill(TimePoint now) const;

  // 在输入锁下查询完整的可控绑定，不能由客户端声明自己的额度。
  std::size_t skillAllowance(Id epoch, EntityBinding binding) const;

  // 返回 lane 在 now 时刻的占用、最老消息年龄与累计计数的副本。
  QueueStats stats(Lane lane, TimePoint now) const;

  // 关闭后续投递，已排队消息仍可取出或取消。
  void close();

  // 清空所有通道，向待处理控制请求回复 Cancelled，返回清除的总条数。
  std::size_t cancelRemaining();

 private:
  // 裁定与作业各自引用控制通道参数，技能另有每绑定保留量。
  const QueueBudget& budget(Lane lane) const;

  // 技能和作业收取前检查控制权。返回 false 表示全场等待。
  bool available(std::unordered_set<Id>& blocked) const;

  // 单个通道的排队消息与计数，由邮箱的互斥锁保护。
  struct Queue {
    std::deque<Message> m_items;  // 待取消息按入队顺序排列，合并时原位替换。
    QueueStats m_stats;           // 预算占用字节与事件计数，随入队和出队更新。
  };

  // 记录可用于模拟的计划步。消息的原始创建时间仍用于检查队列年龄。
  struct InputSample {
    TimePoint m_cutoff;  // 按指令帧和同绑定序号确定的未读步截止点。
    Message m_message;   // 原始输入、追踪信息和唯一的终态回执。
  };

  // 模拟分片设置受控实体的代次。生产者只能写入已有绑定的待选状态。
  struct PendingInputs {
    EntityBinding m_binding{};           // 已安装的实体、生命和会话代次。
    std::vector<InputSample> m_items{};  // 有界的待选状态，按计划步收取。
    std::size_t m_bytes = 0;             // 仅此绑定占用的消息字节。
  };

  // 按尚未取件的首个截止点划分模拟步，恰好落在步界上的输入归入该步。
  TimePoint inputCutoff(TimePoint target) const;

  // 在输入锁内取出符合本步计划的状态，分片解锁后再校验实际控制权。
  void takeInputs(std::vector<Delivery>& deliveries, TimePoint now,
                  TimePoint cutoff);

  // 下列状态由 Lane::Input 的锁保护，禁止接收线程访问分片实体。
  Id m_inputEpoch = 0;                  // 允许写入控制状态的场景归属代次。
  TimePoint m_nextInput{};              // 尚未读取的首个计划步截止时刻。
  Tick m_nextInputTick = 0;             // 与 m_nextInput 对应的场景步号。
  std::map<Id, PendingInputs> m_inputs;  // 每个已绑定实体独立占用额度。

  Budgets m_budgets;              // 各通道的容量、最大年龄和来源配额。
  SkillBudget m_skills;           // 技能通道锁保护，保留量按实际在途分配。
  static constexpr std::size_t LANES = 6;
  mutable std::array<std::mutex, LANES> m_locks;  // 每通道单独加锁。
  std::array<Queue, LANES> m_queues;  // 各通道独立的队列，按 Lane 下标访问。
  std::atomic_size_t m_barriers{};  // 仍待处理的控制权或交接消息数量。
  bool m_closed = false;          // 为真时，后续 post 返回 Closed。
};

}  // namespace pop
