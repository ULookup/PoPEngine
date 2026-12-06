// 为持久奖励和道具场景装配世界数据库线程，GameWorker 持有工厂至分片回收。
#pragma once

#include <string>

#include "engine/scene/economy.h"

namespace pop {

// 每个游戏 Worker 共享一个世界执行器，每个 Space 有自己的代次和恢复水位。
SceneEconomyFactory CreateSceneEconomyFactory(std::string instance);

}  // namespace pop
