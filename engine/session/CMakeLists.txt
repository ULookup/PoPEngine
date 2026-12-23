# 编译 Auth、Player、Control 和 Scene 的私有会话 RPC 与正式进程适配。
find_package(etcd-cpp-api CONFIG REQUIRED)
find_package(cpprestsdk CONFIG REQUIRED)
if(TARGET gRPC::grpc_cpp_plugin)
  set(session_plugin "$<TARGET_FILE:gRPC::grpc_cpp_plugin>")
else()
  find_program(session_plugin grpc_cpp_plugin REQUIRED)
endif()
set(session_proto "${CMAKE_CURRENT_SOURCE_DIR}/session_rpc.proto")
add_custom_command(
  OUTPUT session_rpc.pb.cc session_rpc.pb.h session_rpc.grpc.pb.cc session_rpc.grpc.pb.h
  COMMAND pop_protoc "-I${CMAKE_CURRENT_SOURCE_DIR}" "-I${PROJECT_SOURCE_DIR}/proto" "--cpp_out=${CMAKE_CURRENT_BINARY_DIR}"
          "--grpc_out=${CMAKE_CURRENT_BINARY_DIR}" "--plugin=protoc-gen-grpc=${session_plugin}"
          "${session_proto}"
  DEPENDS "${session_proto}" "${realtime_proto}" pop_protoc VERBATIM)
add_library(pop_sessions public_services.cc economy.cc endpoints.cc directory.cc session_rpc.pb.cc session_rpc.grpc.pb.cc)
# 持久业务使用独立的部署内协议，不修改游戏客户端线上协议。
foreach(name IN ITEMS asset_store character_store world_store combat_store)
  set(source "${CMAKE_CURRENT_SOURCE_DIR}/${name}.proto")
  add_custom_command(
    OUTPUT ${name}.pb.cc ${name}.pb.h ${name}.grpc.pb.cc ${name}.grpc.pb.h
    COMMAND pop_protoc "-I${CMAKE_CURRENT_SOURCE_DIR}" "-I${PROJECT_SOURCE_DIR}/proto"
            "-I${PROJECT_SOURCE_DIR}/games/godogs"
            "--cpp_out=${CMAKE_CURRENT_BINARY_DIR}"
            "--grpc_out=${CMAKE_CURRENT_BINARY_DIR}"
            "--plugin=protoc-gen-grpc=${session_plugin}" "${source}"
    DEPENDS "${source}" "${session_proto}" "${realtime_proto}"
            "${PROJECT_SOURCE_DIR}/games/godogs/combat_batch.proto"
            "${PROJECT_SOURCE_DIR}/proto/business.proto"
            "${PROJECT_SOURCE_DIR}/proto/season.proto" pop_protoc VERBATIM)
  target_sources(pop_sessions PRIVATE ${name}.pb.cc ${name}.grpc.pb.cc)
endforeach()
set(region_schema "${PROJECT_SOURCE_DIR}/engine/scene/region.proto")
add_custom_command(
  OUTPUT region.grpc.pb.cc region.grpc.pb.h
  COMMAND pop_protoc "-I${PROJECT_SOURCE_DIR}/engine/scene" "-I${PROJECT_SOURCE_DIR}/proto"
          "--grpc_out=${CMAKE_CURRENT_BINARY_DIR}"
          "--plugin=protoc-gen-grpc=${session_plugin}" "${region_schema}"
  DEPENDS "${region_schema}" "${realtime_proto}" pop_protoc VERBATIM)
target_sources(pop_sessions PRIVATE region.grpc.pb.cc region_rpc.cc)
target_sources(pop_sessions PRIVATE platform_rpc.cc asset_store.cc character_store.cc
  combat_store.cc world_store.cc)
target_include_directories(pop_sessions PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" "${PROJECT_SOURCE_DIR}" "${PROJECT_BINARY_DIR}")
target_link_libraries(pop_sessions PRIVATE pop_admission pop_auth_backend pop_assets pop_net pop_community pop_market pop_season pop_business_proto
  pop_cluster_guard pop_control_endpoints etcd-cpp-api cpprestsdk::cpprest ${control_grpc} pop_protobuf)
target_compile_options(pop_sessions PRIVATE -Wall -Wextra -Wpedantic)

if(BUILD_TESTING)
  add_executable(map_authority_driver "${PROJECT_SOURCE_DIR}/tests/map_authority_driver.cc")
  target_include_directories(map_authority_driver PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" "${PROJECT_BINARY_DIR}")
  target_link_libraries(map_authority_driver PRIVATE pop_sessions pop_control_endpoints pop_business_proto)
  set_target_properties(map_authority_driver PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
endif()
