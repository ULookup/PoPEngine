# 构建按 Space 隔离的 Lua 规则宿主和读取配置所需的 Protobuf 类型。
set(rule_schema "${CMAKE_CURRENT_SOURCE_DIR}/rule_config.proto")
add_custom_command(
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/rule_config.pb.cc"
         "${CMAKE_CURRENT_BINARY_DIR}/rule_config.pb.h"
  COMMAND pop_protoc "-I${CMAKE_CURRENT_SOURCE_DIR}"
          "--cpp_out=${CMAKE_CURRENT_BINARY_DIR}" "${rule_schema}"
  DEPENDS "${rule_schema}" pop_protoc
  VERBATIM)

add_library(pop_space_rules space_rules.cc "${CMAKE_CURRENT_BINARY_DIR}/rule_config.pb.cc")
target_include_directories(pop_space_rules PUBLIC "${PROJECT_SOURCE_DIR}"
  PRIVATE "${LUA_INCLUDE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(pop_space_rules PRIVATE ${LUA_LIBRARIES} pop_protobuf)
target_compile_options(pop_space_rules PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(pop_runtime PRIVATE pop_space_rules)
