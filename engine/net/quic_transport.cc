// MsQuic 回调将可靠流帧和完整数据报交给 Gateway；每连接独立限制在途和待发字节。
#include "engine/net/quic_transport.h"

#include <msquic.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <list>
#include <mutex>
#include <stdexcept>
#include <utility>

#include "engine/net/quic_context.h"
#include "engine/net/stream_frame_reader.h"

namespace pop {
namespace {

// 保存一个待发包；MsQuic 完成发送前缓冲地址保持稳定。
struct Packet {
  std::optional<Id> m_key;  // 位姿替换键，独立收件通知和可靠回执均不使用。
  WireBytes m_bytes;        // 自有的线格式字节，可靠帧包含长度前缀。
  std::size_t m_extra = 0;  // 拼入同一缓冲的额外可靠帧数。
  QUIC_BUFFER m_buffer{};   // 数据报借用上述字节，直到发送回调才释放。
};

// 每条可靠流保持单个在途写入，数据报使用单独的窗口。
struct SendLane {
  std::list<Packet> m_queue;  // 在途节点仍计入原队列的字节和条数预算。
  // MsQuic 借用描述符和节点内的帧，二者均保持到这次 SEND_COMPLETE。
  static constexpr std::size_t MAX_BATCH_FRAMES = 16;
  std::array<QUIC_BUFFER, MAX_BATCH_FRAMES> m_buffers{};
  std::size_t m_extra = 0;  // 预拼帧仍按原数量占用连接预算。
  std::uint32_t m_inFlightFrames = 0;  // 唯一在途请求占用的连续队首节点数。
};

// 表示一条公网连接；回送入口只持有弱引用，关闭后无法误投给重连会话。
class Peer : public std::enable_shared_from_this<Peer> {
 public:
  // 借用所属注册的 API 和接收入口，连接预算在终止回调时归还。
  Peer(const QUIC_API_TABLE* api, HQUIC connection, const NetLimits& limits,
       const ReceiveQuicFrame& receive, std::atomic_size_t& active)
      : m_api(api),
        m_connection(connection),
        m_limits(limits),
        m_receive(receive),
        m_active(active) {}

  // 每条新连接获得一份强引用，等待 SHUTDOWN_COMPLETE 释放。
  static QUIC_STATUS QUIC_API OnConnection(HQUIC connection, void* context,
                                           QUIC_CONNECTION_EVENT* event) {
    auto* owner = static_cast<std::shared_ptr<Peer>*>(context);
    auto& peer = **owner;
    if (event->Type == QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE) {
      {
        std::lock_guard lock(peer.m_mutex);
        peer.m_closed = true;
        peer.m_connection = nullptr;
      }
      --peer.m_active;
      peer.m_api->ConnectionClose(connection);
      delete owner;
      return QUIC_STATUS_SUCCESS;
    }

    try {
      peer.onEvent(*event);
    } catch (...) {
      peer.abortConnection();
    }
    return QUIC_STATUS_SUCCESS;
  }

