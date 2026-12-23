// 在同一构建链接多个服务角色时，限制会话 Worker 的数据库连接能力。
#pragma once

#include <stdexcept>

namespace pop {

// 进程只装配一个角色。在启动子线程前设定，生命周期内不再放开。
class DatabaseAccess final {
 public:
  // 即使启动器意外传入凭据，新的业务代码也不能经公共入口绕过 Platform。
  static void Disable() { s_enabled = false; }

  // 连接池首次借用和普通连接均在初始化 MySQL 之前检查。
  static void Require() {
    if (!s_enabled)
      throw std::logic_error("session GameWorker requires Platform RPC");
  }

 private:
  static inline bool s_enabled = true;  // 仅由进程主线程在装配时写入。
};

}  // namespace pop
