// 按公网观察连接保存实体块的可见代次、已发送基线和安装确认。
#pragma once

#include <google/protobuf/repeated_field.h>

#include <atomic>
#include <map>

#include "engine/net/transport.h"
#include "engine/scene/observer_view.h"
#include "realtime.pb.h"

namespace pop {

// 已验证观察连接本次提交的回执；在途查询仅持有复制所需的字段。
struct ReplicationRequest {
  Id m_queryId;  // 发起连接内用于关联此次采样的标识。
  // 已安装的实体块水位以及需要重建的基线。
  google::protobuf::RepeatedPtrField<wire::BlockFeedback> m_feedback;
};

// 一个观察连接的复制水位；由状态通道的接收线程串行使用。
class ObserverReplication {
 public:
  // 绑定当前物理连接的受控实体；隔离观察端可省略。
  explicit ObserverReplication(EntityBinding owner = {}) : m_owner(owner) {}

  // 网络输入线程仅在本代本人完整基线收到有效确认后开放连续控制。
  bool controlReady() const { return m_controlReady.load(); }

  // 根据已发布的可见集合生成可靠创建、移除和可替换的位姿增量。
  void publish(const ReplicationRequest& request,
               const wire::ObserverView& view, const SendFrame& send);

 private:
  // 保存每个实体最近的完整基线，移除后等待该可见代次的确认。
  struct Slot {
    wire::VisiblePose m_base;  // 已发送的完整绝对姿态。
    Id m_visibility = 0;       // 最近一次进入视野的序号。
    Id m_snapshot = 0;         // 基线或移除的快照号。
    Tick m_baseTick = 0;       // 缓存基线的实际采样步，重发沿用。
    bool m_sent = false;       // 本基线或移除已在原物理连接可靠排队。
    bool m_installed = false;  // 接收端已确认基线。
    bool m_removed = false;    // 此代实体已离开视野。
  };

  // 应用此前回复的确认；请求重建时使对应基线失效。
  void acceptFeedback(const ReplicationRequest& request);

  const EntityBinding m_owner;             // 本连接取得的实体代次和会话代次。
  std::atomic_bool m_controlReady{false};  // 网络线程读取，复制线程发布。
  std::map<Id, Slot> m_slots;              // 仅此连接的可见块及尚未确认的移除。
  Tick m_tick = 0;                         // 已处理的最新场景采样步。
  Id m_sequence = 0;                       // 本连接分配的可见性和快照编号。
};

// 返回空批次或失败状态，可靠交付以便驱动决定下一次查询。
void ReplyReplicaStatus(const SendFrame& send, Id query, SpaceId space,
                        wire::StateStatus status, Tick tick = 0);

}  // namespace pop