 private:
  // 在串行的连接回调中处理协商、输入和数据报发送完成。
  void onEvent(const QUIC_CONNECTION_EVENT& event) {
    switch (event.Type) {
      case QUIC_CONNECTION_EVENT_CONNECTED: {
        BOOLEAN enabled = FALSE;
        std::uint32_t length = sizeof(enabled);
        quic::Check(
            m_api->GetParam(m_connection, QUIC_PARAM_CONN_DATAGRAM_SEND_ENABLED,
                            &length, &enabled),
            "DATAGRAM capability");
        if (!enabled) {
          m_api->ConnectionShutdown(m_connection,
                                    QUIC_CONNECTION_SHUTDOWN_FLAG_NONE,
                                    quic::DATAGRAM_REQUIRED);
          break;
        }
        HQUIC stream = nullptr;
        quic::Check(m_api->StreamOpen(m_connection,
                                      QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL,
                                      OnStream, this, &stream),
                    "StreamOpen");
        const auto status =
            m_api->StreamStart(stream, QUIC_STREAM_START_FLAG_SHUTDOWN_ON_FAIL);
        if (QUIC_FAILED(status)) {
          m_api->StreamClose(stream);
          quic::Check(status, "StreamStart");
        }
        std::lock_guard lock(m_mutex);
        m_stream = stream;
        break;
      }
      case QUIC_CONNECTION_EVENT_DATAGRAM_STATE_CHANGED: {
        std::lock_guard lock(m_mutex);
        m_maxDatagram = event.DATAGRAM_STATE_CHANGED.SendEnabled
                            ? std::min<std::size_t>(
                                  quic::MAX_DATAGRAM_BYTES,
                                  event.DATAGRAM_STATE_CHANGED.MaxSendLength)
                            : 0;
        if (!m_states.empty() && m_stream) pumpDatagrams();
        break;
      }
      case QUIC_CONNECTION_EVENT_DATAGRAM_RECEIVED: {
        const auto& buffer = *event.DATAGRAM_RECEIVED.Buffer;
        if (!m_stream || buffer.Length == 0 ||
            buffer.Length > quic::MAX_DATAGRAM_BYTES ||
            (event.DATAGRAM_RECEIVED.Flags & QUIC_RECEIVE_FLAG_0_RTT)) {
          abortConnection();
          break;
        }
        deliver(WireBytes(buffer.Buffer, buffer.Buffer + buffer.Length),
                QuicChannel::Datagram);
        break;
      }
      case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED: {
        const auto& incoming = event.PEER_STREAM_STARTED;
        m_api->SetCallbackHandler(incoming.Stream,
                                  reinterpret_cast<void*>(OnRequest), this);
        std::lock_guard lock(m_mutex);
        auto& slot = (incoming.Flags & QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL)
                         ? m_requestStream
                         : m_chatStream;
        if (!m_stream || slot ||
            (incoming.Flags & QUIC_STREAM_OPEN_FLAG_0_RTT)) {
          abortConnection();
        } else {
          slot = incoming.Stream;
          if (slot == m_chatStream) {
            ++m_chatGeneration;
            m_chatClosing = false;
          }
        }
        break;
      }
      case QUIC_CONNECTION_EVENT_DATAGRAM_SEND_STATE_CHANGED:
        if (QUIC_DATAGRAM_SEND_STATE_IS_FINAL(
                event.DATAGRAM_SEND_STATE_CHANGED.State)) {
          completeDatagram(event.DATAGRAM_SEND_STATE_CHANGED.ClientContext,
                           event.DATAGRAM_SEND_STATE_CHANGED.State);
        }
        break;
      case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT:
      case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER:
        m_closed = true;
        break;
      default:
        break;
    }
  }

  // 同一连接的两种输入都回到同一个 Gateway 上下文及弱引用回送入口。
  void deliver(WireBytes bytes, QuicChannel channel) {
    m_receive(
        std::move(bytes),
        [peer = weak_from_this(),
         chat_generation = channel == QuicChannel::Chat ? m_chatGeneration : 0](
            WireBytes reply, SendOptions options) {
          auto self = peer.lock();
          return self ? self->send(reply, std::move(options), chat_generation)
                      : SendStatus::Closed;
        },
        channel);
  }

