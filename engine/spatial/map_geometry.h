// 声明烘焙工具与地图加载器共同使用的格图格式与长度约束。
#pragma once

#include <yaml-cpp/yaml.h>

#include <string>
#include <vector>

#include "engine/core/types.h"

namespace pop::spatial {

// 单块院落地图的平面几何，原点位于第一个格子的西南角。
struct MapGeometry {
  Id m_version;                     // 整份资源的配置版本。
  float m_cellSize;                 // 实体索引的格子边长（米）。
  float m_tileSize;                 // 地图资源瓦片边长（米）。
  float m_wallHeight;               // 阻挡墙从地面向上的高度（米）。
  std::vector<std::string> m_rows;  // 按 +Z 排列的各行，列方向为 +X。

  // 返回地图的 X 尺寸，单位为米。
  float width() const { return m_tileSize * m_rows.front().size(); }
  // 返回地图的 Z 尺寸，单位为米。
  float depth() const { return m_tileSize * m_rows.size(); }
};

// 同一个资源瓦片在 Recast 高度场中的水平体素数。
inline constexpr int VOXELS_PER_TILE = 8;
// 导航高度体素尺寸（米），地板位于世界坐标零高度。
inline constexpr float VOXEL_HEIGHT = 0.1f;
// 单块导航网格一个多边形最多的顶点数。
inline constexpr int VERTS_PER_POLY = 6;

// 校验并读取地图版本、几何范围、瓦片尺寸和阻挡层。
MapGeometry ReadGeometry(const YAML::Node& node);

}  // namespace pop::spatial
