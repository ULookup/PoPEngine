// 在启用匹配的 Control
// 进程消费持久席位请求。线程销毁时停止取件并等待在途事务完成。
#pragma once

#include <functional>
#include <string>
#include <thread>

#include "engine/core/types.h"

namespace pop {

// 使用 Control 专属的 etcd 候选资格查询，在当前世界任期内执行预约与释放。
// POP_COMMUNITY_MATCH=1 启用本世界的消费线程。
std::jthread StartCommunityControl(
    std::string holder, std::function<Id(const std::string&)> read_candidate);
}  // namespace pop
