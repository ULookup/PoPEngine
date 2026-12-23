# 构建服务端运行库和四个进程入口，并向 CTest 注册本地验收用例。

cmake_minimum_required(VERSION 3.22)
project(PopEngine LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(CTest)
if(BUILD_TESTING)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
endif()
find_package(Threads REQUIRED)
find_package(yaml-cpp CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(Lua REQUIRED)
find_package(Boost REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(MsQuic REQUIRED)
find_package(Protobuf REQUIRED)
add_executable(pop_protoc ALIAS protobuf::protoc)
add_library(pop_protobuf ALIAS protobuf::libprotobuf)
option(POP_BUILD_SESSIONS "构建正式登录、角色会话和席位服务" OFF)
option(POP_BUILD_CLUSTER "构建集群协调、存储和 Worker 管理端点" OFF)
if(POP_BUILD_SESSIONS)
  set(POP_BUILD_CLUSTER ON)
endif()
include(cmake/ControlEndpoints.cmake)

set(realtime_proto "${PROJECT_SOURCE_DIR}/proto/realtime.proto")
add_custom_command(
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/realtime.pb.cc"
         "${CMAKE_CURRENT_BINARY_DIR}/realtime.pb.h"
  COMMAND pop_protoc "-I${PROJECT_SOURCE_DIR}/proto"
          "--cpp_out=${CMAKE_CURRENT_BINARY_DIR}" "${realtime_proto}"
  DEPENDS "${realtime_proto}" pop_protoc
  VERBATIM)

set(business_sources)
foreach(schema IN ITEMS community season market business)
  set(input "${PROJECT_SOURCE_DIR}/proto/${schema}.proto")
  add_custom_command(OUTPUT "${schema}.pb.cc" "${schema}.pb.h"
    COMMAND pop_protoc "-I${PROJECT_SOURCE_DIR}/proto"
            "--cpp_out=${PROJECT_BINARY_DIR}" "${input}"
    DEPENDS "${input}" pop_protoc VERBATIM)
  list(APPEND business_sources "${schema}.pb.cc")
endforeach()
add_library(pop_business_proto ${business_sources})
target_include_directories(pop_business_proto PUBLIC "${PROJECT_BINARY_DIR}")
target_link_libraries(pop_business_proto PUBLIC pop_protobuf)

add_subdirectory(engine/spatial)
add_subdirectory(services/auth)

# 场景只依赖区域快照类型，gRPC 传输由会话构建单独链接。
set(region_schema "${PROJECT_SOURCE_DIR}/engine/scene/region.proto")
add_custom_command(
  OUTPUT region.pb.cc region.pb.h
  COMMAND pop_protoc "-I${PROJECT_SOURCE_DIR}/engine/scene" "-I${PROJECT_SOURCE_DIR}/proto"
          "--cpp_out=${CMAKE_CURRENT_BINARY_DIR}" "${region_schema}"
  DEPENDS "${region_schema}" "${realtime_proto}" pop_protoc VERBATIM)
add_library(pop_runtime
  "${CMAKE_CURRENT_BINARY_DIR}/region.pb.cc"
  "${CMAKE_CURRENT_BINARY_DIR}/realtime.pb.cc"
  engine/core/config.cc
  engine/core/log.cc
  engine/runtime/mailbox.cc
  engine/runtime/execution_shard.cc
  engine/script/lua_vm.cc
  engine/scene/map_simulation.cc
  engine/scene/scene_shard.cc
  services/admission/player_queue.cc
  services/game_worker.cc)
target_include_directories(pop_runtime PUBLIC ${PROJECT_SOURCE_DIR} PRIVATE ${LUA_INCLUDE_DIR} "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(pop_runtime PUBLIC Threads::Threads spdlog::spdlog
  PRIVATE pop_protobuf pop_spatial yaml-cpp::yaml-cpp ${LUA_LIBRARIES})
add_subdirectory(engine/script)
add_subdirectory(engine/scene)
add_subdirectory(games/godogs)
target_compile_options(pop_runtime PRIVATE -Wall -Wextra -Wpedantic)

add_library(pop_net
  engine/net/send_queue.cc
  engine/net/tls_transport.cc
  engine/net/quic_transport.cc
  engine/net/wire_frame.cc
  engine/net/pending_replies.cc
  engine/net/scene_ingress.cc
  engine/net/input_forwarder.cc
  engine/net/stream_replication.cc
  engine/net/observer_replication.cc
  engine/net/state_channel.cc
  engine/net/business_queue.cc
  engine/net/gateway_business.cc
  engine/net/gateway_assets.cc
  engine/net/gateway_admission.cc
  engine/net/gateway_worker_link.cc
  engine/net/realtime_gateway.cc)
target_include_directories(pop_net PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(pop_net PUBLIC pop_runtime PRIVATE Boost::headers
  OpenSSL::SSL OpenSSL::Crypto MsQuic::MsQuic pop_protobuf pop_business_proto)
target_compile_options(pop_net PRIVATE -Wall -Wextra -Wpedantic)

add_library(pop_apps apps/process.cc)
target_link_libraries(pop_apps PUBLIC pop_net pop_control_endpoints)

if(POP_BUILD_CLUSTER)
  add_subdirectory(engine/cluster)
  add_subdirectory(tools/cluster)
  target_compile_definitions(pop_apps PRIVATE POP_BUILD_CLUSTER)
  target_link_libraries(pop_apps PRIVATE pop_worker_admin)
endif()

if(POP_BUILD_SESSIONS)
  target_compile_definitions(pop_control_endpoints PRIVATE POP_BUILD_SESSIONS)
  target_link_libraries(pop_control_endpoints PRIVATE pop_auth_backend)
  add_subdirectory(services/admission)
  add_subdirectory(services/assets)
  add_subdirectory(services/community)
  add_subdirectory(services/market)
  add_subdirectory(services/season)
  add_subdirectory(engine/session)
  # 仅会话进程装配游戏的持久化适配器，独立的场景库无需数据库依赖。
  set(combat_batch "${PROJECT_SOURCE_DIR}/games/godogs/combat_batch.proto")
  add_custom_command(OUTPUT combat_batch.pb.cc combat_batch.pb.h
    COMMAND pop_protoc "-I${PROJECT_SOURCE_DIR}/games/godogs"
            "-I${PROJECT_SOURCE_DIR}/proto" "--cpp_out=${PROJECT_BINARY_DIR}"
            "${combat_batch}"
    DEPENDS "${combat_batch}" "${realtime_proto}" pop_protoc VERBATIM)
  add_custom_target(godogs_journal_proto DEPENDS combat_batch.pb.cc combat_batch.pb.h)
  add_dependencies(pop_sessions godogs_journal_proto)
  target_sources(pop_sessions PRIVATE
    "${PROJECT_BINARY_DIR}/combat_batch.pb.cc"
    "${PROJECT_SOURCE_DIR}/games/godogs/combat_delivery.cc")
  target_compile_definitions(pop_worker_admin PRIVATE POP_BUILD_SESSIONS)
  target_compile_definitions(pop_apps PRIVATE POP_BUILD_SESSIONS)
  target_link_libraries(pop_apps PRIVATE pop_sessions pop_auth_backend pop_market pop_season)
endif()

foreach(role IN ITEMS gateway game_worker platform control)
  add_executable(${role} apps/${role}/main.cc)
  target_link_libraries(${role} PRIVATE pop_apps)
endforeach()

option(POP_BUILD_DATA "构建 DataRecovery 的阶段三隔离数据夹具" OFF)
if(BUILD_TESTING AND POP_BUILD_DATA)
  add_subdirectory(tests/fixtures/phase3)
  add_executable(data_driver tests/data_driver.cc tests/data_messaging_edges.cc)
  target_link_libraries(data_driver PRIVATE pop_runtime
    pop_phase3_cache pop_phase3_messaging)
  add_test(NAME DataRecovery COMMAND Python3::Interpreter -B
    "${PROJECT_SOURCE_DIR}/tests/data_recovery.py" $<TARGET_FILE:data_driver>)
  set_tests_properties(DataRecovery PROPERTIES TIMEOUT 240)
endif()

if(BUILD_TESTING)
  add_executable(quic_driver tests/quic_driver.cc)
  target_include_directories(quic_driver PRIVATE ${PROJECT_SOURCE_DIR})
  target_link_libraries(quic_driver PRIVATE MsQuic::MsQuic OpenSSL::Crypto Threads::Threads)
  add_executable(transport_queue_test tests/transport_queue_test.cc)
  target_link_libraries(transport_queue_test PRIVATE pop_net OpenSSL::SSL)
  add_test(NAME TransportQueue COMMAND transport_queue_test)
  add_executable(stream_replication_test tests/stream_replication_test.cc)
  target_include_directories(stream_replication_test PRIVATE "${PROJECT_BINARY_DIR}")
  target_link_libraries(stream_replication_test PRIVATE pop_net pop_protobuf)
  add_test(NAME ReplicaScheduling COMMAND stream_replication_test)
  add_executable(input_forwarder_test tests/input_forwarder_test.cc)
  target_include_directories(input_forwarder_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  target_link_libraries(input_forwarder_test PRIVATE pop_net pop_protobuf)
  add_test(NAME InputBatching COMMAND input_forwarder_test)
  add_test(NAME RealtimeIngress COMMAND Python3::Interpreter -B
    "${PROJECT_SOURCE_DIR}/tests/realtime_integration.py"
    $<TARGET_FILE:game_worker> $<TARGET_FILE:gateway> $<TARGET_FILE:quic_driver>
    $<TARGET_FILE:transport_queue_test> $<TARGET_FILE:pop_protoc>)
  set_tests_properties(RealtimeIngress PROPERTIES TIMEOUT 45)
  add_test(NAME SceneReplication COMMAND Python3::Interpreter -B
    "${PROJECT_SOURCE_DIR}/tests/replication_integration.py"
    $<TARGET_FILE:game_worker> $<TARGET_FILE:gateway>
    $<TARGET_FILE:pop_protoc> $<TARGET_FILE:quic_driver>)
  set_tests_properties(SceneReplication PROPERTIES TIMEOUT 45)
  include(tests/scene.cmake)
  if(POP_BUILD_SESSIONS)
    add_executable(business_codec tests/business_codec.cc)
    target_link_libraries(business_codec PRIVATE pop_business_proto)
    foreach(domain IN ITEMS Community Season Market Recovery)
      add_test(NAME Session${domain} COMMAND Python3::Interpreter -B
        "${PROJECT_SOURCE_DIR}/tests/session_admission.py"
        $<TARGET_FILE_DIR:game_worker> $<TARGET_FILE:pop_protoc> "${POP_NGINX_EXECUTABLE}" ${domain})
      set_tests_properties(Session${domain} PROPERTIES TIMEOUT 240)
    endforeach()
    add_test(NAME SessionAdmission COMMAND Python3::Interpreter -B
      "${PROJECT_SOURCE_DIR}/tests/session_admission.py"
      $<TARGET_FILE_DIR:game_worker> $<TARGET_FILE:pop_protoc> "${POP_NGINX_EXECUTABLE}")
    add_test(NAME SessionAssets COMMAND Python3::Interpreter -B
      "${PROJECT_SOURCE_DIR}/tests/session_admission.py"
      $<TARGET_FILE_DIR:game_worker> $<TARGET_FILE:pop_protoc> "${POP_NGINX_EXECUTABLE}" --assets)
    set_tests_properties(SessionAdmission SessionAssets PROPERTIES TIMEOUT 240)
  endif()
  if(POP_BUILD_CLUSTER)
    add_test(NAME ClusterHandoff COMMAND Python3::Interpreter -B
      "${PROJECT_SOURCE_DIR}/tests/cluster_handoff.py"
      $<TARGET_FILE_DIR:game_worker> $<TARGET_FILE:pop_protoc>)
    set_tests_properties(ClusterHandoff PROPERTIES TIMEOUT 240)
  endif()
  add_executable(runtime_test tests/runtime_test.cc)
  target_link_libraries(runtime_test PRIVATE pop_runtime)
  foreach(scenario IN ITEMS TwoSpaces WorkResults MailboxLimits WorkerIngress)
    add_test(NAME ${scenario} COMMAND runtime_test ${scenario})
    set_tests_properties(${scenario} PROPERTIES TIMEOUT 10)
  endforeach()
  foreach(scenario IN ITEMS ProcessLifecycle UnassignedWorker InvalidConfig)
    add_test(NAME ${scenario} COMMAND ${Python3_EXECUTABLE}
      ${PROJECT_SOURCE_DIR}/tests/process_lifecycle.py ${scenario}
      $<TARGET_FILE_DIR:game_worker> ${PROJECT_SOURCE_DIR}/configs)
    set_tests_properties(${scenario} PROPERTIES TIMEOUT 25)
  endforeach()
endif()
