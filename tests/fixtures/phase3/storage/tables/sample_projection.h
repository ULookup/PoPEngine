// 声明 sample_projection 按版本更新绝对值及查询不同事件应用次数的接口。
#pragma once

#include <cstdint>

#include "tests/fixtures/phase3/storage/sample_types.h"

namespace odb::mysql {
class transaction;
}

namespace pop {

// 已取得 Inbox 去重资格后调用；迟到事件累计应用次数并保留较新版本值。
void ApplySampleProjection(odb::mysql::transaction& transaction,
                           const SampleEvent& event);

// 返回该聚合已消费的不同事件数，尚无投影行时为零。
std::uint64_t ReadProjectionApplications(odb::mysql::transaction& transaction,
                                         std::uint64_t aggregate_id);

}  // namespace pop
