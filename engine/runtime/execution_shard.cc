// 在分片线程内创建 Lua VM 并按截止点驱动执行循环。
// 初始化异常返回启动方，运行期间的异常交给故障回调。

#include "engine/runtime/execution_shard.h"

#include <condition_variable>
#include <future>
#include <mutex>
#include <stop_token>
#include <utility>

#include "engine/core/log.h"
#include "engine/script/lua_vm.h"

namespace pop {

void ShardWake::notify() {
  {
    std::lock_guard lock(m_mutex);
    m_pending = true;
  }
  m_event.notify_one();
}

void ShardWake::wait(std::stop_token stop, TimePoint deadline) {
  std::unique_lock lock(m_mutex);
  auto ready = [this] { return m_pending; };
  if (deadline == TimePoint::max()) {
    m_event.wait(lock, stop, ready);
  } else {
    m_event.wait_until(lock, stop, deadline, ready);
  }
  m_pending = false;
}

std::jthread StartExecutionShard(
    std::string service, unsigned index, std::function<ShardStep()> initialize,
    std::function<void(std::exception_ptr)> on_failure,
    std::shared_ptr<ShardWake> wake) {
  return StartExecutionShard(
      std::move(service), index,
      [initialize = std::move(initialize)](lua_State*) { return initialize(); },
      std::move(on_failure), std::move(wake));
}

std::jthread StartExecutionShard(
    std::string service, unsigned index,
    std::function<ShardStep(lua_State*)> initialize,
    std::function<void(std::exception_ptr)> on_failure,
    std::shared_ptr<ShardWake> wake) {
  // initialized 由分片线程写入；启动方通过 ready 等待就绪或取得启动异常。
  std::promise<void> initialized;
  auto ready = initialized.get_future();

  std::jthread thread(
      [service = std::move(service), index, initialize = std::move(initialize),
       on_failure = std::move(on_failure),
       initialized = std::move(initialized),
       wake = std::move(wake)](std::stop_token stop) mutable {
        bool running = false;  // 就绪已上报后，异常改由运行故障回调处理。
        try {
          auto vm = CreateLuaVm();
          auto step = initialize(vm.get());

          ShardWake local_wake;
          auto& signal = wake ? *wake : local_wake;

          LOG_INFO("event=shard_ready service={} shard={}", service, index);
          initialized.set_value();
          running = true;

          while (!stop.stop_requested()) {
            auto deadline = step ? step(Clock::now()) : TimePoint::max();
            signal.wait(stop, deadline);
          }

          LOG_INFO("event=shard_stop service={} shard={}", service, index);
        } catch (...) {
          if (running) {
            on_failure(std::current_exception());
          } else {
            initialized.set_exception(std::current_exception());
          }
        }
      });

  ready.get();
  return thread;
}

}  // namespace pop
