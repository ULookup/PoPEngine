// 声明 sample_inbox 的事件身份去重与应用水位更新。
#pragma once

#include <cstdint>

#include "tests/fixtures/phase3/storage/sample_types.h"

namespace odb::mysql {
class transaction;
}

namespace pop {

// 锁定事件并核对首次保存的载荷。待应用返回 true，已应用返回 false，冲突抛异常。
bool ReserveSampleInbox(odb::mysql::transaction& transaction,
                        const SampleEvent& event);

// 将该事件标为已应用，与对应投影更新共用调用方事务。
void MarkSampleInboxApplied(odb::mysql::transaction& transaction,
                            std::uint64_t event_id);

}  // namespace pop
