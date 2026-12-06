# 在角色与世界主写域复用有界 ODB 连接、会话认证和 MySQL 世界守卫。
find_path(POP_ODB_INCLUDE_DIR odb/core.hxx REQUIRED)
find_library(POP_ODB_LIBRARY odb REQUIRED)
find_library(POP_ODB_MYSQL_LIBRARY odb-mysql REQUIRED)
if(NOT TARGET pop_event_channel)
  add_subdirectory("${PROJECT_SOURCE_DIR}/storage/amqp" "${PROJECT_BINARY_DIR}/storage/amqp")
endif()
add_library(pop_assets assets.cc settlement.cc repository.cc delivery.cc)
target_include_directories(pop_assets PUBLIC "${PROJECT_SOURCE_DIR}"
  PRIVATE "${POP_ODB_INCLUDE_DIR}")
target_link_libraries(pop_assets PRIVATE pop_session_mysql pop_cluster_guard
  OpenSSL::Crypto yaml-cpp::yaml-cpp "${POP_ODB_MYSQL_LIBRARY}" "${POP_ODB_LIBRARY}"
  pop_event_channel spdlog::spdlog Threads::Threads)
target_compile_options(pop_assets PRIVATE -Wall -Wextra -Wpedantic)

if(BUILD_TESTING)
  add_executable(asset_delivery_driver "${PROJECT_SOURCE_DIR}/tests/asset_delivery_driver.cc")
  target_link_libraries(asset_delivery_driver PRIVATE pop_assets)
  add_test(NAME AssetFencing COMMAND Python3::Interpreter -B
    "${PROJECT_SOURCE_DIR}/tests/asset_fencing.py" $<TARGET_FILE:asset_delivery_driver>)
  set_tests_properties(AssetFencing PROPERTIES TIMEOUT 150)
endif()
