// 为 Gateway 后台线程提供受控 Auth、Player 会话调用及其完成语义。
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

#include "engine/net/settings.h"
#include "godogs/foot_state.h"
#include "services/assets/assets.h"

namespace pop {
namespace wire {
class SessionResult;
}

// 网关仅根据可信路由建立事件，客户端不能自行触发断线保护。
struct PresenceCall {
  Presence m_event = Presence::Query;  // 认证、断开或基线事件。
  Id m_account = 0;                    // 消费票据获得的账号。
  Id m_character = 0;                  // 角色身份。
  SpaceId m_space = 0;                 // 所属场景。
  Id m_request = 0;                    // 离场或查询请求号。
  SceneRoute m_route{};                // 非查询事件必须有真实路由。
  std::int64_t m_deadline = 0;         // 首次断线绝对截止。
  std::string m_mining{};             // 可靠业务消息，外部不含角色路由。
};

namespace business {
class Request;
class Reply;
}  // namespace business

// 内部会话操作的完成状态，对端失败后由原操作标识关联重试。
enum class SessionStatus {
  Unknown,   // 无法确认最终结果。
  Ready,     // 操作成功且已取得可信返回字段。
  Rejected,  // 已确认请求无效或无权操作。
  Busy,      // 受理前触发容量或可用性限制。
  Retry      // 已有流程等待资源或重试，沿用原请求标识。
};

// Auth 对一份票据的消费结果，只在成功时提供权威账号标识。
struct TicketResult {
  SessionStatus m_status = SessionStatus::Unknown;  // 本次消费结论。
  Id m_account = 0;                                 // 通过认证的账号。
};

// 仅在成功入场后随实体绑定安装。连接、路由和授权代次由网关提供。
class RealtimeEndpoint {
 public:
  // 释放最后一个使用该目标的会话引用。
  virtual ~RealtimeEndpoint() = default;
  // 演练只观察实际技能通道当前状态。未知时不推断可用性，绝不据此改变调度。
  virtual std::optional<bool> skillReady() const { return std::nullopt; }
  // 发起非阻塞技能或观察 RPC，回调持有原物理连接的弱引用。
  virtual void send(const PresenceCall& call, TimePoint until,
                    std::function<void()> decided,
                    std::function<void(wire::SessionResult)> done) = 0;
};

// Player 在 Scene 完成实体绑定并发布该步后返回可信路由。
struct EnterResult {
  SessionStatus m_status = SessionStatus::Unknown;  // 接入流程完成状态。
  SceneRoute m_route{};                             // 已发布的实体与承载。
  Tick m_tick = 0;                                  // Scene 发布绑定的 Tick。
  std::shared_ptr<RealtimeEndpoint> m_realtime{};  // 本次入场的战斗端点。
};

// Gateway 持有此内部客户端；所有可能阻塞的 RPC 均在独立有界队列外执行。
class GatewaySessionService {
 public:
  // 释放内部身份认证及路由通道。
  virtual ~GatewaySessionService() = default;

  // 原子消费完整短期票据。调用者在回包前持有该视图。
  virtual TicketResult consume(std::string_view ticket) = 0;

  // 独立选角，返回是否确认绑定和角色分片提交的会话代次。
  virtual std::pair<SessionStatus, Id> select(Id account, Id character,
                                              Id request,
                                              std::string_view connection) = 0;

  // 核对当前物理连接的角色代次，在角色或公共业务执行域取得结果。
  virtual business::Reply publicCall(Id account, Id character, Id epoch,
                                     std::string_view connection,
                                     const business::Request& request) = 0;

  // 清理物理连接已结束的频道订阅，超时由订阅租期回收。
  virtual void disconnectChat(Id character, std::string_view connection) = 0;

  // 在可信账号下选角、预约和激活；同一请求重试保持参数和物理连接身份。
  virtual EnterResult enter(Id account, Id request_id, Id character,
                            SpaceId space, std::string_view connection,
                            bool reconnect, Id match_id) = 0;

  // 跨进程会话命令，仅在后台线程执行。
  virtual void presence(const PresenceCall&, wire::SessionResult&) {}

  // 通过角色分片的受控入口提交或查询一笔资产操作。
  virtual AssetResult asset(const AssetRequest& request, bool item_use,
                            bool query, SpaceId space, Id generation) = 0;
};

}  // namespace pop
