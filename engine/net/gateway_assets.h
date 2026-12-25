// 分流可信角色的技能、作业、资产与后台快照，网络回调只做校验和有界入队。
#pragma once

#include <array>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "engine/net/gateway_admission.h"
#include "engine/runtime/skill_budget.h"

namespace pop {

// 技能、快照和主动业务各自拥有有界队列，只有主动业务使用同步 RPC 席位。
class GatewayAssets {
 public:
  // 业务适配器与队列一同存活，限额沿用网关部署设置。
  GatewayAssets(NetLimits limits,
                std::shared_ptr<GatewaySessionService> service);
  ~GatewayAssets();
  // 在原连接上校验可靠通道、当前角色和请求字段，再向角色分片投递。
  void submit(const wire::Envelope& frame,
              const std::shared_ptr<GatewayPeer>& peer, bool reliable,
              SendFrame reply);

 private:
  // 旧会话与旧承载只占用自己的在途资格，不能挡住重连后的新绑定。
  using Binding = SkillBudget::Binding;

  // 角色与会话信息来自网关已授权的绑定，全程持有值副本。
  struct Command {
    AssetRequest m_request;  // 可信身份和首次发送的业务参数。
    SpaceId m_space;         // 道具预期生效的 Space。
    Id m_generation;         // 道具目标 Avatar 的生命周期。
    bool m_itemUse;          // 操作域为消耗品或购买。
    bool m_query;            // 此操作是否只查询原事务。
    TimePoint m_deadline;    // 尚未受理时的单调时钟截止点。
    PresenceCall m_trade{};  // 技能和作业使用可信场景身份及原始业务参数。
    SendFrame m_reply;       // 仅向原物理连接投递的可靠结果。
    std::shared_ptr<RealtimeEndpoint> m_realtime{};  // 仅技能与观察持有。

    TimePoint m_received{};    // 演练采样，收到可靠请求的网关单调时刻。
    TimePoint m_bound{};       // 取得已认证的当前身份和路由。
    TimePoint m_dispatched{};  // 技能分发线程开始投递 RPC。
    int m_channelReady = -1;   // 仅在演练中采样对应通道的就绪状态。
    Id m_attempt = 0;          // 发起连接的本次发送号，同原号重发时会变化。
    SkillBudget::Permit m_permit{};  // 技能从入队到最终回调持续占用同一份额度。

    // 不同操作域必须使用同一个在途角色键。
    Id character() const {
      return IsGameplayEvent(m_trade.m_event) ? m_trade.m_character
                                             : m_request.m_character;
    }

    // 只根据授权的服务器路由区分同一角色的不同控制代次。
    Binding binding() const {
      const auto& route = m_trade.m_route;
      const auto& target = route.m_target.m_binding;
      return {m_space, route.m_ownerEpoch, target.m_entity, target.m_generation,
              target.m_sessionEpoch};
    }
  };
  // 预留完整上行载荷，快照替换时沿用原额度。
  static constexpr std::size_t MAX_GAMEPLAY_PAYLOAD_BYTES = 176;
  static constexpr std::size_t GAMEPLAY_COMMAND_BYTES =
      sizeof(Command) + MAX_GAMEPLAY_PAYLOAD_BYTES;

  // 独立分发技能或观察。条目配额覆盖等待与在途 RPC，同角色按该通道顺序提交。
  class Dispatch {
   public:
    // 技能与作业取消按绑定保留额度，快照可合并，原单查询独立排队。
    enum class Channel { Skill, Snapshot, Query };
    // 一个分发线程只负责启动异步 RPC，不等待响应或业务结果。
    Dispatch(NetLimits limits, Channel channel, const char* trace = nullptr);
    // 等待已发起的 RPC 归还回调持有的引用。
    ~Dispatch();
    // 对未开始的观察允许合并，动作队满时显式通知查询原单。
    void submit(Command command);

   private:
    // 选择下一名没有在途请求的角色。
    void run(std::stop_token stop);
    // 已经进入同一有序邮箱，下一技能可投递，无需等待上一意图的规则判定。
    void decided(const Command& command);
    // 交还在途配额，响应仅送原连接。
    void complete(Command& command, wire::SessionResult result);
    // 回送现场结果，独立演练记录从收到命令到交给可靠流的耗时。
    void respond(const Command& command, wire::SessionResult result);

    // 同一网关进程的单调微秒。入队不代表客户端已收到。
    struct Sample {
      Id m_character;        // 受信角色号。
      Id m_request;          // 原请求号。
      int m_op;              // 操作。
      int m_kind;            // 0 作业取消，1 起手，2 松手，3 撤回。
      int64_t m_received;    // 收到上行帧。
      int64_t m_sent;        // 可靠发送队列返回。
      bool m_queued;         // 是否接受回包。
      int m_ok;              // 场景结果，-1 表示未知。
      int64_t m_bound;       // 解析和取得绑定完成。
      int64_t m_dispatched;  // 开始提交 RPC，未提交时为零。
      int64_t m_returned;    // 收到响应或本地确定没有结果。
      int m_channelReady;    // 1 已就绪，0 未就绪，-1 未观测。
      Id m_intent;           // 当前控制绑定的战斗意图序号。
      Id m_attempt;          // 本次网关收件号，同号重发有新收件号。
      Id m_parent;           // 指定的前招原号。
    };
    const char* m_trace;            // 演练时指定，关闭分发器后输出。
    std::vector<Sample> m_samples;  // 仅技能分发器采样，有界且不写热路径磁盘。

    NetLimits m_limits;                   // 本队列的独立条数和字节预算。
    bool m_snapshots;                     // 仅这个通道可合并未执行的观察。
    std::optional<SkillBudget> m_skillBudget;  // 只在技能通道按绑定计费。
    std::mutex m_mutex;                   // 保护排队命令、身份和配额。
    std::condition_variable_any m_wake;   // 等待提交、完成或退出。
    std::deque<Command> m_pending;         // 尚未发出的意图。
    std::map<Binding, const Command*> m_active;  // 尚未判定的同绑定命令。
    std::size_t m_outstanding = 0;  // 所有已启动而未收最终响应的调用数。
    std::jthread m_thread;                // 分发线程。
  };

  // 业务线程只处理非战斗写入、查询和资产操作。
  void run(std::stop_token stop, std::size_t slot);

  NetLimits m_limits;  // 本队列的条目、字节及时间限额。
  std::shared_ptr<GatewaySessionService>
      m_service;                       // 部署的 mTLS Player 客户端。
  std::mutex m_mutex;                  // 保护待受理命令。
  std::condition_variable_any m_wake;  // 收件和退出唤醒业务线程。
  std::deque<Command> m_pending;       // 等待 Player RPC 的命令。
  static constexpr std::size_t BUSINESS_SEATS = 4;
  std::array<Id, BUSINESS_SEATS> m_active{};  // 业务写入保持同角色串行。
  std::array<std::jthread, BUSINESS_SEATS> m_threads;  // 业务 RPC 后台线程。
  std::unique_ptr<Dispatch> m_skills;  // 入场时建立的实时决策通道。
  std::unique_ptr<Dispatch> m_views;   // 独立读取现场视图。
  std::unique_ptr<Dispatch> m_queries;  // 内存或业务原单查询。
};

}  // namespace pop
