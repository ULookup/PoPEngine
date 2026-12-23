# Godogs 由 PoPEngine 的同一组进程承载。车辆模拟复用引擎空间库与 Jolt。
target_sources(pop_runtime PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/region_simulation.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/region_step.cc")
target_sources(pop_spatial PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/vehicle_dynamics.cc")
target_include_directories(pop_spatial PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
# 公开头包含角色姿态。场景、会话和网关必须使用同一份类型。
target_include_directories(pop_runtime PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")

# 定向用例仅在明确要求构建时装配，正式进程不依赖测试源码。
if(POP_BUILD_SESSIONS AND EXISTS "${PROJECT_SOURCE_DIR}/tests/godogs_combat_delivery_driver.cc")
  add_executable(godogs_combat_delivery_driver EXCLUDE_FROM_ALL
    "${PROJECT_SOURCE_DIR}/tests/godogs_combat_delivery_driver.cc")
  target_include_directories(godogs_combat_delivery_driver PRIVATE
    "${PROJECT_BINARY_DIR}/engine/session" "${PROJECT_BINARY_DIR}")
  target_link_libraries(godogs_combat_delivery_driver PRIVATE pop_sessions
    pop_runtime pop_control_endpoints pop_business_proto pop_protobuf ${control_grpc})
  set_target_properties(godogs_combat_delivery_driver PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
endif()

if(EXISTS "${PROJECT_SOURCE_DIR}/tests/godogs_timeline.cc")
  add_executable(godogs_timeline EXCLUDE_FROM_ALL
    "${PROJECT_SOURCE_DIR}/tests/godogs_timeline.cc")
  target_include_directories(godogs_timeline PRIVATE
    "${PROJECT_BINARY_DIR}" "${LUA_INCLUDE_DIR}")
  target_link_libraries(godogs_timeline PRIVATE pop_runtime pop_spatial
    pop_space_rules pop_protobuf yaml-cpp::yaml-cpp)
  set_target_properties(godogs_timeline PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
endif()
