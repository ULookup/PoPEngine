// 每个真实意图仅投递一次。场景负责在途动作，调度线程只处理入队和回执。
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "engine/net/transport.h"
#include "engine/runtime/mailbox.h"
#include "engine/scene/space_command.h"
#include "session_rpc.pb.h"

namespace pop {

// 每个已受理请求从入队到交还回执只占一个名额。
class SkillSchedule {
 public:
  // 仅保存可信身份、原始请求及异步回复，RPC 上下文在回复前始终有效。
  struct Task {
    session::CharacterPresence m_call;  // 本次 RPC 的身份、承载与请求号。
    TimePoint m_until;                  // 原调用的单调时钟截止点。
    std::function<void(wire::SessionResult)> m_reply;  // 仅能完成一次。
    std::function<void()> m_queued;    // 已进入目标有序邮箱，允许后续意图。
    std::function<bool()> m_decided{};  // 冷查询转入查单预算，满时返回失败。
  };

  // 仅在投递成功时由场景线程回投一次，包含场景取消或停机。
  using Return = std::function<void(SpaceCommandResult)>;
  using Post = std::function<Admission(const Task&, Return)>;
  // 即时回覆受理、缓存或拒绝，不等待命中和持久化。
  using Finish = std::function<void(Task&, const SpaceCommandResult&)>;

  // 场景与调度器共享原始截止点，同一任务不会同时在两个场景中执行。
  SkillSchedule(NetLimits limits, Post post, Finish finish)
      : m_limits(limits),
        m_post(std::move(post)),
        m_finish(std::move(finish)),
        m_trace(std::getenv("GODOGS_SKILL_TIMES")) {
    if (m_trace) {
      m_samples.resize(32768);
      m_writer =
          std::jthread([this](std::stop_token stop) { writeTrace(stop); });
    }
    m_thread = std::jthread([this] { run(); });
  }

  // 已投递的请求全部回投后才释放调度器，避免场景回调访问已销毁对象。
  ~SkillSchedule() {
    {
      std::lock_guard lock(m_mutex);
      m_closing = true;
      m_wake.notify_one();
    }
    m_thread.join();
    if (m_writer.joinable()) {
      m_writer.request_stop();
      m_traceWake.notify_one();
      m_writer.join();
    }
  }

  // gRPC 只入队，条数和请求字节配额包含所有在途、已回投和待派发任务。
  bool submit(Task task) {
    const auto bytes = sizeof(Work) + task.m_call.SpaceUsedLong();
    std::lock_guard lock(m_mutex);
    if (m_closing || m_count >= m_limits.m_queueEntries ||
        bytes > m_limits.m_queueBytes - m_bytes)
      return false;
    m_tasks.push_back(
        std::make_shared<Work>(std::move(task), bytes, Clock::now()));
    ++m_count;
    m_bytes += bytes;
    m_wake.notify_one();
    return true;
  }

 private:
  // 待派发、等待场景、等待调度线程处理三种状态互斥。
  struct Work {
    Task m_task;                    // 原调用与回执。
    std::size_t m_bytes;            // 入队时计费，完成后按原值归还。
    TimePoint m_due{};              // 本次进入调度队列的时刻。
    TimePoint m_start{};            // 开始向所属场景投递。
    TimePoint m_returned{};         // 场景回投时刻。
    SpaceCommandResult m_result{};  // 只持有本次场景判定。
  };

  // 现场只移动结果并唤醒调度线程，不在场景内处理网络或原单查询。
  void receive(const std::shared_ptr<Work>& work, SpaceCommandResult result) {
    work->m_returned = Clock::now();
    work->m_result = std::move(result);
    std::lock_guard lock(m_mutex);
    m_ready.push_back(work);
    m_wake.notify_one();
  }

  // 每个实际意图记录一行。结束时刻取现场回投，避免混入回复排队。
  void sample(const Work& work) {
    if (!m_trace) return;
    const auto index = m_published.load(std::memory_order_relaxed);
    if (index == m_samples.size()) return;
    const auto& call = work.m_task.m_call;
    const auto& req = call.mining();
    const auto us = [](TimePoint at) {
      return std::chrono::duration_cast<std::chrono::microseconds>(
                 at.time_since_epoch())
          .count();
    };
    m_samples[index] = {call.entry().character(),
                        req.request_id(),
                        req.op(),
                        req.intent_kind(),
                        us(work.m_due),
                        us(work.m_start),
                        us(work.m_returned),
                        req.intent_seq()};
    m_published.store(index + 1, std::memory_order_release);
    m_traceWake.notify_one();
  }

