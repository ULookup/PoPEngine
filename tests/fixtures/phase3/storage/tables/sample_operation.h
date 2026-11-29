// 定义 sample_operation 的持久业务记录及事务内访问，ODB 映射位于同名 .odb。
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "tests/fixtures/phase3/storage/sample_types.h"

namespace odb {
namespace mysql {
class transaction;
}  // namespace mysql
}  // namespace odb

namespace pop {
// 重试身份、请求参数与首次成功后不可变的业务结果。
struct SampleOperation {
  unsigned long long m_operationId;    // 提交前保存的稳定操作号。
  unsigned long long m_aggregateId;    // 原命令指定的聚合。
  unsigned long long m_delta;          // 原命令指定的增量，供重试核对。
  unsigned long long m_version;        // 聚合版本，零仅存在于创建事务内。
  unsigned long long m_value;          // 此版本的完整计数。
  unsigned long long m_committedAtMs;  // 事务内数据库采样的 Unix 毫秒。

  // 转为这个样例操作所对应的唯一事件信封。
  SampleEvent event() const;
  // 用计数器刚提交到本事务的值补全操作结果，沿 ODB 映射写回同一行。
  void complete(odb::mysql::transaction& transaction,
                const SampleEvent& result);
};

// 创建占位或者锁定已有操作，原操作参数保持第一次受理时的取值。
SampleOperation ReserveSampleOperation(odb::mysql::transaction& transaction,
                                       const SampleCommand& command);

// 按操作号读已提交记录；未找到返回 false，找到时填充 operation。
bool FindSampleOperation(odb::mysql::transaction& transaction,
                         std::uint64_t operation_id,
                         SampleOperation& operation);

// 读指定聚合的最新已提交事件并填充 event，无记录时返回 false。
bool LatestSampleEvent(odb::mysql::transaction& transaction,
                       std::uint64_t aggregate_id, SampleEvent& event);

// 按版本升序返回 (after_version, through_version] 内至多 limit 个持久事件。
std::vector<SampleEvent> ReadSampleEvents(odb::mysql::transaction& transaction,
                                          std::uint64_t aggregate_id,
                                          std::uint64_t after_version,
                                          std::uint64_t through_version,
                                          std::size_t limit);

}  // namespace pop
