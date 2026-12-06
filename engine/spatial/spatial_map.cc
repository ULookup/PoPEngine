// 从同一版本的已烘焙资源建立只读 Jolt 墙体和 Detour 单块导航网格。
#include "engine/spatial/spatial_map.h"

#include <DetourAlloc.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>
#include <DetourNavMeshQuery.h>
#include <Jolt/Jolt.h>

// Jolt 要求所有 SDK 子头文件在主头文件之后包含。
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/Memory.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/CollisionDispatch.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/Collision/ShapeFilter.h>
#include <Jolt/RegisterTypes.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "engine/spatial/map_geometry.h"

namespace pop {
namespace {

// Detour 多边形的空下标，与 Recast 烘焙制品保持一致。
constexpr unsigned short EMPTY_INDEX = 0xffff;

// 进程内只初始化一次 Jolt 的分配器和形状派发，地图读者共享只读注册表。
struct GeometryRuntime {
  // 注册墙体、球体及复合形状之间的几何查询。
  GeometryRuntime() {
    JPH::RegisterDefaultAllocator();
    JPH::Factory::sInstance = &m_factory;
    JPH::RegisterTypes();
  }
  // 最后一份地图资源销毁后释放注册表。
  ~GeometryRuntime() {
    JPH::UnregisterTypes();
    JPH::Factory::sInstance = nullptr;
  }
  JPH::Factory m_factory;  // 持有 Jolt 的类型信息。
};

// 将墙的所有格组成静态碰撞树，后续射线查询只读这棵树。
JPH::ShapeRefC MakeWalls(const spatial::MapGeometry& map) {
  static GeometryRuntime runtime;
  const auto half = map.m_tileSize * 0.5f;
  const auto half_height = map.m_wallHeight * 0.5f;
  JPH::ShapeRefC box = new JPH::BoxShape({half, half_height, half}, 0);
  JPH::StaticCompoundShapeSettings walls;
  for (std::size_t z = 0; z < map.m_rows.size(); ++z) {
    const auto& row = map.m_rows[z];
    for (std::size_t x = 0; x < row.size(); ++x) {
      if (row[x] == '#') {
        const JPH::Vec3 center((x + 0.5f) * map.m_tileSize, half_height,
                               (z + 0.5f) * map.m_tileSize);
        walls.AddShape(center, JPH::Quat::sIdentity(), box);
      }
    }
  }
  if (walls.mSubShapes.empty()) {
    return {};
  }
  auto result = walls.Create();
  if (result.HasError()) {
    throw std::runtime_error(result.GetError().c_str());
  }
  return result.Get();
}

// 校验每个凸多边形的顶点数、顶点下标与邻面下标，再交给 Detour。
void CheckPolygons(const std::vector<unsigned short>& polygons, int vertices,
                   int count) {
  constexpr int NVP = spatial::VERTS_PER_POLY;
  for (int i = 0; i < count; ++i) {
    const auto* poly = polygons.data() + i * 2 * NVP;
    int edges = 0;
    while (edges < NVP && poly[edges] != EMPTY_INDEX) {
      if (poly[edges] >= vertices ||
          (poly[NVP + edges] != EMPTY_INDEX && poly[NVP + edges] >= count)) {
        throw std::invalid_argument("invalid navigation index");
      }
      ++edges;
    }
    if (edges < 3) {
      throw std::invalid_argument("navigation polygon requires three vertices");
    }
  }
}

// 导航网格持有 Detour 分配的单块数据，RAII 释放空间。
using NavigationMesh = std::unique_ptr<dtNavMesh, decltype(&dtFreeNavMesh)>;

// 将平台无关的烘焙多边形建成 Detour 查询网格，不在运行时重做体素化。
NavigationMesh LoadNavigation(const YAML::Node& navigation,
                              const spatial::MapGeometry& map,
                              int& polygon_count) {
  const auto vertices =
      navigation["vertices"].as<std::vector<unsigned short>>();
  const auto polygons =
      navigation["polygons"].as<std::vector<unsigned short>>();
  constexpr int NVP = spatial::VERTS_PER_POLY;
  if (vertices.size() % 3 || vertices.size() < 9 ||
      vertices.size() / 3 >= EMPTY_INDEX || polygons.empty() ||
      polygons.size() % (2 * NVP) || polygons.size() / (2 * NVP) >= 0x8000) {
    throw std::invalid_argument("invalid navigation mesh dimensions");
  }
  polygon_count = polygons.size() / (2 * NVP);
  CheckPolygons(polygons, vertices.size() / 3, polygon_count);

  std::vector<unsigned short> flags(polygon_count, 1);
  std::vector<unsigned char> areas(polygon_count, 0);
  dtNavMeshCreateParams params{};
  params.verts = vertices.data();
  params.vertCount = vertices.size() / 3;
  params.polys = polygons.data();
  params.polyFlags = flags.data();
  params.polyAreas = areas.data();
  params.polyCount = polygon_count;
  params.nvp = NVP;
  params.bmin[1] = -spatial::VOXEL_HEIGHT;
  params.bmax[0] = map.width();
  params.bmax[1] = 3;
  params.bmax[2] = map.depth();
  params.cs = map.m_tileSize / spatial::VOXELS_PER_TILE;
  params.ch = spatial::VOXEL_HEIGHT;
  params.walkableHeight = 1.8f;
  params.walkableRadius = params.cs;
  params.buildBvTree = true;

  NavigationMesh mesh(dtAllocNavMesh(), dtFreeNavMesh);
  unsigned char* data = nullptr;
  int bytes = 0;
  if (!mesh || !dtCreateNavMeshData(&params, &data, &bytes)) {
    throw std::runtime_error("Detour mesh creation failed");
  }
  if (dtStatusFailed(mesh->init(data, bytes, DT_TILE_FREE_DATA))) {
    dtFree(data);
    throw std::runtime_error("Detour mesh installation failed");
  }
  return mesh;
}

// 坐标全部为有限数才参与几何计算。
bool Finite(Position point) {
  return std::isfinite(point.m_x) && std::isfinite(point.m_y) &&
         std::isfinite(point.m_z);
}

// 将路径端点投影到相同水平位置的导航表面；墙内、边界外无法取得面。
dtPolyRef FindSurface(const dtNavMeshQuery& query, const dtQueryFilter& filter,
                      Position point, float* surface) {
  constexpr float EXTENT[]{0.01f, 1, 0.01f};
  const float location[]{point.m_x, point.m_y, point.m_z};
  dtPolyRef polygon = 0;
  bool over = false;
  const auto status = query.findNearestPoly(location, EXTENT, &filter, &polygon,
                                            surface, &over);
  if (dtStatusFailed(status) || !polygon ||
      std::abs(point.m_y - surface[1]) > EXTENT[1]) {
    return 0;
  }
  // Detour 的折线可落在凸多边形顶点。边界点投影回同一坐标，
  // 虽然 over 可能为假，下一 Tick 仍须能够从此顶点继续寻路。
  constexpr float EDGE_EPSILON_METERS = 1e-5f;
  const bool on_edge =
      std::hypot(point.m_x - surface[0], point.m_z - surface[2]) <=
      EDGE_EPSILON_METERS;
  return over || on_edge ? polygon : 0;
}

}  // namespace

// 已加载的资源及其边界，只允许在安装至 SpatialMap 前写入。
struct SpatialMap::Data {
  spatial::MapGeometry m_geometry;  // 资源版本、格尺寸以及地图边界。
  JPH::ShapeRefC m_walls;           // 世界原点下的静态墙体形状。
  int m_polygonCount;               // 本块节点数，为每次寻路设置精确预算。
  NavigationMesh m_navigation;      // 所有查询共享的不可变网格。
};

std::shared_ptr<const SpatialMap> SpatialMap::Load(const std::string& path) {
  const auto resource = YAML::LoadFile(path);
  auto map = spatial::ReadGeometry(resource);
  auto walls = MakeWalls(map);
  int polygon_count = 0;
  auto navigation = LoadNavigation(resource["navigation"], map, polygon_count);
  auto data = std::make_unique<Data>(Data{
      .m_geometry = std::move(map),
      .m_walls = std::move(walls),
      .m_polygonCount = polygon_count,
      .m_navigation = std::move(navigation),
  });
  return std::shared_ptr<const SpatialMap>(new SpatialMap(std::move(data)));
}

SpatialMap::SpatialMap(std::unique_ptr<Data> data) : m_data(std::move(data)) {}
SpatialMap::~SpatialMap() = default;

Id SpatialMap::version() const { return m_data->m_geometry.m_version; }
float SpatialMap::cellSize() const { return m_data->m_geometry.m_cellSize; }

bool SpatialMap::contains(Position point) const {
  return Finite(point) && point.m_x >= 0 && point.m_z >= 0 &&
         point.m_x < m_data->m_geometry.width() &&
         point.m_z < m_data->m_geometry.depth();
}

std::optional<float> SpatialMap::rayFraction(Position from, Position to) const {
  if (!m_data->m_walls || !Finite(from) || !Finite(to)) {
    return {};
  }
  const JPH::Vec3 start(from.m_x, from.m_y, from.m_z);
  const JPH::Vec3 end(to.m_x, to.m_y, to.m_z);
  const JPH::RayCast ray(start - m_data->m_walls->GetCenterOfMass(),
                         end - start);
  JPH::RayCastResult hit;
  if (!m_data->m_walls->CastRay(ray, JPH::SubShapeIDCreator{}, hit)) {
    return {};
  }
  return hit.mFraction;
}

std::optional<SweepContact> SpatialMap::sweep(Position from, Position to,
                                              float radius) const {
  if (!Finite(from) || !Finite(to) || !std::isfinite(radius) || radius <= 0 ||
      from == to) {
    return {};
  }
  std::optional<SweepContact> contact;
  const auto& geometry = m_data->m_geometry;
  const float dx = to.m_x - from.m_x;
  const float dy = to.m_y - from.m_y;
  const float dz = to.m_z - from.m_z;
  // 场景边界不在烘焙墙树中，碰到边界时同样保留切向位移。
  auto boundary = [&](float distance, float travel, float nx, float nz) {
    if (travel <= 0 || distance > travel) return;
    const float fraction = std::max(0.0f, distance / travel);
    if (!contact || fraction < contact->m_fraction) {
      contact = SweepContact{fraction, nx, nz};
    }
  };
  boundary(from.m_x - radius, -dx, 1, 0);
  boundary(geometry.width() - radius - from.m_x, dx, -1, 0);
  boundary(from.m_z - radius, -dz, 0, 1);
  boundary(geometry.depth() - radius - from.m_z, dz, 0, -1);
  if (!m_data->m_walls) return contact;

  const JPH::SphereShape sphere(radius);
  const JPH::Vec3 start(from.m_x, from.m_y, from.m_z);
  const JPH::ShapeCast cast(&sphere, JPH::Vec3::sOne(),
                            JPH::Mat44::sTranslation(start), {dx, dy, dz});
  JPH::ClosestHitCollisionCollector<JPH::CastShapeCollector> hit;
  JPH::CollisionDispatch::sCastShapeVsShapeWorldSpace(
      cast, {}, m_data->m_walls, JPH::Vec3::sOne(), {},
      JPH::Mat44::sTranslation(m_data->m_walls->GetCenterOfMass()), {}, {},
      hit);
  if (hit.HadHit()) {
    const auto normal = -hit.mHit.mPenetrationAxis;
    const float length = std::hypot(normal.GetX(), normal.GetZ());
    if (normal.Dot({dx, dy, dz}) < 0 &&
        (!contact || hit.mHit.mFraction < contact->m_fraction)) {
      contact = SweepContact{hit.mHit.mFraction,
                             length > 0 ? normal.GetX() / length : 0,
                             length > 0 ? normal.GetZ() / length : 0};
    }
  }
  return contact;
}

std::vector<Position> SpatialMap::findPath(Position from, Position to) const {
  if (!contains(from) || !contains(to)) {
    return {};
  }
  // dtNavMeshQuery 自带可写的节点池，每次计算独占，地图网格仍可共享。
  dtNavMeshQuery query;
  const auto count = m_data->m_polygonCount;
  if (dtStatusFailed(
          query.init(m_data->m_navigation.get(), std::max(count, 8)))) {
    throw std::runtime_error("Detour query initialization failed");
  }
  dtQueryFilter filter;
  float start[3]{}, end[3]{};
  auto first = FindSurface(query, filter, from, start);
  auto last = FindSurface(query, filter, to, end);
  if (!first || !last) {
    return {};
  }
  std::vector<dtPolyRef> corridor(count);
  int length = 0;
  const auto path_status = query.findPath(first, last, start, end, &filter,
                                          corridor.data(), &length, count);
  if (dtStatusFailed(path_status) || !length || corridor[length - 1] != last) {
    return {};
  }

  const int capacity = length + 2;
  std::vector<float> corners(3 * capacity);
  int corner_count = 0;
  const auto corner_status = query.findStraightPath(
      start, end, corridor.data(), length, corners.data(), nullptr, nullptr,
      &corner_count, capacity);
  if (dtStatusFailed(corner_status) ||
      dtStatusDetail(corner_status, DT_BUFFER_TOO_SMALL)) {
    return {};
  }
  std::vector<Position> path;
  path.reserve(corner_count);
  for (int i = 0; i < corner_count; ++i) {
    path.push_back({corners[3 * i], corners[3 * i + 1], corners[3 * i + 2]});
  }
  return path;
}

}  // namespace pop
