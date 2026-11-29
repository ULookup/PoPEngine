// 定义计数命令、已提交事件、调用结果和投递认领等不依赖数据库驱动的值类型。
#pragma once

#include <cstdint>

namespace pop {

// 一次正向计数命令；重试必须复用原操作号和全部参数。
struct SampleCommand {
  std::uint64_t m_operationId;  // 提交前由调用方保存的稳定标识。
  std::uint64_t m_aggregateId;  // 同一分片内的计数器标识。
  std::uint64_t m_delta;        // 本次要增加的正整数。
};

// 样例每次操作发布一个携带已提交绝对值的事件。
struct SampleEvent {
  std::uint64_t m_eventId = 0;        // 此样例一笔操作恰好一个事件。
  std::uint64_t m_operationId = 0;    // 首次提交使用的稳定业务标识。
  std::uint64_t m_aggregateId = 0;    // 计数器标识。
  std::uint64_t m_version = 0;        // 聚合内从 1 开始的提交序号。
  std::uint64_t m_value = 0;          // 该版本的绝对计数。
  std::uint64_t m_committedAtMs = 0;  // 事务写入事件时的数据库 Unix 毫秒。
};

// 命令受理、权威查询与提交结果各自的完成状态。
enum class SampleStatus {
  Committed,    // 查到或新提交了原操作的结果。
  Missing,      // 本次权威查询尚未发现已提交操作。
  Rejected,     // 截止、参数冲突、非法输入或计数超出范围。
  Unknown,      // 已发起提交但结果未知，沿原标识查询。
  Unavailable,  // 本次访问未进入提交或未能读到权威结果，可重试。
};

// 值类型结果，只有 Committed 携带已提交事件。
struct SampleResult {
  SampleStatus m_status;  // 当前调用的结论。
  SampleEvent m_event;    // 可供调用方按版本安装的持久状态。
};

// 一次 Outbox 认领，由数据库分配单行递增代次，过期后可重新认领。
struct OutboxClaim {
  SampleEvent m_event;         // 待发布的持久事件。
  std::uint64_t m_generation;  // 此次认领的隔离标识。
  std::uint64_t m_attempt;     // 从上一次人工重放开始计数的尝试次数。
};

}  // namespace pop
