// 隔离演练按网关成功入队时刻记录接收者事件。后台分批输出，缓冲耗尽时
// 统计缺样，不等待文件写入。未配置采集路径时不分配缓冲、不启动线程。
#pragma once

#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#include "engine/core/types.h"
#include "realtime.pb.h"

namespace pop {

// 只用数值复制一条已经提交的公网事件记录，不延长任何消息的生命周期。
class ObserverTrace {
 public:
  // 单个 Gateway 进程的全部状态连接共用一份采集缓冲。
  static ObserverTrace* Get() {
    static const auto* path = std::getenv("GODOGS_GATEWAY_TIMES");
    if (!path || !*path) return nullptr;
    static ObserverTrace trace(std::filesystem::path(path).parent_path());
    return &trace;
  }

  // 网关本机单调微秒。与 Worker 的时间差仅在同机演练有意义。
  static Id Micros() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               Clock::now().time_since_epoch()).count();
  }

  // 对应 ds_delivery.py 的 16 列，成功入队不表示传输完成或客户端已消费。
  void queued(const wire::ObserverView& view, EntityBinding receiver,
              const wire::CombatEvent& event, Id received, std::size_t bytes) {
    const Row row{Micros(), view.space_id(), receiver.m_entity, event.actor_id(),
                  event.root_id(), event.event_seq(), event.commit_seq(),
                  event.owner_epoch(), receiver.m_generation,
                  receiver.m_sessionEpoch, Id(event.stage()), Id(event.segment()),
                  Id(view.published_us()), Id(view.dispatched_us()),
                  received, bytes};
    std::lock_guard lock(m_mutex);
    if (m_rows.size() < CAPACITY)
      m_rows.push_back(row);
    else
      ++m_lost;
  }

 private:
  using Row = std::array<Id, 16>;  // 详见 ds_delivery.py。
  static constexpr std::size_t CAPACITY = 32768;  // 每份缓冲至多 4 MiB。

  // 文件由唯一后台线程持有。停止时等待最后一个缓冲写完。
  explicit ObserverTrace(std::filesystem::path folder) {
    m_rows.reserve(CAPACITY);
    m_thread = std::jthread([this, folder](std::stop_token stop) {
      std::ofstream out(folder / "observer.tsv", std::ios::app);
      std::vector<Row> rows;
      rows.reserve(CAPACITY);
      for (;;) {
        const bool done = stop.stop_requested();
        {
          std::lock_guard lock(m_mutex);
          rows.swap(m_rows);
        }
        for (const auto& row : rows) {
          for (auto n = 0u; n < row.size(); ++n)
            out << row[n] << (n + 1 == row.size() ? '\n' : '\t');
        }
        rows.clear();
        if (done) break;
        std::this_thread::sleep_for(Milliseconds(10));
      }
      std::ofstream(folder / "observer-loss.tsv", std::ios::app)
          << m_lost << '\n';
    });
  }

  std::mutex m_mutex;        // 仅保护当前写入的缓冲与缺样数。
  std::vector<Row> m_rows;   // 多个状态连接的成功入队记录。
  std::size_t m_lost = 0;    // 空间不足时的缺样数。
  std::jthread m_thread;     // 在缓冲释放前停止并完成输出。
};

}  // namespace pop
