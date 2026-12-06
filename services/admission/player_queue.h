// 连接一个 Player 执行分片及其专用业务线程，限制待受理、在途和回投的总量。
#pragma once

#include <condition_variable>
#include <functional>
#include <future>
#include <list>
#include <memory>
#include <mutex>
#include <thread>

#include "engine/runtime/execution_shard.h"
#include "services/admission/admission.h"

namespace pop {

// 分片移交请求和确认结果，阻塞业务仅在独立线程上执行。
class PlayerQueue {
 public:
  // 按已有 Control 队列预算启动此分片的入场业务线程。
  PlayerQueue(QueueBudget budget, std::shared_ptr<ShardWake> wake);
  // 收回业务线程并通知尚在等待的调用方。
  ~PlayerQueue();

  // 从 RPC 工作线程入队，仅到 deadline 等待；已开始的操作超时后可按原号恢复。
  AdmissionOutcome submit(AdmissionRequest request,
                          std::shared_ptr<const PlayerOperation> operation,
                          TimePoint deadline);
  // 把资产或会话工作发往同一角色执行器。完成值在所属分片回投后可读。
  AdmissionOutcome run(std::function<void()> job, std::size_t payload_bytes,
                       TimePoint deadline);
  // 由 Player 执行分片采纳请求、回投已完成操作，对外部 I/O 保持异步。
  void dispatch(TimePoint now);
  // 关闭新请求并回收待处理任务，多次调用安全。
  void close();

 private:
  // 从收件、移交到完成回投只移动链表节点，任务和 future 一直对应原请求。
  struct Task {
    std::function<void()> m_job;  // 捕获值类型输入，业务线程独占执行。
    TimePoint m_expires;          // 待受理截止时刻。
    std::size_t m_bytes;          // 直到回投才归还的预算。
    std::promise<AdmissionOutcome> m_reply;  // 分片回投业务执行状态。
    AdmissionOutcome m_result{};             // 执行器的完成点。
  };
  // 只在独立线程运行阻塞业务。场景、Player 分片无需等待数据库。
  void execute();
  // 分片或停机回收方在锁内兑现结果并归还条数和字节。
  void complete(Task& task);

  QueueBudget m_budget;                // 每分片的业务在途上限。
  std::shared_ptr<ShardWake> m_wake;   // 输入与结果均唤醒所属 Player 分片。
  std::mutex m_mutex;                  // 保护队列归属和预算。
  std::condition_variable m_haveWork;  // 业务线程等待分片移交。
  std::list<Task> m_incoming;          // RPC 生产者已入队，等待分片受理。
  std::list<Task> m_ready;             // 分片已移交，等待业务线程执行。
  std::list<Task> m_done;              // 已得结果，等待所属分片回投。
  std::size_t m_count = 0;             // 三个队列及执行中的请求数。
  std::size_t m_used = 0;              // 上述请求消耗的总字节。
  bool m_closed = false;               // 关闭后新请求不进入分片。
  std::once_flag m_stop;               // 多次停机仅有一方回收线程。
  std::thread m_thread;                // 此 Player 分片的阻塞业务执行线程。
};

}  // namespace pop
