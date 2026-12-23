// 由 Platform 的内部 gRPC 监听器持有战斗持久化服务。
#pragma once

#include <memory>

#include "combat_store.grpc.pb.h"

namespace pop {

// 创建处理战斗提交、恢复分页和历史原单查询的服务。
std::unique_ptr<grpc::Service> MakeCombatStore();

}  // namespace pop