  // 客户端单向流只传送已握手的完整帧，截断或中途重置的流使绑定失效。
  static QUIC_STATUS QUIC_API OnRequest(HQUIC stream, void* context,
                                        QUIC_STREAM_EVENT* event) {
    auto& peer = *static_cast<Peer*>(context);
    try {
      const bool chat = peer.m_chatStream == stream;
      auto& reader = chat ? peer.m_chatReader : peer.m_reader;
      switch (event->Type) {
        case QUIC_STREAM_EVENT_SEND_COMPLETE:
          if (chat)
            peer.complete(peer.m_chatReplies,
                          event->SEND_COMPLETE.ClientContext,
                          event->SEND_COMPLETE.Canceled);
          break;
        case QUIC_STREAM_EVENT_RECEIVE: {
          const auto& received = event->RECEIVE;
          if ((!chat && peer.m_requestStream != stream) ||
              (received.Flags & QUIC_RECEIVE_FLAG_0_RTT)) {
            peer.abortConnection();
            break;
          }
          for (unsigned i = 0; i < received.BufferCount; ++i) {
            const auto& buffer = received.Buffers[i];
            reader.read(
                {buffer.Buffer, buffer.Length}, [&peer, chat](WireBytes frame) {
                  peer.deliver(std::move(frame),
                               chat ? QuicChannel::Chat : QuicChannel::Stream);
                });
          }
          break;
        }
        case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN:
          if (reader.incomplete()) {
            peer.abortConnection();
          }
          break;
        case QUIC_STREAM_EVENT_PEER_SEND_ABORTED:
        case QUIC_STREAM_EVENT_PEER_RECEIVE_ABORTED: {
          std::lock_guard lock(peer.m_mutex);
          if (chat)
            peer.closeChat();
          else
            peer.abortConnection();
          break;
        }
        case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE: {
          {
            std::lock_guard lock(peer.m_mutex);
            if (chat) {
              peer.m_chatStream = nullptr;
              peer.m_chatClosing = true;
              peer.m_chatReplies = {};
              peer.m_chatReader = {};
              peer.m_chatBytes = 0;
            }
            if (peer.m_requestStream == stream) peer.m_requestStream = nullptr;
          }
          peer.m_api->StreamClose(stream);
          break;
        }
        default:
          break;
      }
    } catch (...) {
      peer.m_requestStream = nullptr;
      peer.abortConnection();
    }
    return QUIC_STATUS_SUCCESS;
  }

  // 可靠流只承载服务器回执。发送完成后才复用连接级字节预算。
  static QUIC_STATUS QUIC_API OnStream(HQUIC stream, void* context,
                                       QUIC_STREAM_EVENT* event) {
    auto& peer = *static_cast<Peer*>(context);
    if (event->Type == QUIC_STREAM_EVENT_SEND_COMPLETE) {
      peer.complete(peer.m_replies, event->SEND_COMPLETE.ClientContext,
                    event->SEND_COMPLETE.Canceled);
    } else if (event->Type == QUIC_STREAM_EVENT_PEER_RECEIVE_ABORTED) {
      peer.abortConnection();
    } else if (event->Type == QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE) {
      {
        std::lock_guard lock(peer.m_mutex);
        peer.m_stream = nullptr;
        peer.abortConnection();
      }
      peer.m_api->StreamClose(stream);
    }
    return QUIC_STATUS_SUCCESS;
  }

  // 仅在 MsQuic 串行回调或持锁的跨线程发送中请求结束本连接。
  void abortConnection() {
    if (m_closed.exchange(true)) return;
    m_api->ConnectionShutdown(m_connection, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE,
                              1);
  }

  // 持锁终止过载的聊天流，其余可靠回执和战斗数据报继续传输。
  void closeChat() {
    if (m_chatStream && !m_chatClosing) {
      m_chatClosing = true;
      m_api->StreamShutdown(m_chatStream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 1);
    }
  }

  // 数据报最多同时借给 MsQuic 的缓冲区数。
  std::size_t datagramWindow() const {
    return std::clamp<std::size_t>(m_limits.m_queueEntries / 4, 1, 16);
  }

