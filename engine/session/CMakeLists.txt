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
