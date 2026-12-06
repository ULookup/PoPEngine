# 仅在启用测试时装配样例地图、规则和 Worker 配置，并注册依赖它们的场景用例。
set(scene_source "${CMAKE_CURRENT_LIST_DIR}/fixtures/scene")
set(scene_output "${PROJECT_BINARY_DIR}/tests/fixtures/scene")
set(rule_schema "${PROJECT_SOURCE_DIR}/engine/script/rule_config.proto")
set(scene_map "${scene_output}/courtyard.map.yaml")
set(scene_worker_config "${scene_output}/courtyard_worker.yaml")

add_custom_command(OUTPUT "${scene_map}"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${scene_output}"
  COMMAND spatial_bake "${scene_source}/courtyard.yaml" "${scene_map}"
  DEPENDS spatial_bake "${scene_source}/courtyard.yaml" VERBATIM)

foreach(package IN ITEMS movement second_space combat combat_reversed)
  add_custom_command(OUTPUT "${scene_output}/${package}.pb"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${scene_output}"
    COMMAND "${CMAKE_COMMAND}" "-DPROTOC=$<TARGET_FILE:pop_protoc>"
            "-DSOURCE=${scene_source}/${package}.textproto" "-DSCHEMA=${rule_schema}"
            "-DOUTPUT=${scene_output}/${package}.pb" -P "${CMAKE_CURRENT_LIST_DIR}/pack_rule.cmake"
    DEPENDS "${scene_source}/${package}.textproto" "${rule_schema}"
            "${CMAKE_CURRENT_LIST_DIR}/pack_rule.cmake" pop_protoc VERBATIM)
endforeach()

# Lua 和 YAML 使用同目录相对路径，整份输出可复制给隔离的多进程驱动。
add_custom_command(
  OUTPUT "${scene_worker_config}" "${scene_output}/movement.lua" "${scene_output}/second_space.lua" "${scene_output}/combat.lua"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${scene_output}"
  COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${scene_source}/courtyard_worker.yaml"
          "${scene_source}/movement.lua" "${scene_source}/second_space.lua" "${scene_source}/combat.lua" "${scene_output}"
  DEPENDS "${scene_source}/courtyard_worker.yaml" "${scene_source}/movement.lua"
          "${scene_source}/second_space.lua" "${scene_source}/combat.lua" VERBATIM)
add_custom_target(scene_fixtures DEPENDS "${scene_map}" "${scene_worker_config}"
  "${scene_output}/movement.pb" "${scene_output}/movement.lua"
  "${scene_output}/second_space.pb" "${scene_output}/second_space.lua"
  "${scene_output}/combat.pb" "${scene_output}/combat_reversed.pb" "${scene_output}/combat.lua")

add_executable(spatial_test tests/spatial_test.cc)
target_link_libraries(spatial_test PRIVATE pop_spatial)
add_test(NAME SpatialQueries COMMAND spatial_test "${scene_map}")

add_executable(map_commit_test tests/map_commit_test.cc)
target_link_libraries(map_commit_test PRIVATE pop_runtime)
add_test(NAME SceneMapCommit COMMAND map_commit_test "${scene_worker_config}")

add_executable(combat_scene_test tests/combat_scene_test.cc)
target_link_libraries(combat_scene_test PRIVATE pop_runtime)
add_test(NAME CombatScene COMMAND combat_scene_test "${scene_worker_config}")
set_tests_properties(CombatScene PROPERTIES TIMEOUT 15)

add_executable(space_rules_test tests/space_rules_test.cc)
target_link_libraries(space_rules_test PRIVATE pop_runtime pop_space_rules)
add_test(NAME LuaSpaceRules COMMAND space_rules_test
  "${scene_output}/movement.pb" "${scene_output}/movement.lua"
  "${scene_output}/combat.pb" "${scene_output}/combat.lua")
set_tests_properties(LuaSpaceRules PROPERTIES TIMEOUT 5)

add_executable(space_rule_binding_test tests/space_rule_binding_test.cc)
target_link_libraries(space_rule_binding_test PRIVATE pop_runtime)
add_test(NAME SpaceRuleBinding COMMAND space_rule_binding_test "${scene_worker_config}"
  "${scene_output}/second_space.pb" "${scene_output}/second_space.lua")
set_tests_properties(SpaceRuleBinding PROPERTIES TIMEOUT 12)

add_executable(space_checkpoint_test tests/space_checkpoint_test.cc)
target_link_libraries(space_checkpoint_test PRIVATE pop_runtime)
add_test(NAME SpaceCheckpointBoundary COMMAND space_checkpoint_test "${scene_worker_config}")
set_tests_properties(SpaceCheckpointBoundary PROPERTIES TIMEOUT 8)

foreach(test_target IN ITEMS spatial_test map_commit_test combat_scene_test space_rules_test
                             space_rule_binding_test space_checkpoint_test)
  add_dependencies(${test_target} scene_fixtures)
endforeach()