  // 在预算内接收回执或可覆盖状态，只合并尚未交给 MsQuic 的同键包。
  SendStatus send(const WireBytes& bytes, SendOptions options,
                  Id chat_generation) {
    const auto key = options.m_key;
    const bool datagram = key.has_value() || options.m_received;
    std::lock_guard lock(m_mutex);
    const bool chat = chat_generation != 0;
    const auto extra = options.m_streamFrames ? options.m_streamFrames - 1 : 0;
    if (options.m_streamFrames && (chat || datagram)) return SendStatus::TooLarge;
    if (!m_connection || !m_stream ||
        (chat && (!m_chatStream || m_chatClosing ||
                  chat_generation != m_chatGeneration)) ||
        m_closed) {
      return SendStatus::Closed;
    }
    // 收件通知沿用数据报的总窗口和预算。优先于下一次普通位姿调度，
    // 最多占四个待发或在途位置，持续操作也不能独占整个窗口。
    if (options.m_received) {
      const auto receipt = [](const Packet& item) { return !item.m_key; };
      const std::size_t count = std::count_if(m_inFlight.begin(), m_inFlight.end(), receipt)
                                + std::count_if(m_states.begin(), m_states.end(), receipt);
      if (chat || count >= std::min<std::size_t>(4, datagramWindow() / 2))
        return SendStatus::Full;
    }
    if (bytes.empty() ||
        bytes.size() > (datagram ? m_maxDatagram : MAX_REALTIME_FRAME_BYTES)) {
      if (chat) {
        closeChat();
      } else if (!datagram && !options.m_rejectFull) {
        abortConnection();
      }
      return SendStatus::TooLarge;
    }

    // 新判定或更新的快照已到；只替换未借给 MsQuic 的旧快照。
    // 队列位置不变，所有事务与动作回执保持顺序。
    const bool refresh = !datagram && !chat && !options.m_retired.empty();
    if ((options.m_realtime || refresh) && m_refresh) {
      m_bytes -= m_refresh->m_bytes.size();
      m_refresh->m_bytes = std::move(m_retired);
      m_refresh = nullptr;
    }
    WireBytes retired;
    if (refresh) retired = EncodeStreamFrame(options.m_retired);
    auto size = bytes.size() + (datagram || options.m_streamFrames ? 0 : STREAM_PREFIX_BYTES) +
                retired.size();
    auto& lane = chat ? m_chatReplies : m_replies;
    auto& queue = datagram ? m_states : lane.m_queue;
    auto pending = queue.end();
    if (key) {
      // 同键替换不改变原有排队位置。已提交给 MsQuic 的节点始终不可修改。
      pending = std::find_if(queue.begin(), queue.end(), [key](const Packet& item) {
        return item.m_key == key;
      });
    }
    const bool merge = pending != queue.end();
    const auto released = merge ? pending->m_bytes.size() : 0;
    auto& charged = chat ? m_chatBytes : m_bytes;
    const auto full = [&] {
      const auto entries = chat ? m_chatReplies.m_queue.size()
                                : m_states.size() + m_inFlight.size() +
                                      m_replies.m_queue.size() + m_replies.m_extra;
      return (!merge && entries + extra >= m_limits.m_queueEntries) ||
             size > m_limits.m_queueBytes - (charged - released);
    };
    // 可替换状态给现场反馈预留八分之一预算。可靠刷新即使超出
    // 普通状态额度，也尝试按原位置投递短通知，避免客户端空等。
    const auto entries =
        m_states.size() + m_inFlight.size() + m_replies.m_queue.size() +
        m_replies.m_extra;
    const auto spare_bytes = m_limits.m_queueBytes / 8;
    const auto spare_entries = m_limits.m_queueEntries / 8;
    const bool reserved =
        (!merge && entries >= m_limits.m_queueEntries - spare_entries) ||
        size + spare_bytes > m_limits.m_queueBytes - (charged - released);
    if (datagram && reserved) return SendStatus::Full;
    if (options.m_received && entries + 1 >= m_limits.m_queueEntries) {
      return SendStatus::Full;
    }
    const bool compact = refresh && reserved;
    if (compact) size = retired.size();
    // 可以按序续传的事件保留原八分之一回执额度，避免失败的整批尝试
    // 清掉待发移动。空队列允许一个能单独放下的大事件取得进展。
    if (options.m_rejectFull &&
        (full() || ((entries || extra) &&
                    (entries + extra >= m_limits.m_queueEntries - spare_entries ||
                     size + spare_bytes > m_limits.m_queueBytes - charged))))
      return SendStatus::Full;
    // 可靠回执必要时回收尚未提交的普通增量，不能回收借出的缓冲区。
    while (!chat && !datagram && !m_states.empty() && full()) {
      m_bytes -= m_states.back().m_bytes.size();
      m_states.pop_back();
    }
    if (full()) {
      if (chat) {
        closeChat();
      } else if (!datagram && !options.m_rejectFull) {
        abortConnection();
      }
      return SendStatus::Full;
    }

    WireBytes packet = compact    ? std::move(retired)
                       : (datagram || options.m_streamFrames) ? bytes
                                  : EncodeStreamFrame(bytes);
    if (merge) {
      pending->m_bytes = std::move(packet);
    } else {
      if (options.m_received) {
        auto pos = std::find_if(queue.begin(), queue.end(),
                                [](const Packet& p) { return p.m_key.has_value(); });
        pending = queue.insert(pos, Packet{key, std::move(packet), {}});
      } else {
        queue.push_back({key, std::move(packet), extra});
        lane.m_extra += extra;
      }
      if (refresh && !compact) {
        m_refresh = &queue.back();
        m_retired = std::move(retired);
      }
    }
    charged = charged - released + size;
    const auto status =
        datagram ? pumpDatagrams((merge || options.m_received) ? &*pending : &queue.back()) : pump(lane);
    return status == SendStatus::Queued && (merge || compact)
               ? SendStatus::Merged
               : status;
  }

