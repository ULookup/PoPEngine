// 维护 Space 内的 Grid 成员与实体位置，跨格不影响实体归属。
#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "engine/spatial/spatial_map.h"

namespace pop {
namespace {

// 索引与比较只接受有限坐标，防止 NaN 破坏有序容器的排序。
bool Finite(Position point) {
  return std::isfinite(point.m_x) && std::isfinite(point.m_y) &&
         std::isfinite(point.m_z);
}

}  // namespace

SpatialGrid::SpatialGrid(float cell_size) : m_cellSize(cell_size) {
  if (!std::isfinite(cell_size) || cell_size <= 0) {
    throw std::invalid_argument("grid cell size must be finite and positive");
  }
}

SpatialGrid::Cell SpatialGrid::cell(double x, double z) const {
  return {std::floor(x / m_cellSize), std::floor(z / m_cellSize)};
}

void SpatialGrid::removeFromCell(Id entity, Cell old_cell) {
  auto members = m_members.find(old_cell);
  members->second.erase(entity);
  if (members->second.empty()) {
    m_members.erase(members);
  }
}

void SpatialGrid::upsert(Id entity, Position point) {
  if (!entity || !Finite(point)) {
    throw std::invalid_argument("invalid grid entity or position");
  }
  const auto next_cell = cell(point.m_x, point.m_z);
  auto [position, added] = m_positions.try_emplace(entity, point);
  if (!added) {
    const auto previous = position->second;
    const auto old_cell = cell(previous.m_x, previous.m_z);
    position->second = point;
    if (old_cell == next_cell) {
      return;
    }
    removeFromCell(entity, old_cell);
  }
  m_members[next_cell].insert(entity);
}

void SpatialGrid::erase(Id entity) {
  const auto position = m_positions.find(entity);
  if (position == m_positions.end()) {
    return;
  }
  removeFromCell(entity, cell(position->second.m_x, position->second.m_z));
  m_positions.erase(position);
}

std::vector<Id> SpatialGrid::cellEntities(Position point) const {
  if (!Finite(point)) {
    return {};
  }
  const auto members = m_members.find(cell(point.m_x, point.m_z));
  if (members == m_members.end()) {
    return {};
  }
  return {members->second.begin(), members->second.end()};
}

std::optional<std::vector<Id>> SpatialGrid::candidates(
    Position point, float radius, std::size_t budget) const {
  if (!Finite(point) || !std::isfinite(radius) || radius < 0) {
    return {};
  }
  const double x = point.m_x;
  const double z = point.m_z;
  const auto first = cell(x - radius, z - radius);
  const auto last = cell(x + radius, z + radius);
  std::vector<Id> result;
  for (auto it = m_members.lower_bound(first);
       it != m_members.end() && it->first <= last; ++it) {
    if (!budget) return std::nullopt;
    --budget;
    if (it->first.second < first.second || it->first.second > last.second) {
      continue;
    }
    for (Id entity : it->second) {
      if (!budget) return std::nullopt;
      --budget;
      result.push_back(entity);
    }
  }
  std::sort(result.begin(), result.end());
  return result;
}

std::optional<std::vector<Id>> SpatialGrid::nearby(Position point, float radius,
                                                   std::size_t budget) const {
  auto result = candidates(point, radius, budget);
  if (!result) return {};
  const double squared = double(radius) * radius;
  std::erase_if(*result, [&](Id id) {
    const auto position = m_positions.at(id);
    const double dx = double(position.m_x) - point.m_x;
    const double dz = double(position.m_z) - point.m_z;
    return dx * dx + dz * dz > squared;
  });
  return result;
}

}  // namespace pop
