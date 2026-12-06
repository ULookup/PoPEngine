# 编译 Platform 的关系、在线频道和匹配事务入口，复用已有世界分片连接池。
add_library(pop_community community.cc control.cc)
target_include_directories(pop_community PRIVATE "${PROJECT_SOURCE_DIR}" "${PROJECT_BINARY_DIR}")
target_link_libraries(pop_community PRIVATE pop_assets pop_business_proto yaml-cpp::yaml-cpp spdlog::spdlog Threads::Threads)
target_compile_options(pop_community PRIVATE -Wall -Wextra -Wpedantic)
