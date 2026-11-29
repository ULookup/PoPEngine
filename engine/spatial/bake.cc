// 将版本化院落格图离线烘焙为 Recast 多边形网格与共用阻挡几何包。
#include <Recast.h>

#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

#include "engine/spatial/map_geometry.h"

namespace pop::spatial {
namespace {

// 只将可行走格的水平地面三角形放进高度场，墙在导航网格中形成孔洞。
void Rasterize(rcContext& context, rcHeightfield& field,
               const MapGeometry& geometry) {
  constexpr unsigned char AREAS[]{RC_WALKABLE_AREA, RC_WALKABLE_AREA};
  constexpr int TRIANGLES[]{0, 1, 2, 0, 2, 3};
  const auto size = geometry.m_tileSize;
  for (std::size_t z = 0; z < geometry.m_rows.size(); ++z) {
    const auto& row = geometry.m_rows[z];
    for (std::size_t x = 0; x < row.size(); ++x) {
      if (row[x] == '#') {
        continue;
      }
      const float x0 = x * size;
      const float z0 = z * size;
      const float x1 = (x + 1) * size;
      const float z1 = (z + 1) * size;
      const float verts[]{x0, 0, z0, x0, 0, z1, x1, 0, z1, x1, 0, z0};
      if (!rcRasterizeTriangles(&context, verts, 4, TRIANGLES, AREAS, 2,
                                field)) {
        throw std::runtime_error("Recast ground rasterization failed");
      }
    }
  }
}

// 烘焙单层可行走地面。网格顶点和邻接表一起保存在同一资源包中。
void Bake(YAML::Node& resource, const MapGeometry& map) {
  rcContext context(false);
  rcHeightfield heightfield;
  const float min[]{0, -VOXEL_HEIGHT, 0};
  const float max[]{map.width(), 3, map.depth()};
  const int width = map.m_rows.front().size() * VOXELS_PER_TILE;
  const int height = map.m_rows.size() * VOXELS_PER_TILE;
  const float voxel_size = map.m_tileSize / VOXELS_PER_TILE;
  if (!rcCreateHeightfield(&context, heightfield, width, height, min, max,
                           voxel_size, VOXEL_HEIGHT)) {
    throw std::runtime_error("Recast heightfield creation failed");
  }
  Rasterize(context, heightfield, map);

  rcCompactHeightfield compact;
  rcContourSet contours;
  rcPolyMesh mesh;
  // 站立高度 1.8 米；此平面格图采用一体素的水平安全边距。
  if (!rcBuildCompactHeightfield(&context, 18, 0, heightfield, compact) ||
      !rcErodeWalkableArea(&context, 1, compact) ||
      !rcBuildDistanceField(&context, compact) ||
      !rcBuildRegions(&context, compact, 0, 0, 0) ||
      !rcBuildContours(&context, compact, 0.1f, 0, contours) ||
      !rcBuildPolyMesh(&context, contours, VERTS_PER_POLY, mesh) ||
      !mesh.npolys) {
    throw std::runtime_error("map does not produce a Recast polygon mesh");
  }
  auto navigation = resource["navigation"];
  navigation["vertices"] =
      std::vector<unsigned short>(mesh.verts, mesh.verts + mesh.nverts * 3);
  navigation["polygons"] = std::vector<unsigned short>(
      mesh.polys, mesh.polys + mesh.npolys * 2 * mesh.nvp);
  navigation["vertices"].SetStyle(YAML::EmitterStyle::Flow);
  navigation["polygons"].SetStyle(YAML::EmitterStyle::Flow);
}

}  // namespace
}  // namespace pop::spatial

// 从源文件读取格图，只有整张地图成功烘焙后才写入制品文件。
int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "usage: spatial_bake source.yaml map.yaml\n";
    return 2;
  }
  try {
    auto resource = YAML::LoadFile(argv[1]);
    const auto geometry = pop::spatial::ReadGeometry(resource);
    pop::spatial::Bake(resource, geometry);
    std::ofstream output(argv[2]);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output << "# 烘焙后的碰撞与导航地图，坐标单位为米。\n" << resource << '\n';
    output.close();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
