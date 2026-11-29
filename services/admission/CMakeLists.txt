# 构建不占用场景线程的角色与席位逻辑，复用世界分片守卫及账号目录连接。
add_library(pop_admission player.cc world.cc scene.cc)
target_include_directories(pop_admission PUBLIC "${PROJECT_SOURCE_DIR}")
target_link_libraries(pop_admission PRIVATE pop_session_mysql pop_cluster_guard
  pop_runtime yaml-cpp::yaml-cpp)
target_compile_options(pop_admission PRIVATE -Wall -Wextra -Wpedantic)
