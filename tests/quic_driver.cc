// 无界面 QUIC 协议驱动，以真实的持久连接收发数据报和可靠帧。
#include <arpa/inet.h>
#include <openssl/x509v3.h>

#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "engine/net/quic_context.h"
#include "engine/net/stream_frame_reader.h"

namespace {
using Bytes = std::vector<std::uint8_t>;
using namespace std::chrono_literals;

// 在相同驱动上选择需要检查的传输行为。
enum class Mode {
  Receipt,    // 在单向可靠流读取权威回执。
  State,      // 在数据报读取可替换的普通状态。
  Session,    // 通过管道在同一连接反复发送、读取两类帧。
  NoDatagram  // 握手不宣告数据报能力，验证兼容连接选择。
};

// 尚未发送输入，上层可用原始请求启动 TCP/TLS 兼容连接。
struct UseTcp : std::runtime_error {
  // 标记已知可安全重试的传输选择结果。
  UseTcp() : std::runtime_error("QUIC unavailable; use TCP/TLS") {}
};

// MsQuic 校验信任链，此处对照连接目标匹配证书中的 DNS 或 IP SAN。
bool MatchesHost(const QUIC_CERTIFICATE* certificate, const std::string& host) {
  const auto* der = static_cast<const QUIC_BUFFER*>(certificate);
  if (!der || !der->Buffer) {
    return false;
  }
  const unsigned char* bytes = der->Buffer;
  std::unique_ptr<X509, decltype(&X509_free)> cert(
      d2i_X509(nullptr, &bytes, der->Length), X509_free);
  if (!cert) {
    return false;
  }
  std::array<unsigned char, sizeof(in6_addr)> address{};
  if (inet_pton(AF_INET, host.c_str(), address.data()) == 1 ||
      inet_pton(AF_INET6, host.c_str(), address.data()) == 1) {
    return X509_check_ip_asc(cert.get(), host.c_str(), 0) == 1;
  }
  return X509_check_host(cert.get(), host.c_str(), host.size(),
                         X509_CHECK_FLAG_NEVER_CHECK_SUBJECT, nullptr) == 1;
}

// 通过标准输入接收有界二进制信封，临时会话凭据始终留在数据管道内。
Bytes ReadRequest() {
  Bytes bytes(pop::quic::MAX_DATAGRAM_BYTES + 1);
  std::cin.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
  const auto size = std::cin.gcount();
  if (!std::cin.eof() || size == 0) {
    throw std::invalid_argument("invalid QUIC request length");
  }
  bytes.resize(size);
  return bytes;
}

// 验收驱动接收到的一帧及其实际通道。
struct Received {
  char m_channel;  // S 为主可靠流，C 为独立聊天双向流，D 为数据报。
  Bytes m_bytes;   // 完整信封。
};

// 网络回调按序交付收到的帧，测试线程在有界等待内推进交互。
class Driver {
 public:
  // 配置受信 CA 和本次驱动需要协商的数据报能力。
  Driver(const char* ca, std::string host, Mode mode)
      : m_host(std::move(host)), m_mode(mode) {
    QUIC_CREDENTIAL_CONFIG credentials{};
    credentials.Type = QUIC_CREDENTIAL_TYPE_NONE;
    credentials.Flags = QUIC_CREDENTIAL_FLAG_CLIENT |
                        QUIC_CREDENTIAL_FLAG_SET_CA_CERTIFICATE_FILE |
                        QUIC_CREDENTIAL_FLAG_INDICATE_CERTIFICATE_RECEIVED |
                        QUIC_CREDENTIAL_FLAG_USE_PORTABLE_CERTIFICATES;
    credentials.CaCertificateFile = ca;
    m_context = std::make_unique<pop::quic::Context>(credentials, 3s,
                                                     mode != Mode::NoDatagram);
  }