  // 仅演练线程落盘。调度器单向发布已写好的行，不等待磁盘或写线程的锁。
  // Worker 被强退时保留此前已刷出的批次；短时唤醒覆盖通知与休眠间的竞态。
  void writeTrace(std::stop_token stop) {
    std::ofstream file(m_trace, std::ios::app);
    std::size_t next = 0;
    std::mutex idle;
    std::unique_lock lock(idle);
    while (file) {
      m_traceWake.wait_for(lock, Milliseconds(20), [&] {
        return stop.stop_requested() || next < m_published.load();
      });
      const bool closing = stop.stop_requested();
      const auto end = m_published.load(std::memory_order_acquire);
      if (next < end) {
        while (next < end) {
          const auto& row = m_samples[next++];
          file << row.m_who << '\t' << row.m_request << '\t' << row.m_op << '\t'
               << row.m_kind << '\t' << row.m_due << '\t' << row.m_start
               << '\t' << row.m_end << '\t' << row.m_intent << '\n';
        }
        file.flush();
      }
      if (closing || next == m_samples.size()) return;
    }
  }

  // 先接收场景回投，再按入队顺序派发；仅没有可运行任务时才等唤醒。
  void run() {
    std::unique_lock lock(m_mutex);
    while (!m_closing || m_count) {
      if (!m_ready.empty()) {
        auto work = std::move(m_ready.front());
        m_ready.pop_front();
        lock.unlock();
        try {
          m_finish(work->m_task, work->m_result);
        } catch (const std::exception&) {
          work->m_task.m_reply({});
        }
        sample(*work);
        work->m_result = {};
        lock.lock();
        --m_count;
        m_bytes -= work->m_bytes;
        continue;
      }
      if (m_tasks.empty()) {
        m_wake.wait(lock);
        continue;
      }
      auto work = std::move(m_tasks.front());
      m_tasks.pop_front();
      const bool start = !m_closing && Clock::now() < work->m_task.m_until;
      lock.unlock();
      work->m_start = Clock::now();
      auto admission = Admission::Expired;
      try {
        if (start)
          admission =
              m_post(work->m_task, [this, work](SpaceCommandResult step) {
                receive(work, std::move(step));
              });
      } catch (const std::exception&) {
        receive(work, {.m_error = "dispatch_unknown"});
        lock.lock();
        continue;
      }
      if (admission == Admission::Accepted) {
        // 回投即使已到达，也只会由本线程在下一轮完成 RPC。
        if (work->m_task.m_queued) work->m_task.m_queued();
      } else {
        receive(work, {.m_error = start ? std::string("mailbox.") +
                                             Name(admission)
                                       : "dispatch_deadline"});
      }
      lock.lock();
    }
  }

  NetLimits m_limits;              // 条数和请求字节预算。
  Post m_post;                     // 向所属场景异步投递。
  Finish m_finish;                 // 交还场景受理结果。
  std::mutex m_mutex;              // 仅保护调度队列和配额。
  std::condition_variable m_wake;  // 新任务、场景回投或停机。
  bool m_closing = false;          // 停止向场景派发，等待已有回调。
  std::deque<std::shared_ptr<Work>> m_tasks;                // 等待投递。
  std::deque<std::shared_ptr<Work>> m_ready;                // 已回投。
  std::size_t m_bytes = 0;  // 所有受理请求占用的预算。
  std::size_t m_count = 0;  // 包含尚未回投的任务。
  // 意图排队与 Scene 处理分开，均使用同一 Worker 的单调微秒。
  struct Sample {
    Id m_who;        // 角色号。
    Id m_request;    // 原单号。
    int m_op;        // 技能操作。
    int m_kind;      // 0 作业取消，1 起手，2 松手，3 撤回。
    int64_t m_due;   // 调度入队。
    int64_t m_start; // 开始投递。
    int64_t m_end;   // Scene 回投。
    Id m_intent;     // 本绑定的意图序号。
  };
  const char* m_trace;            // 仅在独立演练中设置。
  std::vector<Sample> m_samples;  // 预分配，演练满额后不再追加。
  std::atomic_size_t m_published{0};    // 可供演练线程读取的连续行数。
  std::condition_variable m_traceWake;  // 新采样或收尾时通知。
  std::jthread m_writer;                // 仅演练时启动。
  std::jthread m_thread;                // 停机时先回收调度线程。
};

}  // namespace pop
