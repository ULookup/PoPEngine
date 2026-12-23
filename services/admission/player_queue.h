// Player 分片协调有界后台执行器。按角色串行，待受理、在途和回投共用预算。
#pragma once

#include <condition_variable>
#include <functional>
#include <future>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "engine/runtime/execution_shard.h"
#include "services/admission/admission.h"

namespace pop {

// 分片移交请求和确认结果，阻塞业务仅在独立线程上执行。
class PlayerQueue {
 public:
  // 后台并发宽度不超过此分片的 Control 条数预算。
  PlayerQueue(QueueBudget budget, std::shared_ptr<ShardWake> wake);
  // 收回业务线程并通知尚在等待的调用方。
  ~PlayerQueue();

  // 从 RPC 工作线程入队，仅到 deadline 等待；已开始的操作超时后可按原号恢复。
  AdmissionOutcome submit(AdmissionRequest request,
                          std::shared_ptr<const PlayerOperation> operation,
                          TimePoint deadline);
  // 资产、会话和入场共用角色顺序，结果由所属分片发布。
  AdmissionOutcome run(Id character, std::function<void()> job,
                       std::size_t payload_bytes, TimePoint deadline);
  // 由 Player 执行分片采纳请求、回投已完成操作，对外部 I/O 保持异步。
  void dispatch(TimePoint now);
  // 关闭新请求并回收待处理任务，多次调用安全。
  void close();

 private:
  // 从收件、移交到完成回投只移动链表节点，任务和 future 一直对应原请求。
  struct Task {
    Id m_character;               // 跨连接、跨请求类型保持同一角色的提交顺序。
    std::function<void()> m_job;  // 捕获值类型输入，业务线程独占执行。
    TimePoint m_expires;          // 待受理截止时刻。
    std::size_t m_bytes;          // 直到回投才归还的预算。
    std::promise<AdmissionOutcome> m_reply;  // 分片回投业务执行状态。
    AdmissionOutcome m_result{};             // 执行器的完成点。
  };
  // 只在独立线程运行阻塞业务。场景、Player 分片无需等待数据库。
  void execute(std::stop_token stop);
  // 持锁清理未移交的过期请求，不改变剩余请求顺序或在途角色归属。
  void expireWaiting(TimePoint now);
  // 在队列锁内兑现结果并归还条数和字节，每个请求仅调用一次。
  void complete(Task& task);

  QueueBudget m_budget;                // 每分片的业务在途上限。
  std::shared_ptr<ShardWake> m_wake;   // 输入与结果均唤醒所属 Player 分片。
  std::mutex m_mutex;                  // 保护队列归属和预算。
  // 即使部分线程创建失败，已启动的 jthread 也能响应停止信号。
  std::condition_variable_any m_haveWork;
  std::list<Task> m_incoming;          // RPC 生产者已入队，等待分片受理。
  // 可能过期的最早时刻。移交后允许偏早，下次扫描时重新计算。
  TimePoint m_nextExpiry = TimePoint::max();
  std::list<Task> m_ready;             // 每名角色至多一个已移交任务。
  std::list<Task> m_done;              // 已得结果，等待所属分片回投。
  std::size_t m_count = 0;             // 三个队列及执行中的请求数。
  std::size_t m_used = 0;              // 上述请求消耗的总字节。
  bool m_closed = false;               // 关闭后新请求不进入分片。
  std::once_flag m_stop;               // 多次停机仅有一方回收线程。
  std::vector<Id> m_active;            // 从移交至回投期间独占顺序的角色。
  std::vector<std::jthread> m_threads;  // 固定线程组，构造完成后不再增减。
};

}  // namespace pop