  // 等待连接关闭后释放请求流和所有在途缓冲。
  ~Driver() {
    if (m_started) {
      m_context->api()->ConnectionShutdown(
          m_connection.get(), QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
      std::unique_lock lock(m_mutex);
      m_changed.wait_for(lock, 1s, [this] { return m_stopped; });
    }
    m_chat.reset();
    m_request.reset();
    m_connection.reset();
  }

  // 握手后等待路径报告具体的数据报尺寸，服务端名称与本次连接目标一致。
  void connect(std::uint16_t port) {
    HQUIC conn = nullptr;
    auto* api = m_context->api();
    pop::quic::Check(api->ConnectionOpen(m_context->registration(),
                                         OnConnection, this, &conn),
                     "ConnectionOpen");
    m_connection = pop::quic::Handle(conn, api->ConnectionClose);
    pop::quic::Check(
        api->ConnectionStart(conn, m_context->configuration(),
                             QUIC_ADDRESS_FAMILY_UNSPEC, m_host.c_str(), port),
        "ConnectionStart");
    m_started = true;
    wait([this] {
      return m_mode != Mode::NoDatagram && m_connected && m_maxDatagram != 0;
    });
  }

  // 所有提交来自测试线程；缓冲直到库通知释放方可用于下一次发送。
  void send(char channel, Bytes frame) {
    auto* api = m_context->api();
    {
      std::lock_guard lock(m_mutex);
      if (channel == 'D' && frame.size() > m_maxDatagram) {
        throw std::runtime_error("request exceeds negotiated DATAGRAM length");
      }
      m_sent = true;
      m_sendComplete = false;
    }
    m_output =
        channel == 'D' ? std::move(frame) : pop::EncodeStreamFrame(frame);
    m_buffer = {static_cast<std::uint32_t>(m_output.size()), m_output.data()};
    if (channel == 'D') {
      pop::quic::Check(api->DatagramSend(m_connection.get(), &m_buffer, 1,
                                         QUIC_SEND_FLAG_NONE, nullptr),
                       "DatagramSend");
    } else {
      auto& handle = channel == 'C' ? m_chat : m_request;
      if (!handle) {
        HQUIC stream = nullptr;
        const auto flags = channel == 'C'
                               ? QUIC_STREAM_OPEN_FLAG_NONE
                               : QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL;
        pop::quic::Check(
            api->StreamOpen(m_connection.get(), flags,
                            channel == 'C' ? OnChat : OnRequest, this, &stream),
            "StreamOpen");
        handle = pop::quic::Handle(stream, api->StreamClose);
        pop::quic::Check(api->StreamStart(stream, QUIC_STREAM_START_FLAG_NONE),
                         "StreamStart");
      }
      pop::quic::Check(api->StreamSend(handle.get(), &m_buffer, 1,
                                       QUIC_SEND_FLAG_NONE, nullptr),
                       "StreamSend");
    }
    wait([this] { return m_sendComplete; });
  }

  // 返回一份已到达的应用帧，包括传输类别；断线与超时交给调用方。
  Received read() {
    auto lock = wait([this] { return !m_incoming.empty(); });
    auto frame = std::move(m_incoming.front());
    m_incoming.pop_front();
    return frame;
  }

 private:
  // 先消费已经完成的事件，未完成时带截止等待网络事件或异常。
  template <typename Ready>
  std::unique_lock<std::mutex> wait(const Ready& ready) {
    std::unique_lock lock(m_mutex);
    if (!m_changed.wait_for(lock, 5s, [&] { return ready() || m_error; })) {
      throw std::runtime_error("timeout waiting for QUIC event");
    }
    if (!ready()) {
      std::rethrow_exception(m_error);
    }
    return lock;
  }

  // 保存首次网络异常并唤醒正在等待事件的测试线程。
  void fail() {
    std::lock_guard lock(m_mutex);
    if (!m_error) {
      m_error = std::current_exception();
    }
    m_changed.notify_all();
  }

  // 将完整回包入队，超过驱动的等待预算立即结束本次验收。
  void record(char channel, Bytes bytes) {
    std::lock_guard lock(m_mutex);
    if (m_incoming.size() >= 256) {
      throw std::runtime_error("QUIC driver receive queue full");
    }
    m_incoming.push_back({channel, std::move(bytes)});
    m_changed.notify_all();
  }

  // 通知测试线程可以重新使用上一次提交的缓冲区。
  void sent() {
    std::lock_guard lock(m_mutex);
    m_sendComplete = true;
    m_changed.notify_all();
  }

  // 握手完成后公开路径预算，并分别接收可靠回包与状态数据报。
  static QUIC_STATUS QUIC_API OnConnection(HQUIC conn, void* context,
                                           QUIC_CONNECTION_EVENT* event) {
    auto& driver = *static_cast<Driver*>(context);
    try {
      switch (event->Type) {
        case QUIC_CONNECTION_EVENT_PEER_CERTIFICATE_RECEIVED:
          if (!MatchesHost(event->PEER_CERTIFICATE_RECEIVED.Certificate,
                           driver.m_host)) {
            return QUIC_STATUS_BAD_CERTIFICATE;
          }
          break;
        case QUIC_CONNECTION_EVENT_CONNECTED: {
          BOOLEAN enabled = FALSE;
          std::uint32_t length = sizeof(enabled);
          pop::quic::Check(driver.m_context->api()->GetParam(
                               conn, QUIC_PARAM_CONN_DATAGRAM_SEND_ENABLED,
                               &length, &enabled),
                           "DATAGRAM capability");
          if (!enabled) {
            throw UseTcp();
          }
          std::lock_guard lock(driver.m_mutex);
          driver.m_connected = true;
          driver.m_changed.notify_all();
          break;
        }
        case QUIC_CONNECTION_EVENT_DATAGRAM_STATE_CHANGED: {
          const auto& state = event->DATAGRAM_STATE_CHANGED;
          std::lock_guard lock(driver.m_mutex);
          driver.m_maxDatagram =
              state.SendEnabled
                  ? std::min<std::size_t>(state.MaxSendLength,
                                          pop::quic::MAX_DATAGRAM_BYTES)
                  : 0;
          driver.m_changed.notify_all();
          break;
        }
        case QUIC_CONNECTION_EVENT_DATAGRAM_SEND_STATE_CHANGED:
          if (QUIC_DATAGRAM_SEND_STATE_IS_FINAL(
                  event->DATAGRAM_SEND_STATE_CHANGED.State)) {
            driver.sent();
          }
          break;
        case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED:
          driver.m_context->api()->SetCallbackHandler(
              event->PEER_STREAM_STARTED.Stream,
              reinterpret_cast<void*>(OnReceipt), &driver);
          break;
        case QUIC_CONNECTION_EVENT_DATAGRAM_RECEIVED: {
          const auto& data = *event->DATAGRAM_RECEIVED.Buffer;
          if (!data.Length || data.Length > pop::quic::MAX_DATAGRAM_BYTES) {
            throw std::runtime_error("invalid state datagram");
          }
          driver.record('D', Bytes(data.Buffer, data.Buffer + data.Length));
          break;
        }
        case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER: {
          std::lock_guard lock(driver.m_mutex);
          if (!driver.m_sent && event->SHUTDOWN_INITIATED_BY_PEER.ErrorCode ==
                                    pop::quic::DATAGRAM_REQUIRED) {
            throw UseTcp();
          }
          break;
        }
        case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT: {
          const auto status = event->SHUTDOWN_INITIATED_BY_TRANSPORT.Status;
          std::lock_guard lock(driver.m_mutex);
          if (!driver.m_connected && !driver.m_sent &&
              (status == QUIC_STATUS_UNREACHABLE ||
               status == QUIC_STATUS_CONNECTION_REFUSED ||
               status == QUIC_STATUS_CONNECTION_TIMEOUT)) {
            throw UseTcp();
          }
          throw std::runtime_error("QUIC transport closed: " +
                                   std::to_string(status));
        }
        case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE: {
          std::lock_guard lock(driver.m_mutex);
          driver.m_stopped = true;
          driver.m_changed.notify_all();
          throw std::runtime_error("QUIC connection closed");
        }
        default:
          break;
      }
    } catch (...) {
      driver.fail();
    }
    return QUIC_STATUS_SUCCESS;
  }

  // 驱动持有自建请求流，回调仅归还发送缓冲。
  static QUIC_STATUS QUIC_API OnRequest(HQUIC, void* context,
                                        QUIC_STREAM_EVENT* event) {
    if (event->Type == QUIC_STREAM_EVENT_SEND_COMPLETE) {
      static_cast<Driver*>(context)->sent();
    }
    return QUIC_STATUS_SUCCESS;
  }

  // 客户端开启的聊天双向流独立组帧，服务端的在线推送与请求回执均标为 C。
  static QUIC_STATUS QUIC_API OnChat(HQUIC stream, void* context,
                                     QUIC_STREAM_EVENT* event) {
    auto& driver = *static_cast<Driver*>(context);
    try {
      if (event->Type == QUIC_STREAM_EVENT_RECEIVE) {
        for (unsigned i = 0; i < event->RECEIVE.BufferCount; ++i) {
          const auto& data = event->RECEIVE.Buffers[i];
          driver.m_chatReader.read(
              {data.Buffer, data.Length},
              [&driver](Bytes reply) { driver.record('C', std::move(reply)); });
        }
      } else if (event->Type == QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE &&
                 driver.m_chatReader.incomplete()) {
        throw std::runtime_error("truncated QUIC chat message");
      }
    } catch (...) {
      driver.fail();
    }
    return OnRequest(stream, context, event);
  }

  // 一条服务器流可以返回多个独立回执，也允许头或正文跨接收回调到达。
  static QUIC_STATUS QUIC_API OnReceipt(HQUIC stream, void* context,
                                        QUIC_STREAM_EVENT* event) {
    auto& driver = *static_cast<Driver*>(context);
    try {
      if (event->Type == QUIC_STREAM_EVENT_RECEIVE) {
        for (unsigned i = 0; i < event->RECEIVE.BufferCount; ++i) {
          const auto& data = event->RECEIVE.Buffers[i];
          driver.m_reader.read(
              {data.Buffer, data.Length},
              [&driver](Bytes reply) { driver.record('S', std::move(reply)); });
        }
      } else if (event->Type == QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE) {
        driver.m_context->api()->StreamClose(stream);
        if (driver.m_reader.incomplete()) {
          throw std::runtime_error("truncated QUIC receipt");
        }
      }
    } catch (...) {
      driver.fail();
    }
    return QUIC_STATUS_SUCCESS;
  }

  const std::string m_host;           // 校验证书所用的服务器名称。
  const Mode m_mode;                  // 本次驱动选择的交互方式。
  std::mutex m_mutex;                 // 保护以下线程间交付状态。
  std::condition_variable m_changed;  // 握手、发送、接收或断线时唤醒驱动。
  std::deque<Received> m_incoming;    // 已收齐且等待测试线程提取的回包。
  std::exception_ptr m_error;         // 首次连接或协议异常。
  std::size_t m_maxDatagram = 0;      // 当前路径可容纳的应用字节。
  bool m_connected = false;           // 完成证书与握手协商。
  bool m_stopped = false;             // 连接已完成关闭回调。
  bool m_sent = false;                // 是否已经提交应用帧。
  bool m_sendComplete = false;        // 最近一次发送的缓冲可释放。

  pop::StreamFrameReader m_reader;                // 主可靠流回执的收集器。
  pop::StreamFrameReader m_chatReader;            // 独立双向流回执的收集器。
  Bytes m_output;                                 // 当前异步发送的正文。
  QUIC_BUFFER m_buffer{};                         // 库在发送完成前借用的视图。
  bool m_started = false;                         // 主线程已启动本次连接。
  std::unique_ptr<pop::quic::Context> m_context;  // 驱动的配置与注册。
  pop::quic::Handle m_connection{nullptr, nullptr};  // 已打开的客户端连接。
  pop::quic::Handle m_request{nullptr, nullptr};     // 可选的上行业务流。
  pop::quic::Handle m_chat{nullptr, nullptr};        // 可选的双向聊天流。
};

// 同一连接的管道协议采用 S、C 或 D 加长度和正文发送，R 返回通道及完整帧。
void Exchange(Driver& driver) {
  for (char action; std::cin.get(action);) {
    if (action == 'R') {
      auto frame = driver.read();
      auto bytes = pop::EncodeStreamFrame(frame.m_bytes);
      std::cout.put(frame.m_channel);
      std::cout.write(reinterpret_cast<const char*>(bytes.data()),
                      bytes.size());
      std::cout.flush();
      continue;
    }
    if (action != 'S' && action != 'C' && action != 'D') {
      throw std::runtime_error("unknown QUIC session action");
    }
    std::array<unsigned char, 4> header{};
    std::cin.read(reinterpret_cast<char*>(header.data()), header.size());
    std::uint32_t size = 0;
    for (auto octet : header) {
      size = (size << 8) | octet;
    }
    if (!std::cin || !size || size > pop::MAX_REALTIME_FRAME_BYTES) {
      throw std::runtime_error("invalid QUIC session frame length");
    }
    Bytes request(size);
    if (!std::cin.read(reinterpret_cast<char*>(request.data()), size)) {
      throw std::runtime_error("incomplete QUIC session request");
    }
    driver.send(action, std::move(request));
  }
}

}  // namespace

// 单包模式保持原有驱动接口；session 提供一次握手后的多次收发。
int main(int argc, char** argv) {
  try {
    if (argc < 4 || argc > 5) {
      throw std::invalid_argument(
          "usage: quic_driver HOST PORT CA [datagram|no-datagram|session]");
    }
    const std::string_view port_text = argv[2];
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(
        port_text.data(), port_text.data() + port_text.size(), port);
    if (error != std::errc{} || end != port_text.data() + port_text.size() ||
        !port) {
      throw std::invalid_argument("invalid port");
    }
    Mode mode = Mode::Receipt;
    if (argc == 5) {
      std::string_view option(argv[4]);
      if (option == "datagram") {
        mode = Mode::State;
      } else if (option == "no-datagram") {
        mode = Mode::NoDatagram;
      } else if (option == "session") {
        mode = Mode::Session;
      } else {
        throw std::invalid_argument("unknown QUIC driver mode");
      }
    }
    Driver driver(argv[3], argv[1], mode);
    driver.connect(port);
    if (mode == Mode::Session) {
      Exchange(driver);
    } else {
      driver.send('D', ReadRequest());
      auto reply = driver.read();
      if (reply.m_channel != (mode == Mode::State ? 'D' : 'S')) {
        throw std::runtime_error("unexpected QUIC reply channel");
      }
      std::cout.write(reinterpret_cast<const char*>(reply.m_bytes.data()),
                      reply.m_bytes.size());
    }
    return 0;
  } catch (const UseTcp& reason) {
    std::cerr << reason.what() << '\n';
    return 3;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
