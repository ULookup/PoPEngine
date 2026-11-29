// 声明在 Scene 分片启动时装配的地图模拟，借用该线程独占的 Lua VM。
#pragma once

#include <memory>

#include "engine/scene/map_config.h"
#include "engine/scene/space_simulation.h"
#include "engine/script/lua_vm.h"

namespace pop {

// 加载并核对本场的地图、导航和规则包；文件或版本错误直接报告给启动方。
std::unique_ptr<SpaceSimulation> CreateMapSimulation(lua_State* vm,
                                                     SpaceId space_id,
                                                     const MapConfig& config);

}  // namespace pop