  // 连接锁内按入队次序提交。窗口仅占用原队列的一部分，不扩大条数或字节预算。
  // 同一实体的增量共享已安装的基线，接收端按可见代、快照号和位姿步去旧。
  SendStatus pumpDatagrams(const Packet* submitted = nullptr) {
    const auto window = datagramWindow();
    auto outcome = SendStatus::Queued;
    while (!m_states.empty() && m_inFlight.size() < window) {
      if (m_closed || !m_connection || !m_stream) return SendStatus::Closed;
      auto& packet = m_states.front();
      auto& bytes = packet.m_bytes;
      packet.m_buffer = {static_cast<std::uint32_t>(bytes.size()), bytes.data()};
      QUIC_STATUS status = QUIC_STATUS_INVALID_PARAMETER;
      if (bytes.size() <= m_maxDatagram)
        status = m_api->DatagramSend(m_connection, &packet.m_buffer, 1,
                                      QUIC_SEND_FLAG_NONE, &packet);
      if (QUIC_SUCCEEDED(status)) {
        // splice 保留 context 与缓冲地址，不再分配内存。
        m_inFlight.splice(m_inFlight.end(), m_states, m_states.begin());
        continue;
      }
      // 路径变小或传输临时拒绝时仅丢弃未被接管的增量，下次采样重新入队。
      if (&packet == submitted) {
        outcome = status == QUIC_STATUS_INVALID_PARAMETER ? SendStatus::TooLarge
                                                         : SendStatus::Full;
        submitted = nullptr;
      }
      m_bytes -= bytes.size();
      m_states.pop_front();
    }
    return outcome;
  }

  // SENT 和疑似丢包仍非终态。确认、最终丢弃或取消可乱序到达，只归还对应包。
  void completeDatagram(void* context, QUIC_DATAGRAM_SEND_STATE state) {
    std::lock_guard lock(m_mutex);
    auto packet = std::find_if(m_inFlight.begin(), m_inFlight.end(),
                               [context](const Packet& p) { return &p == context; });
    if (packet == m_inFlight.end()) return;
    m_bytes -= packet->m_bytes.size();
    m_inFlight.erase(packet);
    if (state != QUIC_DATAGRAM_SEND_CANCELED && !m_closed && m_stream)
      pumpDatagrams();
  }

