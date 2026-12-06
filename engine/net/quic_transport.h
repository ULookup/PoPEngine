// 为 Gateway 建立 MsQuic 公网数据报入口和双向业务所需的两条单向可靠流。
#pragma once

#include <functional>
#include <memory>

#include "engine/net/transport.h"

namespace pop {

// 标识公网 QUIC 入站载荷的交付方式，便于 Gateway 检查消息类别。
enum class QuicChannel {
  Datagram,  // 独立数据报，受路径载荷预算限制。
  Chat,      // 客户端发起的双向可靠频道流，可承载主动消息。
  Stream     // 有序可靠流，按长度前缀划分消息。
};

// 每个物理连接保留一份回调，可靠和可替换通道共享观察者及绑定。
using ReceiveQuicFrame = std::function<void(WireBytes, SendFrame, QuicChannel)>;

// 在指定 IP 和 UDP 端口监听；析构时停止接受连接并等待全部回调结束。
std::unique_ptr<NetworkListener> StartQuicListener(Endpoint endpoint,
                                                   TlsFiles files,
                                                   NetLimits limits,
                                                   ReceiveQuicFrame receive);

}  // namespace pop
