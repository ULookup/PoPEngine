// Platform 在认证工作线程调用本后端，Redis 负责短期签发，账号主库串行化消费。
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace pop {

// HTTP 与受控 Auth RPC 共用同一地域的认证设置，可由有界工作线程并发调用。
class AuthBackend {
 public:
  // 从 POP_AUTH_REDIS_*、POP_AUTH_REGION 初始化 Redis 主写客户端。
  // 每次数据库操作独占来自 POP_AUTH_MYSQL_* 的主写连接。
  AuthBackend();
  // 释放 Redis 连接池；调用方先结束所有并发访问。
  ~AuthBackend();

  // 口令有效则签发短期票据（小写十六进制）。认证失败为空，依赖失败抛异常。
  std::optional<std::string> issue(std::uint64_t account_id,
                                   std::string_view password);
  // 仅在原子取票与持久首次消费均成功后返回身份。拒绝为空，故障需重新认证。
  std::optional<std::uint64_t> consume(std::string_view hex_ticket);

 private:
  // 隐藏依赖类型并持有 Redis 连接池与地域前缀。
  struct Store;
  std::unique_ptr<Store> m_store;  // 本认证实例共享的短期存储。
};

}  // namespace pop