  // 不等待凑批。仅合并同一流已有的积压，单次借出字节不超过原最大帧。
  SendStatus pump(SendLane& lane) {
    if (m_closed) return SendStatus::Closed;
    if (lane.m_inFlightFrames || lane.m_queue.empty()) return SendStatus::Queued;
    auto& packet = lane.m_queue.front();
    std::size_t remaining = MAX_REALTIME_FRAME_BYTES + STREAM_PREFIX_BYTES;
    std::uint32_t count = 0;
    for (auto& item : lane.m_queue) {
      // 可替换的快照仍只在轮到队首时借出。未提交前保持原位可替换。
      if (count && (&item == m_refresh || item.m_bytes.size() > remaining))
        break;
      lane.m_buffers[count++] = {static_cast<std::uint32_t>(item.m_bytes.size()),
                                 item.m_bytes.data()};
      if (count == lane.m_buffers.size() || &item == m_refresh ||
          item.m_bytes.size() >= remaining)
        break;
      remaining -= item.m_bytes.size();
    }
    if (m_refresh == &packet) {
      // 从现在起传输层拥有完整快照，无法再替换。
      m_refresh = nullptr;
      m_bytes -= m_retired.size();
      m_retired = {};
    }
    const bool chat = &lane == &m_chatReplies;
    if (QUIC_FAILED(m_api->StreamSend(chat ? m_chatStream : m_stream,
                                     lane.m_buffers.data(), count,
                                     QUIC_SEND_FLAG_NONE, &packet))) {
      if (chat) closeChat();
      else abortConnection();
      return SendStatus::Closed;
    }
    lane.m_inFlightFrames = count;
    return SendStatus::Queued;
  }

  // 无论完成或取消，一次回调只归还对应请求的全部队首节点。
  void complete(SendLane& lane, void* context, bool cancelled = false) {
    std::lock_guard lock(m_mutex);
    if (!lane.m_inFlightFrames || context != &lane.m_queue.front()) {
      return;
    }
    auto& charged = &lane == &m_chatReplies ? m_chatBytes : m_bytes;
    while (lane.m_inFlightFrames) {
      charged -= lane.m_queue.front().m_bytes.size();
      lane.m_extra -= lane.m_queue.front().m_extra;
      lane.m_queue.pop_front();
      --lane.m_inFlightFrames;
    }
    if (&lane == &m_chatReplies && (cancelled || m_chatClosing)) {
      closeChat();
    } else if (cancelled || !m_stream) {
      abortConnection();
    } else {
      pump(lane);
    }
  }

  const QUIC_API_TABLE* m_api;   // 注册存活期间有效的 API 表。
  HQUIC m_connection;            // 连接关闭回调将其置空。
  const NetLimits m_limits;      // 本连接收发预算。
  ReceiveQuicFrame m_receive;    // 此连接独立持有 Gateway 复制上下文。
  std::atomic_size_t& m_active;  // 监听器握手与已接入的连接总数。

  HQUIC m_requestStream = nullptr;  // 当前已握手客户端的单向请求流。
  HQUIC m_chatStream = nullptr;     // 客户端开启的独立双向聊天流。
  Id m_chatGeneration = 0;          // 防止旧回调投递到重新打开的聊天流。
  bool m_chatClosing = false;       // 正在等待本聊天流终止回调。
  StreamFrameReader m_chatReader;   // 聊天上行分帧，与主流相互独立。
  StreamFrameReader m_reader;       // 连接线程独占的可靠上行帧接收器。

