// 声明执行分片的启动接口。步进回调返回下一次唤醒的单调时钟截止点。

#pragma once

#include <exception>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "engine/core/types.h"
#include "engine/script/lua_vm.h"

namespace pop {

// 在分片线程上执行一次调度，接收当前时刻，返回下次截止点。
// 空回调表示该分片空闲，可以等待停机信号。
using ShardStep = std::function<TimePoint(TimePoint)>;

// 跨线程通知执行分片取件，先投递后等待也会保留这次唤醒。
class ShardWake {
 public:
  // 通知所属分片有新消息或执行结果。
  void notify();
  // 分片线程在新消息、调度截止或停止请求到达时继续。
  void wait(std::stop_token stop, TimePoint deadline);

 private:
  std::mutex m_mutex;                   // 保护未消费的唤醒。
  std::condition_variable_any m_event;  // 同时接受生产者与停机通知。
  bool m_pending = false;               // 有新的收件或任务结果等待调度。
};

// 为 service 的第 index 个分片启动线程，在该线程创建 VM 并执行 initialize。
// 启动失败时抛出异常，启动成功后将线程交给调用方，运行异常交给 on_failure。
std::jthread StartExecutionShard(
    std::string service, unsigned index, std::function<ShardStep()> initialize,
    std::function<void(std::exception_ptr)> on_failure,
    std::shared_ptr<ShardWake> wake = {});

// 在分片线程内借用该分片唯一的 VM。步进回调持有的上下文会先于 VM 析构。
std::jthread StartExecutionShard(
    std::string service, unsigned index,
    std::function<ShardStep(lua_State*)> initialize,
    std::function<void(std::exception_ptr)> on_failure,
    std::shared_ptr<ShardWake> wake = {});

}  // namespace pop
