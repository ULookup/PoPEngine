// 通过独立状态连接读取 Scene 已发布的统计和可信观察者视野。
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "engine/net/pending_replies.h"
#include "engine/net/settings.h"
#include "realtime.pb.h"

namespace pop {

class GameWorker;
class ObserverReplication;
class ObserverPageBudget;
struct ReplicationRequest;

// 网关持有一条专用 mTLS 连接，按内网请求号将采样结果送回原观察连接。
class StateChannel {
 public:
  // 回收通道及其所有在途查询。
  virtual ~StateChannel() = default;

  // 在会话线程上等待状态通道握手，供首次入场安装路由。
  virtual bool waitReady(TimePoint deadline) = 0;

  // 为已验证身份查询其 Space；query_id 由调用连接解释。
  virtual void query(Id query_id, const SceneRoute& route, SendFrame reply) = 0;

  // 按可信绑定获取同一 Tick 的 AOI 采样，回到原连接上推进确认水位。
  virtual void replicate(ReplicationRequest request, const SceneRoute& route,
                         std::shared_ptr<ObserverReplication> observer,
                         SendFrame reply) = 0;

  // 在已绑定连接上安装或更新持续复制，连接释放后自动回收采样任务。
  virtual void subscribe(ReplicationRequest request, const SceneRoute& route,
                         std::shared_ptr<ObserverReplication> observer,
                         SendFrame reply) = 0;
};

// 建立普通状态专用连接和有界回送表，独立执行重连与超时处理。
std::unique_ptr<StateChannel> StartStateChannel(const GatewayNetwork& config,
                                                NetLimits limits);

// 装配一个在途观察查询的全部页。只向调用方交付完整快照或明确的失败状态。
ObserverReply AssembleObserverPages(
    ObserverReply complete, std::shared_ptr<ObserverPageBudget> budget = {});

// 向原观察连接返回无快照的查询结果，使用与状态数据相同的传输类别。
void ReplyStateStatus(const SendFrame& reply, Id query_id, SpaceId space,
                      wire::StateStatus status);

// 在 Worker 核对实例、承载代次及隔离身份，复制最近一次发布的快照。
void ServeStateQuery(const wire::Envelope& envelope,
                     const std::string& instance,
                     const std::optional<SceneBinding>& fixture,
                     const GameWorker& worker, const SendFrame& send);

// 在已认证的网关连接上按完整会话绑定读取已发布的观察视图。
void ServeObserverQuery(const wire::Envelope& envelope,
                        const std::string& instance, const GameWorker& worker,
                        const SendFrame& send);

}  // namespace pop
