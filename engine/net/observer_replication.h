// 按公网观察连接保存实体块的可见代次、已发送基线和安装确认。
#pragma once

#include <google/protobuf/repeated_field.h>

#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <tuple>

#include "engine/net/transport.h"
#include "engine/scene/observer_view.h"
#include "realtime.pb.h"

namespace pop {

// 已验证观察连接本次提交的回执；在途查询仅持有复制所需的字段。
struct ReplicationRequest {
  Id m_queryId;  // 发起连接内用于关联此次采样的标识。
  // 已安装的实体块水位以及需要重建的基线。
  google::protobuf::RepeatedPtrField<wire::BlockFeedback> m_feedback;
  Id m_focus = 0;            // 观察者要求升档的可见目标，零表示清除。
  Id m_focusGeneration = 0;  // 仅匹配当前可见的同一生命周期。
};

// 一个观察连接的复制水位；由状态通道的接收线程串行使用。
class ObserverReplication {
 public:
  // 绑定当前物理连接的受控实体；隔离观察端可省略。
  explicit ObserverReplication(EntityBinding owner = {}) : m_owner(owner) {}

  // 网络输入线程仅在本代本人完整基线收到有效确认后开放连续控制。
  bool controlReady() const { return m_controlReady.load(); }

  // 采样控制使用可靠流的递增请求号，重复请求仅确认一次。
  void configureStream(const ReplicationRequest& request);

  // 新连接主动订阅后，其后续反馈只更新水位和关注目标。
  bool streaming() const { return m_streaming.load(); }

  // 只有已排入本绑定可靠流的事件才推进取件位置。
  Id combatAfter() const { return m_combatAfter.load(); }

  // 根据已发布的可见集合生成可靠创建、移除和可替换的位姿增量。
  void publish(const ReplicationRequest& request,
               const wire::ObserverView& view, const SendFrame& send,
               const NetLimits* stream_limits = nullptr);

 private:
  // 保存每个实体最近的完整基线，移除后等待该可见代次的确认。
  struct Slot {
    wire::VisiblePose m_base;     // 已发送的完整绝对姿态。
    Id m_visibility = 0;          // 最近一次进入视野的序号。
    Id m_snapshot = 0;            // 基线或移除的快照号。
    Tick m_baseTick = 0;          // 缓存基线的实际采样步，重发沿用。
    bool m_sent = false;          // 本基线或移除已在原物理连接可靠排队。
    bool m_installed = false;     // 接收端已确认基线。
    bool m_removed = false;       // 此代实体已离开视野。
    bool m_priority = false;      // 本人、近身、瞄准及来袭每步优先更新。
    bool m_fine = false;          // 最近制备的基线或增量所属精度档。
    double m_health = 0;          // 最新采样生命，用于识别死亡状态边界。
    bool m_deathPending = false;  // 最近采样的死亡待确认状态。
    Tick m_seen = 0;      // 当前可见代次首步，保障初次建场的发送公平性。
    Tick m_lastSent = 0;  // 该块最近实际排入传输的采样步。
  };

  // 应用此前回复的确认；请求重建时使对应基线失效。
  void acceptFeedback(const ReplicationRequest& request);

  // 事件独立于姿态替换和降频策略，任一事件无法入队时下一次从此处续取。
  void publishCombat(const wire::ObserverView& view, const SendFrame& send);

  // 对已授权 AOI 和来袭公告分档，生成有限数量的可靠生命周期与位姿帧。
  void publishStream(const wire::ObserverView& view, const SendFrame& send,
                     const NetLimits& limits);

  const EntityBinding m_owner;             // 本连接取得的实体代次和会话代次。
  std::atomic_bool m_controlReady{false};  // 网络线程读取，复制线程发布。
  std::atomic_bool m_streaming{false};     // 首次安装持续复制后置位。
  std::atomic<Id> m_combatAfter{};         // 本连接已入可靠队列的连续事件位置。
  std::mutex m_mutex;                      // 串行化可靠反馈与场景采样的提交。
  Id m_controlId = 0;                      // 最近安装的持续复制控制请求号。
  Id m_focus = 0;                          // 客户端当前关注的目标身份。
  Id m_focusGeneration = 0;                // 关注目标的生命周期。
  Tick m_lastOrdinary = 0;                 // 上次普通位姿发送机会的权威步。
  using WarningKey = std::tuple<Id, Id, Id>;  // 来源、生命周期与动作号。
  std::set<WarningKey> m_warnings;  // 当前威胁窗口内已经可靠投递的公告。
  bool m_warnedOverflow = false;    // 当前过载窗口已发保底预警。
  Tick m_lastReport = 0;            // 最近一次输出观察者统计的模拟步。
  std::size_t m_periodBytes = 0;    // 本统计窗口入队的应用信封字节。
  std::map<Id, Slot> m_slots;       // 仅此连接的可见块及尚未确认的移除。
  Tick m_tick = 0;                  // 已处理的最新场景采样步。
  Id m_sequence = 0;                // 本连接分配的可见性和快照编号。
};

// 返回空批次或失败状态，可靠交付以便驱动决定下一次查询。
void ReplyReplicaStatus(const SendFrame& send, Id query, SpaceId space,
                        wire::StateStatus status, Tick tick = 0);

}  // namespace pop
