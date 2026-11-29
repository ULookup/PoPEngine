// 声明 sample_outbox 的事件登记、租约认领、完成及重放操作。
#pragma once

#include <cstdint>
#include <optional>

#include "engine/core/types.h"
#include "tests/fixtures/phase3/storage/sample_types.h"

namespace odb::mysql {
class transaction;
}

namespace pop {

// 单行 Outbox 的认领结果，事件内容由事务调用方从操作表读取。
struct SampleOutboxLease {
  std::uint64_t m_eventId;     // 稳定事件号，对应原始操作。
  std::uint64_t m_generation;  // 本次认领用于后续条件更新的代次。
  std::uint64_t m_attempt;     // 最近一次人工重开之后的累计认领次数。
};

// 在产生业务结果的事务中登记立即可发布的事件。
void EnqueueSampleOutbox(odb::mysql::transaction& transaction,
                         std::uint64_t event_id);

// 跳过其他事务锁定的行，认领一笔到期事件并返回新的认领代次。
std::optional<SampleOutboxLease> ClaimSampleOutbox(
    odb::mysql::transaction& transaction, Milliseconds lease);

// 当前代次租约仍然有效时标为已发布；过期或被取代时返回 false。
bool MarkSampleOutboxPublished(odb::mysql::transaction& transaction,
                               const OutboxClaim& claim);

// 在本次租约内登记延迟或隔离决定，并使原租约失效。
bool DeferSampleOutbox(odb::mysql::transaction& transaction,
                       const OutboxClaim& claim, Milliseconds delay,
                       bool quarantine);

// 按原事件标识重开隔离项，返回是否确实重开了一行。
bool ReplaySampleOutbox(odb::mysql::transaction& transaction,
                        std::uint64_t event_id);

}  // namespace pop
