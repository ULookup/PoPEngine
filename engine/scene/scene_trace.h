// 仅在演练中记录一次场景调用。嵌套的同步回调只补齐所在线程的记录，
// 写线程只读取计时值和不可变事件，不持有场景、业务请求或 RPC 的引用。
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "engine/core/types.h"

namespace pop {
namespace wire {
class CombatEvent;
}  // namespace wire

// 一条固定步、步间战斗、单个意图或缺样记录。时间均取本机单调时钟，
// 写出时换算为微秒，零值表示该记录不涉及此阶段。
struct SceneTrace {
  const char* m_kind = "combat";  // 固定字符串，另有 step、skill、loss。
  SpaceId m_space{};              // 所属场景。
  Id m_epoch{};                   // 承载代次。
  Tick m_tick{};                  // 本次对应的移动步。
  TimePoint m_logical{};          // 固定步边界或已选定的场景毫秒。
  TimePoint m_begin{};            // 首次进入本步或开始本条处理。
  TimePoint m_end{};              // 本条处理完成，包括同步回调。
  std::size_t m_skills{};         // 本时点取出的技能条数，含到期失效项。
  TimePoint m_regionsSent{};      // 区域移动派发结束。
  TimePoint m_regionsReady{};     // 区域移动收齐，包括让出和本地补齐。
  TimePoint m_entitiesDone{};     // 实体移动提交结束。
  TimePoint m_finishDone{};       // finishStep 和回执归集结束。
  TimePoint m_regionsDone{};      // 车辆结果收齐并完成区域发布。
  TimePoint m_skillsBegin{};      // 开始处理本时点的技能。
  TimePoint m_combatBegin{};      // 意图处理结束，开始统一推进战斗。
  TimePoint m_combatDone{};       // 战斗和事件投影结束。
  TimePoint m_published{};        // 观察帧已提交至场景通道。
  Id m_who{};                     // 受控角色。
  Id m_request{};                 // 本条指令的原单号。
  Id m_intent{};                  // 绑定内意图序号。
  TimePoint m_queued{};           // 场景邮箱取得该意图的时刻。
  TimePoint m_due{};              // 邮箱校正先后顺序后的执行时刻。
  TimePoint m_returned{};         // 调度器收到意图结果，早于整批发布。
  Id m_firstCommit{};             // 该批首个战斗事件的场景提交号。
  Id m_lastCommit{};              // 该批末个战斗事件的场景提交号。
  TimePoint m_contactsBegin{};    // 进入接触裁定。
  TimePoint m_contactsDone{};     // 离开接触裁定。
  TimePoint m_dispatchBegin{};    // 开始向观察者投影事件。
  TimePoint m_dispatchDone{};     // 本批事件投影结束。
  std::size_t m_loss{};           // 写出队列空间不足造成的本次缺样数。
  Id m_binding{};                 // 已认证会话代次。
  Id m_generation{};              // 实体代次。
  int m_op{};                     // 操作码。
  TimePoint m_schedule{};         // 调度入队。
  TimePoint m_post{};             // 调度器开始投递。
  std::size_t m_exhausted{};      // 原技能计时文件的新增缺样数。
  bool m_expired{};               // 邮箱判定该条取件时已经失效。
  Id m_life{};                    // 本条意图的角色生命代次。
  TimePoint m_taken{};            // 本批技能离开邮箱并返回分片的时刻。
  std::size_t m_applied{};        // 本步实际采用的新移动输入。
  std::size_t m_superseded{};     // 本步同绑定已有更晚候选。
  std::size_t m_inputExpired{};   // 场景判定已经失效的移动候选。
  std::size_t m_invalid{};        // 绑定、序号或控制条件不满足。
  std::int64_t m_cpuMicros{};     // 场景线程 CPU 微秒，取时失败记负值。
  Clock::duration m_occupied{};   // 扣除主动让出分片期间的墙钟耗时。
  std::size_t m_entities{};       // 本步提交时实体数。
  Tick m_saveLag{};               // 受管理场景距离已保存检查点的步数。
  TimePoint m_slice{};            // 本次恢复的开始时刻，不单独输出。
  std::int64_t m_cpuStart{};      // 该段的线程 CPU 起点，不单独输出。

  // 演练按场景提交号只保留一次原始结果，写线程仅输出约定的公开字段。
  std::vector<std::shared_ptr<const wire::CombatEvent>> m_events{};

  // 原技能采样有独立上限。每次只由一个写线程取走新增缺样量。
  static inline std::atomic_size_t s_exhausted{};
  // 只允许同步回调访问当前调用栈中的记录，禁止保存到异步任务。
  static inline thread_local SceneTrace* s_current = nullptr;
};

// 限定当前分片同步调用的采样范围，正常返回和异常展开均恢复原值。
class SceneTraceScope {
 public:
  // 未启用演练时，调用方传空指针，不需要取时钟或生成采样行。
  explicit SceneTraceScope(SceneTrace* row)
      : m_previous(std::exchange(SceneTrace::s_current, row)) {}
  // 回到上层调用的采样范围。
  ~SceneTraceScope() { SceneTrace::s_current = m_previous; }
  // 不允许把当前栈帧的记录移出作用域。
  SceneTraceScope(const SceneTraceScope&) = delete;
  // 每个作用域只对应一次恢复。
  SceneTraceScope& operator=(const SceneTraceScope&) = delete;

 private:
  SceneTrace* m_previous;  // 外层调用已有的记录或空指针。
};

}  // namespace pop
