// 以物理连接为边界管理认证和角色路由，后台线程负责可能阻塞的会话 RPC。
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <tuple>

#include "engine/net/gateway_sessions.h"
#include "engine/net/gateway_worker_link.h"

namespace pop {

// 一次成功安装的场景路由与连接私有的复制水位。
struct GatewayAvatar {
  Id m_character;                             // 由 Player 校验归属的角色。
  SceneRoute m_route;                         // 当前绑定和已登记的承载代次。
  std::shared_ptr<GatewayWorkerLink> m_link;  // 该承载共享的两条连接。
  std::shared_ptr<ObserverReplication> m_observer;  // 本次安装独有的基线。
  std::shared_ptr<RealtimeEndpoint> m_realtime{};   // 当前承载的受信入口。
};

// 一条物理连接独占本对象，迟到应答只可通过原连接的弱引用投递。
struct GatewayPeer {
  std::mutex m_mutex;      // 保护身份、路由与同连接在途请求的状态。
  std::string m_identity;  // 后台生成的随机连接身份，跨进程调用保持稳定。
  Id m_account = 0;        // 票据消费成功后设置一次。
  Id m_selected = 0;       // 当前连接已经由 Player 校验的角色身份。
  Id m_epoch = 0;          // 已选角色或已激活 Avatar 的持久会话代次。
  bool m_pending = false;  // 此连接已经有一个会话流程正在排队或执行。
  bool m_revoked = false;  // 本网关已在另一物理连接安装更新代次。
  std::shared_ptr<GatewayAvatar> m_avatar;  // 当前已安装的角色路由。
  // 只在 m_mutex 下更新。请求号由客户端随机生成，不表示本连接内的发送次序。
  Id m_miningSequence = 0;
  Id m_miningReplied = 0;
};

// 将回送限定在原路由。被取代连接只允许读取它此前发起的输入的执行结果。
SendFrame BoundReply(const std::shared_ptr<GatewayPeer>& peer,
                     const std::shared_ptr<GatewayAvatar>& avatar,
                     SendFrame reply, bool input_receipt = false);

// 接入队列按条数、字节与等待时间设限。控制线程独占 Worker 连接缓存和角色索引。
class GatewayAdmission {
 public:
  // 内部 RPC、Worker 端点建连和空闲连接回收均在后台线程进行。
  GatewayAdmission(const GatewayNetwork& config, NetLimits limits,
                   std::shared_ptr<GatewaySessionService> service);

  // 解码可靠命令并尝试入队，立即拒绝无效帧、错误通道和同连接并发操作。
  void submit(const wire::Envelope& frame,
              const std::shared_ptr<GatewayPeer>& peer, bool reliable,
              SendFrame reply);

 private:
  // 有界后台队列的一项。物理连接关闭后未开始处理的请求自动失效。
  struct Command {
    wire::MessageType m_operation{};    // 认证、首次入场或重连。
    Id m_request = 0;                   // 客户端请求标识。
    Id m_character = 0;                 // 本次选定角色。
    SpaceId m_space = 0;                // 请求的目标场景。
    Id m_match = 0;                     // 匹配首次入场的原组局号。
    std::string m_ticket;               // 仅认证命令持有的短期票据。
    std::weak_ptr<GatewayPeer> m_peer;  // 原始连接生命周期。
    SendFrame m_reply;                  // 向原物理连接可靠回送。
    TimePoint m_deadline;               // 尚未开始 RPC 时的受理期限。
  };

  // 缓存记录保留路由共享通道，只有最后一个会话释放后才允许回收。
  struct WorkerEntry {
    std::shared_ptr<GatewayWorkerLink> m_link;  // 已启动拨号的输入和状态通道。
    TimePoint m_lastUse;                        // 最后一次请求安装的时刻。
  };

  // 等候有界队列的新工作，空闲期间定期回收无人引用的 Worker 长连接。
  void run(std::stop_token stop);
  // 通过服务端认证和选角入口处理一项命令，原连接消失后放弃安装。
  void process(const Command& command);
  // 在每次安装时同时隔离本进程内先前持有同角色的物理连接。
  void install(const Command& command, const EnterResult& result,
               std::shared_ptr<GatewayWorkerLink> link);
  // 按已验证实例与端点复用通道；预算用尽且还在使用时返回空。
  std::shared_ptr<GatewayWorkerLink> linkFor(const SceneRoute& route);
  // 回收超过等待预算的空闲通道及已关闭连接的弱引用。
  void collect(TimePoint now);

  // 在接入线程持有最后一次已获准的可控路由，不延长物理连接寿命。
  struct Watch {
    PresenceCall m_call;               // 该角色有效路由及不可延长的首次截止。
    std::weak_ptr<GatewayPeer> m_peer;  // 物理连接结束后失效。
    SendFrame m_notify{};  // 弱引用到原连接的可靠下行。
    bool m_held = false;               // 失联已在原场生效。
    bool m_recovering = false;         // 等待本人新基线和场景解除保护。
    bool m_leaving = false;            // 已确认意图，等待正式离场结果。
    // 本次绑定独有的首次状态请求。交接、更换连接后，旧回调只写旧状态。
    enum class Load { Pending, Loading, Installed };
    std::shared_ptr<std::atomic<Load>> m_load =
        std::make_shared<std::atomic<Load>>(Load::Pending);
    TimePoint m_retry{};  // 失败时限制本角色再次请求初始投影的频率。

  };

  // 轮询连接生命周期与本人基线，不依赖客户端声明恢复或断开。
  void updatePresence();
  // 席位和资产写权已就绪，通知当前场景安装生命、装备与补给。
  void loadActor(Watch& watch, const std::shared_ptr<GatewayPeer>& peer);
  // 开发实例的本机请求文件由部署账号创建，游戏协议不提供切线按钮。
  void dispatchTruck();
  TimePoint m_nextDispatch{};  // 避免每条命令都检查文件系统。

  std::map<Id, Watch> m_watches;  // 仅在接入线程使用，按角色关联失联事件。
  GatewayNetwork m_config;                           // 内网通道信任配置。
  NetLimits m_limits;                                // 队列、连接和等待预算。
  std::shared_ptr<GatewaySessionService> m_service;  // 受控 mTLS 客户端。
  std::map<std::tuple<std::string, std::string, std::uint16_t>, WorkerEntry>
      m_links;                                        // 按 Worker 实例复用。
  std::map<Id, std::weak_ptr<GatewayPeer>> m_owners;  // 本进程最新角色绑定。
  std::mutex m_mutex;                                 // 保护队列和占用预算。
  std::condition_variable_any m_wake;  // 新命令和停机时唤醒后台线程。
  std::deque<Command> m_queue;         // 未受理的会话命令。
  std::size_t m_bytes = 0;             // 入队记录和票据占用的预算。
  std::jthread m_thread;               // 先停止后台任务再回收通道。
};

}  // namespace pop
