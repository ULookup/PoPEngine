# 构建按 Space 隔离的 Lua 规则宿主，并将样例移动配置编译为二进制制品。
set(rule_schema "${CMAKE_CURRENT_SOURCE_DIR}/rule_config.proto")
add_custom_command(
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/rule_config.pb.cc"
         "${CMAKE_CURRENT_BINARY_DIR}/rule_config.pb.h"
  COMMAND pop_protoc "-I${CMAKE_CURRENT_SOURCE_DIR}"
          "--cpp_out=${CMAKE_CURRENT_BINARY_DIR}" "${rule_schema}"
  DEPENDS "${rule_schema}" pop_protoc
  VERBATIM)

# 根据当前工程统一的版本化配置 Schema 编译一个移动制品。
function(pack_movement_config source output)
  add_custom_command(
    OUTPUT "${output}"
    COMMAND "${CMAKE_COMMAND}" "-DPROTOC=$<TARGET_FILE:pop_protoc>"
            "-DSOURCE=${source}" "-DSCHEMA=${rule_schema}"
            "-DOUTPUT=${output}" -P "${CMAKE_CURRENT_SOURCE_DIR}/pack_config.cmake"
    DEPENDS "${source}" "${rule_schema}" pack_config.cmake pop_protoc
    VERBATIM)
endfunction()
set(sample_config "${CMAKE_CURRENT_BINARY_DIR}/movement.pb")
pack_movement_config("${CMAKE_CURRENT_SOURCE_DIR}/rules/movement.textproto" "${sample_config}")

add_library(pop_space_rules space_rules.cc "${CMAKE_CURRENT_BINARY_DIR}/rule_config.pb.cc"
  "${sample_config}")
target_include_directories(pop_space_rules PUBLIC "${PROJECT_SOURCE_DIR}"
  PRIVATE "${LUA_INCLUDE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(pop_space_rules PRIVATE ${LUA_LIBRARIES} pop_protobuf)
target_compile_options(pop_space_rules PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(pop_runtime PRIVATE pop_space_rules)

if(BUILD_TESTING)
  add_executable(space_rules_test space_rules_test.cc)
  target_link_libraries(space_rules_test PRIVATE pop_runtime pop_space_rules)
  add_test(NAME LuaSpaceRules COMMAND space_rules_test "${sample_config}"
    "${CMAKE_CURRENT_SOURCE_DIR}/rules/movement.lua")
  set_tests_properties(LuaSpaceRules PROPERTIES TIMEOUT 5)

  set(other_config "${CMAKE_CURRENT_BINARY_DIR}/second_space.pb")
  pack_movement_config("${CMAKE_CURRENT_SOURCE_DIR}/testdata/second_space.textproto" "${other_config}")
  add_executable(space_rule_binding_test "${PROJECT_SOURCE_DIR}/tests/space_rule_binding_test.cc"
    "${other_config}")
  target_link_libraries(space_rule_binding_test PRIVATE pop_runtime)
  add_dependencies(space_rule_binding_test courtyard_resource)
  add_test(NAME SpaceRuleBinding COMMAND space_rule_binding_test
    "${PROJECT_BINARY_DIR}/courtyard_worker.yaml" "${other_config}"
    "${CMAKE_CURRENT_SOURCE_DIR}/testdata/second_space.lua")
  set_tests_properties(SpaceRuleBinding PROPERTIES TIMEOUT 12)
endif()
