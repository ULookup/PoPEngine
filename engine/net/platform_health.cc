// 处理 Nginx 转发的健康与认证请求。认证使用独立有界线程池，每次回包后关闭连接。
#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <chrono>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "engine/net/control_endpoints.h"

#ifdef POP_BUILD_SESSIONS
#include "services/auth/auth_http.h"
#endif

namespace pop {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using Tcp = asio::ip::tcp;

// 单次请求头预算，含路径和所有 HTTP 字段。
constexpr std::size_t HEADER_BYTES = 8192;
// 覆盖 1024 字节口令的最坏百分号编码长度以及账号字段。
constexpr std::size_t FORM_BYTES = 4096;

// 在有界任务中执行凭据校验，成功结果中的票据仅返回给当前 HTTP 会话。
using Authenticate = std::function<unsigned(std::string_view, std::string&)>;

// 只从 HTTP 线程受理任务和归还预算，阻塞计算由工作线程执行。
class AuthQueue {
 public:
  // 绑定回包执行器，线程池最多同时执行两次口令哈希。
  AuthQueue(asio::io_context& io, NetLimits limits, Authenticate issue)
      : m_io(io), m_limits(limits), m_issue(std::move(issue)) {}

  // 等待运行中的计算完成后方可销毁被回投的 HTTP 执行器。
  ~AuthQueue() {
    m_pool.stop();
    m_pool.join();
  }

  // 队列满时在 HTTP 线程立即报告繁忙，排队超过截止时间不再执行。
  void post(std::string form, std::function<void(unsigned, std::string)> done) {
    const auto bytes = sizeof(form) + form.capacity();
    if (m_active >= m_limits.m_queueEntries ||
        bytes > m_limits.m_queueBytes - m_bytes) {
      done(503, {});
      return;
    }
    ++m_active;
    m_bytes += bytes;
    const auto deadline = std::chrono::steady_clock::now() + m_limits.m_timeout;
    asio::post(m_pool, [this, bytes, deadline, form = std::move(form),
                        done = std::move(done)]() mutable {
      unsigned status = 503;
      std::string ticket;
      try {
        if (std::chrono::steady_clock::now() < deadline) {
          status = m_issue(form, ticket);
        }
      } catch (const std::exception&) {
        // 依赖失败对外只报告服务暂不可用，底层异常可能含连接细节。
      }
      asio::post(m_io, [this, bytes, deadline, done = std::move(done), status,
                        ticket = std::move(ticket)]() mutable {
        --m_active;
        m_bytes -= bytes;
        if (std::chrono::steady_clock::now() >= deadline) {
          done(503, {});
        } else {
          done(status, std::move(ticket));
        }
      });
    });
  }

 private:
  asio::io_context& m_io;       // HTTP 所属单线程执行器。
  NetLimits m_limits;           // 在途认证任务的条数、字节与等待时限。
  Authenticate m_issue;         // 认证后端及其存活句柄。
  std::size_t m_active = 0;     // 已受理且尚未回投的任务数。
  std::size_t m_bytes = 0;      // 在途请求体持有的字节量。
  asio::thread_pool m_pool{2};  // 独立于 I/O 的固定计算线程。
};

// 一次 HTTP 请求持有自己的解析器、发送内容和读写截止点。
class HttpSession : public std::enable_shared_from_this<HttpSession> {
 public:
  // 接管新连接，结束时由 done 归还监听器的一份并发配额。
  HttpSession(Tcp::socket socket, Milliseconds timeout, AuthQueue* auth,
              std::function<void()> done)
      : m_stream(std::move(socket)),
        m_timeout(timeout),
        m_auth(auth),
        m_done(std::move(done)) {
    m_request.header_limit(HEADER_BYTES);
    m_request.body_limit(m_auth ? FORM_BYTES : 0);
  }

  // 读到完整请求后处理一次，在发生错误或超时时立即结束。
  void start() {
    m_stream.expires_after(m_timeout);
    http::async_read(
        m_stream, m_buffer, m_request,
        [self = shared_from_this()](beast::error_code error, std::size_t) {
          if (error) {
            self->finish();
          } else {
            self->respond();
          }
        });
  }

 private:
  // 返回端点状态，其他路径和方法分别返回 404 和 405。
  void respond() {
    auto& request = m_request.get();
    m_response.version(request.version());
    m_response.keep_alive(false);
    if (m_auth && request.target() == "/auth/ticket") {
      m_response.set(http::field::cache_control, "no-store");
      if (request.method() != http::verb::post) {
        m_response.result(http::status::method_not_allowed);
        m_response.set(http::field::allow, "POST");
      } else if (!beast::iequals(request[http::field::content_type],
                                 "application/x-www-form-urlencoded")) {
        m_response.result(http::status::unsupported_media_type);
      } else {
        m_auth->post(std::move(request.body()), [self = shared_from_this()](
                                                    unsigned status,
                                                    std::string ticket) {
          self->m_response.result(status);
          if (status == 200) {
            self->m_response.set(http::field::content_type, "application/json");
            self->m_response.body() = "{\"ticket\":\"" + ticket + "\"}";
          }
          self->write();
        });
        return;
      }
    } else if (request.target() != "/healthz") {
      m_response.result(http::status::not_found);
    } else if (request.method() != http::verb::get) {
      m_response.result(http::status::method_not_allowed);
      m_response.set(http::field::allow, "GET");
    } else {
      m_response.result(http::status::ok);
      m_response.set(http::field::content_type, "application/json");
      m_response.body() = R"({"status":"serving","role":"platform"})";
    }
    write();
  }

