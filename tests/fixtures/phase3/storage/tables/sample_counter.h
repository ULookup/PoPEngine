// 声明 sample_counter 的加锁更新，调用期间锁由传入事务持有。
#pragma once

#include <optional>

#include "tests/fixtures/phase3/storage/sample_types.h"

namespace odb::mysql {
class transaction;
}

namespace pop {

// 创建或锁定计数行，增加值及版本并返回数据库时钟采样。溢出返回空值。
std::optional<SampleEvent> IncrementSampleCounter(
    odb::mysql::transaction& transaction, const SampleCommand& command);

}  // namespace pop
