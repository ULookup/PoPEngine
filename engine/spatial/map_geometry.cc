// 校验小地图资源的共同几何，使碰撞和导航使用同一坐标与版本。
#include "engine/spatial/map_geometry.h"

#include <cmath>
#include <stdexcept>

namespace pop::spatial {

MapGeometry ReadGeometry(const YAML::Node& node) {
  MapGeometry geometry{.m_version = node["version"].as<Id>(),
                       .m_cellSize = node["cell_size_m"].as<float>(),
                       .m_tileSize = node["tile_size_m"].as<float>(),
                       .m_wallHeight = node["wall_height_m"].as<float>(),
                       .m_rows = node["tiles"].as<std::vector<std::string>>()};
  // 单块地图最多 512×512 个体素，控制烘焙的内存与导航索引范围。
  if (!geometry.m_version || !std::isfinite(geometry.m_cellSize) ||
      geometry.m_cellSize <= 0 || !std::isfinite(geometry.m_tileSize) ||
      geometry.m_tileSize < 0.25f || geometry.m_tileSize > 16 ||
      !std::isfinite(geometry.m_wallHeight) || geometry.m_wallHeight <= 0 ||
      geometry.m_wallHeight > 64 || geometry.m_rows.empty() ||
      geometry.m_rows.size() > 64) {
    throw std::invalid_argument("invalid map version, bounds or scale");
  }
  const auto width = geometry.m_rows.front().size();
  if (!width || width > 64) {
    throw std::invalid_argument("invalid map width");
  }
  for (const auto& row : geometry.m_rows) {
    if (row.size() != width ||
        row.find_first_not_of(".#") != std::string::npos) {
      throw std::invalid_argument("tiles must be a rectangle of . and #");
    }
  }
  return geometry;
}

}  // namespace pop::spatial