  // 在 HTTP 线程回送一次已知结果。
  void write() {
    m_response.prepare_payload();
    m_stream.expires_after(m_timeout);
    http::async_write(m_stream, m_response,
                      [self = shared_from_this()](
                          beast::error_code, std::size_t) { self->finish(); });
  }

  // 在同一执行线程关闭套接字并通知监听器继续接收连接。
  void finish() {
    beast::error_code ignored;
    m_stream.socket().shutdown(Tcp::socket::shutdown_both, ignored);
    m_stream.socket().close(ignored);
    m_done();
  }

  beast::tcp_stream m_stream;    // 持有套接字与截止计时器。
  Milliseconds m_timeout;        // 单次请求读取或回复写入的最长时间。
  AuthQueue* m_auth;             // 监听器拥有的认证队列，健康模式为空。
  std::function<void()> m_done;  // 释放一个活动连接名额。
  beast::flat_buffer m_buffer{HEADER_BYTES};  // HTTP 解析的有界读取缓冲。
  http::request_parser<http::string_body> m_request;  // 请求解析状态。
  http::response<http::string_body> m_response;       // 异步写入期间持有回复。
};

// 单线程串行受理 HTTP 连接。连接达到预算后暂停 accept，直到有连接结束。
class PlatformHealth final : public NetworkListener {
 public:
  // 绑定内网地址并启动事件循环，监听失败时向进程入口报告异常。
  PlatformHealth(Endpoint endpoint, NetLimits limits, Authenticate issue = {})
      : m_limits(limits), m_acceptor(m_io), m_retry(m_io) {
    if (!m_limits.m_maxConnections || m_limits.m_timeout.count() <= 0) {
      throw std::invalid_argument("invalid Platform HTTP limits");
    }
    Tcp::endpoint address(asio::ip::make_address(endpoint.m_host),
                          endpoint.m_port);
    m_acceptor.open(address.protocol());
    m_acceptor.set_option(Tcp::acceptor::reuse_address(true));
    m_acceptor.bind(address);
    m_acceptor.listen();
    if (issue) {
      m_auth = std::make_unique<AuthQueue>(m_io, limits, std::move(issue));
    }
    accept();
    m_thread = std::thread([this] { m_io.run(); });
  }

  // 停止事件循环并等候线程，随后释放监听器和所有未完成的会话。
  ~PlatformHealth() override {
    m_io.stop();
    m_thread.join();
  }

 private:
  // 在配额允许时仅发起一次 accept，临时系统错误后稍作退避。
  void accept() {
    if (m_acceptPending || m_active == m_limits.m_maxConnections) {
      return;
    }
    m_acceptPending = true;
    m_acceptor.async_accept(
        [this](beast::error_code error, Tcp::socket socket) {
          if (error) {
            m_retry.expires_after(std::chrono::milliseconds(100));
            m_retry.async_wait([this](beast::error_code retry_error) {
              m_acceptPending = false;
              if (!retry_error) {
                accept();
              }
            });
            return;
          }

          m_acceptPending = false;
          ++m_active;
          std::make_shared<HttpSession>(std::move(socket), m_limits.m_timeout,
                                        m_auth.get(),
                                        [this] {
                                          --m_active;
                                          accept();
                                        })
              ->start();
          accept();
        });
  }

  NetLimits m_limits;                 // 健康端点使用的连接数和时限。
  asio::io_context m_io{1};           // 所有会话共用的串行执行线程。
  // 满额时暂停 accept，全部会话可能同时在计算池，HTTP 线程仍须等待回投。
  asio::executor_work_guard<asio::io_context::executor_type> m_work{
      m_io.get_executor()};
  std::unique_ptr<AuthQueue> m_auth;  // 先回收认证工作线程，再销毁 HTTP 队列。
  Tcp::acceptor m_acceptor;           // Platform 内网 HTTP 监听器。
  asio::steady_timer m_retry;         // 暂时无法接入连接时的重试计时器。
  std::size_t m_active = 0;           // 当前正在处理的连接数。
  bool m_acceptPending = false;       // 是否已在等待连接或重试。
  std::thread m_thread;               // 进程拥有的 HTTP 执行线程。
};

}  // namespace

std::unique_ptr<NetworkListener> StartPlatformHealth(Endpoint endpoint,
                                                     NetLimits limits) {
  return std::make_unique<PlatformHealth>(std::move(endpoint), limits);
}

#ifdef POP_BUILD_SESSIONS
std::unique_ptr<NetworkListener> StartPlatformHealth(
    Endpoint endpoint, NetLimits limits, std::shared_ptr<AuthBackend> backend) {
  if (!backend) return StartPlatformHealth(std::move(endpoint), limits);
  return std::make_unique<PlatformHealth>(
      std::move(endpoint), limits,
      [backend = std::move(backend)](std::string_view form,
                                     std::string& ticket) {
        return IssueTicketForm(*backend, form, ticket);
      });
}
#endif

}  // namespace pop
