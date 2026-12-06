// 声明可跨线程借用的地图资源，以及由所属 Scene 分片独占的实体空间索引。
#pragma once

#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "engine/core/types.h"

namespace pop {

// 服务端右手坐标，Y 轴朝上，三个分量均以米为单位。
struct Position {
  float m_x = 0;  // 水平 X 坐标。
  float m_y = 0;  // 竖直坐标。
  float m_z = 0;  // 水平 Z 坐标。

  // 检查两个采样位置是否完全一致。
  bool operator==(const Position&) const = default;
};

// 平面位移首次碰到墙体或地图边缘的位置比例及指向可行走区域的单位法线。
struct SweepContact {
  float m_fraction;  // 沿本次位移的比例，范围为 [0, 1]。
  float m_normalX;   // 接触法线的水平 X 分量。
  float m_normalZ;   // 接触法线的水平 Z 分量。
};

// 经过离线烘焙的不可变地图，多个任务可同时查询同一资源。
class SpatialMap {
 public:
  // 从 spatial_bake 输出的资源加载碰撞几何与导航网格；错误时抛出异常。
  static std::shared_ptr<const SpatialMap> Load(const std::string& path);

  // 释放最后一个地图引用持有的几何和导航数据。
  ~SpatialMap();

  // 返回本版几何、导航和格子布局共有的资源标识。
  Id version() const;

  // 返回实体 Grid 的水平边长，单位为米。
  float cellSize() const;

  // 判断水平位置是否属于地图范围，位置必须具有有限的三个分量。
  bool contains(Position point) const;

  // 查询线段对墙体的首次接触，返回起点至交点占全段的比例。
  std::optional<float> rayFraction(Position from, Position to) const;

  // 沿球心的三维线段扫掠，半径以米计。返回最近阻挡和水平滑动所需法线。
  std::optional<SweepContact> sweep(Position from, Position to,
                                    float radius) const;

  // 返回绕过障碍物的完整导航折线；端点不可达时返回空集合。
  std::vector<Position> findPath(Position from, Position to) const;

 private:
  // 地图 SDK 对象的只读存储，避免向调用方暴露 SDK 头文件。
  struct Data;

  // 接管已完成全部校验的地图资源。
  explicit SpatialMap(std::unique_ptr<Data> data);

  std::unique_ptr<Data> m_data;  // 与地图实例同寿命的几何与导航数据。
};

// 一个 Space 的本地实体索引，按 X/Z 划格，所有写入由场景分片串行执行。
class SpatialGrid {
 public:
  // 创建指定边长的方格索引，边长必须为有限正数，单位为米。
  explicit SpatialGrid(float cell_size);

  // 登记或移动实体；移动跨格时同步移除旧格的成员。
  void upsert(Id entity, Position point);

  // 移除实体，未知标识可重复移除。
  void erase(Id entity);

  // 返回和给定位置同一格的实体，按实体标识排序。
  std::vector<Id> cellEntities(Position point) const;

  // 按标识返回半径（米）内的实体。每访问一格或一名候选各计一项，
  // 超过调用方的工作预算时返回空值，避免将不完整集合解释为实体离开。
  std::optional<std::vector<Id>> nearby(Position point, float radius,
                                        std::size_t budget) const;

  // 列出与查询方框相交的非空格中的候选，调用方从同一帧并行精筛。
  std::optional<std::vector<Id>> candidates(Position point, float radius,
                                            std::size_t budget) const;

 private:
  // 一对取整后的水平格坐标，支持浮点世界坐标的整个有限范围。
  using Cell = std::pair<double, double>;

  // 将有限世界坐标转换为半开格区间的下标。
  Cell cell(double x, double z) const;

  // 从原格解绑实体，释放空格占用的存储。
  void removeFromCell(Id entity, Cell old_cell);

  float m_cellSize;                        // 每格边长（米）。
  std::map<Id, Position> m_positions;      // 当前位置，用于距离精筛。
  std::map<Cell, std::set<Id>> m_members;  // 非空格中的实体成员。
};

}  // namespace pop