  std::mutex m_mutex;        // 串行化跨线程入队和传输回调。
  HQUIC m_stream = nullptr;  // 发送可靠回执的单向流。
  SendLane m_replies;        // 关键回执经有序可靠流发送。
  Packet* m_refresh = nullptr;  // 唯一仍可替换的快照，指向可靠流 list 节点。
  WireBytes m_retired;          // 该快照的短通知，与原包一起计费。
  SendLane m_chatReplies;    // 频道消息的独立在途与队列预算。
  std::size_t m_chatBytes = 0;  // 聊天流已占用字节。
  std::list<Packet> m_states;    // 等待中的状态，同键最多一份。
  std::list<Packet> m_inFlight;  // 每项由独立发送上下文持有至终态。
  std::size_t m_bytes = 0;   // 包含在途包的总字节数。
  // 服务器接管连接前可能已发生首次预算通知。此时由 DatagramSend 校验路径上限。
  std::size_t m_maxDatagram = quic::MAX_DATAGRAM_BYTES;
  std::atomic_bool m_closed{false};  // 连接关闭回调和发送线程都能停止新投递。
};

// 管理一个 UDP 监听端点和其全部公网连接。
class Listener final : public NetworkListener {
 public:
  // 装配服务器证书，完成监听后工厂才返回。
  Listener(const Endpoint& endpoint, const TlsFiles& files, NetLimits limits,
           ReceiveQuicFrame receive)
      : m_limits(limits), m_receive(std::move(receive)) {
    QUIC_CERTIFICATE_FILE certificate{files.m_key.c_str(),
                                      files.m_certificate.c_str()};
    QUIC_CREDENTIAL_CONFIG credentials{};
    credentials.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
    credentials.CertificateFile = &certificate;
    m_context = std::make_unique<quic::Context>(credentials, limits.m_timeout);

    QUIC_ADDR address{};
    if (!QuicAddrFromString(endpoint.m_host.c_str(), endpoint.m_port,
                            &address)) {
      throw std::invalid_argument("QUIC listen address must be an IP literal");
    }
    HQUIC listener = nullptr;
    const auto* api = m_context->api();
    quic::Check(api->ListenerOpen(m_context->registration(), OnListener, this,
                                  &listener),
                "ListenerOpen");
    m_listener = quic::Handle(listener, api->ListenerClose);
    auto alpn = quic::Alpn();
    quic::Check(api->ListenerStart(listener, &alpn, 1, &address),
                "ListenerStart");
  }

  // 先停止接入，再由注册关闭等候全部连接回调，最终释放投递入口。
  ~Listener() override {
    m_listener.reset();
    m_context->api()->RegistrationShutdown(
        m_context->registration(), QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
    m_context.reset();
  }

 private:
  // 在连接握手开始前占用配额，成功配置后将所有权交给连接回调。
  static QUIC_STATUS QUIC_API OnListener(HQUIC, void* context,
                                         QUIC_LISTENER_EVENT* event) {
    if (event->Type != QUIC_LISTENER_EVENT_NEW_CONNECTION) {
      return QUIC_STATUS_SUCCESS;
    }
    auto& self = *static_cast<Listener*>(context);
    if (self.m_active.fetch_add(1) >= self.m_limits.m_maxConnections) {
      --self.m_active;
      return QUIC_STATUS_CONNECTION_REFUSED;
    }
    try {
      const auto* api = self.m_context->api();
      HQUIC conn = event->NEW_CONNECTION.Connection;
      auto owner =
          std::make_unique<std::shared_ptr<Peer>>(std::make_shared<Peer>(
              api, conn, self.m_limits, self.m_receive, self.m_active));
      api->SetCallbackHandler(conn, reinterpret_cast<void*>(Peer::OnConnection),
                              owner.release());
      const auto status = api->ConnectionSetConfiguration(
          conn, self.m_context->configuration());
      if (QUIC_FAILED(status)) {
        // 回调已接管上下文，配置失败也经同一关闭完成点归还句柄和配额。
        api->ConnectionShutdown(conn, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 1);
      }
      return QUIC_STATUS_SUCCESS;
    } catch (...) {
      --self.m_active;
      return QUIC_STATUS_OUT_OF_MEMORY;
    }
  }

  NetLimits m_limits;                         // 握手与每连接的预算。
  ReceiveQuicFrame m_receive;                     // 所有连接共用的投递入口。
  std::atomic_size_t m_active{0};             // 含握手中与等待回收的连接。
  std::unique_ptr<quic::Context> m_context;   // 库、注册与配置。
  quic::Handle m_listener{nullptr, nullptr};  // 绑定在本地 UDP 端口的监听器。
};

}  // namespace

std::unique_ptr<NetworkListener> StartQuicListener(Endpoint endpoint,
                                                   TlsFiles files,
                                                   NetLimits limits,
                                                   ReceiveQuicFrame receive) {
  return std::make_unique<Listener>(endpoint, files, limits,
                                    std::move(receive));
}

}  // namespace pop
