# 构建本地空间索引、只读查询库与地图离线烘焙工具。
find_package(Jolt CONFIG REQUIRED)
find_package(recastnavigation CONFIG REQUIRED)

add_library(pop_map_geometry STATIC map_geometry.cc)
target_include_directories(pop_map_geometry PUBLIC "${PROJECT_SOURCE_DIR}")
target_link_libraries(pop_map_geometry PUBLIC yaml-cpp::yaml-cpp)

add_library(pop_spatial spatial_map.cc spatial_grid.cc)
target_include_directories(pop_spatial PUBLIC "${PROJECT_SOURCE_DIR}")
target_link_libraries(pop_spatial PRIVATE pop_map_geometry Jolt::Jolt
  RecastNavigation::Detour)
target_compile_options(pop_spatial PRIVATE -Wall -Wextra -Wpedantic)

add_executable(spatial_bake bake.cc)
target_link_libraries(spatial_bake PRIVATE pop_map_geometry RecastNavigation::Recast)
set(courtyard_map "${CMAKE_CURRENT_BINARY_DIR}/courtyard.map.yaml")
add_custom_command(OUTPUT "${courtyard_map}"
  COMMAND spatial_bake "${CMAKE_CURRENT_SOURCE_DIR}/testdata/courtyard.yaml"
          "${courtyard_map}"
  DEPENDS spatial_bake testdata/courtyard.yaml VERBATIM)
add_custom_target(courtyard_resource ALL DEPENDS "${courtyard_map}")
set(POP_COURTYARD_MAP "${courtyard_map}" PARENT_SCOPE)

if(BUILD_TESTING)
  add_executable(spatial_test spatial_test.cc)
  target_link_libraries(spatial_test PRIVATE pop_spatial)
  add_dependencies(spatial_test courtyard_resource)
  add_test(NAME SpatialQueries COMMAND spatial_test "${courtyard_map}")
endif()
