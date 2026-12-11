// 声明 Worker 应用激活、冻结和恢复命令前在世界分片主库执行的只读授权检查。
#pragma once

#include <mutex>
#include <string>

#include "engine/core/types.h"

namespace pop {

// 同一角色的席位核验与本机 Scene 控制投递串行，避免延迟的原场绑定越过迁出。
std::unique_lock<std::mutex> LockAvatarBinding(Id character);

// 仅当数据库确认本实例及代次的分配或交接时返回，读取失败或失配则抛异常。
void CheckActivation(SpaceId space, const std::string& instance, Id epoch);

// 只有当前已进入复制或冻结阶段的同一笔交接才可冻结源分片。
void CheckFreeze(SpaceId space, const std::string& instance, Id epoch,
                 const std::string& operation);

// 提交前取消已持久确认、源实例仍持有原代次且没有后续交接时才可解除冻结。
void CheckResume(SpaceId space, const std::string& instance, Id epoch,
                 const std::string& operation);

}  // namespace pop
