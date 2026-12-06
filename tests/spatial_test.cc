// 验证跨格后的成员、Jolt 墙体射线和绕过同一墙体的完整 Detour 路径。
#include <cmath>
#include <iostream>
#include <stdexcept>

#include "engine/spatial/spatial_map.h"

namespace pop {
namespace {

// 报出失败行为，方便独立定位坐标、碰撞或导航偏差。
void Require(bool valid, const char* reason) {
  if (!valid) {
    throw std::runtime_error(reason);
  }
}

// 跨越 X=2 的边界后，旧格和相邻观察者的距离查询均反映新位置。
void CrossBoundary(const SpatialMap& map) {
  SpatialGrid grid(map.cellSize());
  const Position old_position{1, 0, 1};
  const Position adjacent{1.9f, 0, 1};
  const Position new_position{2.1f, 0, 1};
  grid.upsert(7, old_position);
  grid.upsert(8, adjacent);
  grid.upsert(7, new_position);
  const auto left = grid.cellEntities(old_position);
  const auto right = grid.cellEntities(new_position);
  const auto visible = grid.nearby(adjacent, 0.3f, 4);
  Require(left == std::vector<Id>{8}, "old grid still contains entity 7");
  Require(right == std::vector<Id>{7}, "entity 7 missing from new grid");
  Require(visible == std::vector<Id>{7, 8}, "AOI failed across grid edge");
  const auto limited = grid.nearby(adjacent, 0.3f, 3);
  Require(!limited, "over-budget AOI returned a partial visible set");
}

// 同一资源提供遮挡与绕行；导航折线的每个线段都不能穿过 Jolt 墙体。
void QueryMap(const SpatialMap& map) {
  const Position west{2, 1, 6};
  const Position east{12, 1, 6};
  const auto hit = map.rayFraction(west, east);
  Require(hit && std::abs(*hit - 0.4f) < 0.001f,
          "Jolt did not hit wall at x=6");
  const auto clear = map.rayFraction({1, 0, 1}, {11, 0, 1});
  Require(!clear, "open corridor is blocked");

  // 中心线从墙角外通过，球体边缘应在 X=6 之前接触，并返回可用于滑动的法线。
  const auto corner = map.sweep({2, 0, 3.8f}, {12, 0, 3.8f}, 0.35f);
  Require(corner && corner->m_fraction < 0.4f && corner->m_fraction > 0.35f &&
              corner->m_normalX < 0 && corner->m_normalZ < 0,
          "shape sweep missed rounded contact at the wall corner");

  const auto path = map.findPath({2, 0, 6}, {12, 0, 6});
  Require(path.size() > 2, "Detour did not find a route around the wall");
  Require(std::abs(path.front().m_x - 2) < 0.001f &&
              std::abs(path.back().m_x - 12) < 0.001f,
          "route has incorrect endpoints");
  for (std::size_t i = 1; i < path.size(); ++i) {
    const auto crosses_wall = map.rayFraction(path[i - 1], path[i]);
    Require(!crosses_wall, "Detour route cuts through the collision wall");
  }
  const auto blocked = map.findPath({2, 0, 6}, {7, 0, 6});
  Require(blocked.empty(), "Detour accepted endpoint inside wall");
}

}  // namespace
}  // namespace pop

// 使用实际离线制品运行，与正式场景共用地图加载和查询入口。
int main(int argc, char** argv) {
  try {
    if (argc != 2) {
      throw std::runtime_error("expected path to baked courtyard map");
    }
    const auto map = pop::SpatialMap::Load(argv[1]);
    pop::CrossBoundary(*map);
    pop::QueryMap(*map);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
