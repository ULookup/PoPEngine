# 使用主写库、etcd gRPC 及 AWS C++ SDK 编译独立的集群控制存储适配器。
find_package(etcd-cpp-api CONFIG REQUIRED)
find_package(cpprestsdk CONFIG REQUIRED)
find_package(aws-cpp-sdk-s3 CONFIG REQUIRED)
find_package(aws-cpp-sdk-core CONFIG REQUIRED)
find_path(POP_CLUSTER_MYSQL_INCLUDE mysql.h PATH_SUFFIXES mysql REQUIRED)
find_library(POP_CLUSTER_MYSQL_LIBRARY mysqlclient REQUIRED)
add_library(pop_cluster_guard world_store.cc
  "${PROJECT_SOURCE_DIR}/storage/world_query.cc")
target_include_directories(pop_cluster_guard PUBLIC "${PROJECT_SOURCE_DIR}"
  "${POP_CLUSTER_MYSQL_INCLUDE}")
target_link_libraries(pop_cluster_guard PRIVATE "${POP_CLUSTER_MYSQL_LIBRARY}")

add_executable(cluster_store store.cc world_command.cc directory.cc objects.cc
  "${PROJECT_SOURCE_DIR}/storage/session_mysql.cc"
  "${PROJECT_SOURCE_DIR}/storage/tables/control_guard.cc"
  "${PROJECT_SOURCE_DIR}/storage/tables/space_guard.cc"
  "${PROJECT_SOURCE_DIR}/storage/tables/space_transfer.cc"
  "${PROJECT_SOURCE_DIR}/storage/tables/space_release.cc")
target_link_libraries(cluster_store PRIVATE etcd-cpp-api aws-cpp-sdk-s3 aws-cpp-sdk-core
  cpprestsdk::cpprest pop_cluster_guard)
set_target_properties(cluster_store PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
