// 定义显式装配地图的 Space 资源文件和初始实体，路径在配置加载时解析。
#pragma once

#include <string>
#include <vector>

#include "engine/core/types.h"
#include "engine/spatial/spatial_map.h"

namespace pop {

// 地图中实体的控制身份与位姿，既用于出生配置，也用于已发布状态。
struct MapEntity {
  EntityBinding m_binding;  // 实体在本场的有效控制身份。
  Position m_position;      // 右手坐标，Y 向上，长度单位为米。
};

// 一个 Space 启动时固定的资源组合，文件在接收输入前完成加载。
struct MapConfig {
  std::string m_mapFile;            // 离线烘焙后的地图与导航资源。
  std::string m_ruleConfigFile;     // 含资源与规则版本标识的 Protobuf 配置包。
  std::string m_rulesFile;          // 当前规则包的 Lua 源文件。
  float m_viewRadius;               // 观察者在 XZ 平面的可见半径，单位米。
  std::vector<MapEntity> m_spawns;  // 显式预置，可为空。
  float m_nearRadius = 0;         // 精细同步半径（米），零按视距四分之一计算。
};

}  // namespace pop
