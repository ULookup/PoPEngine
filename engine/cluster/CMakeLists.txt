# 构建 Worker 管理 gRPC 端点及运维客户端，两者共享内部协议。
if(TARGET gRPC::grpc_cpp_plugin)
  set(plugin "$<TARGET_FILE:gRPC::grpc_cpp_plugin>")
else()
  find_program(plugin grpc_cpp_plugin REQUIRED)
endif()
set(proto "${CMAKE_CURRENT_SOURCE_DIR}/worker_admin.proto")
add_custom_command(
  OUTPUT worker_admin.pb.cc worker_admin.pb.h worker_admin.grpc.pb.cc
         worker_admin.grpc.pb.h
  COMMAND pop_protoc "-I${CMAKE_CURRENT_SOURCE_DIR}"
          "--cpp_out=${CMAKE_CURRENT_BINARY_DIR}"
          "--grpc_out=${CMAKE_CURRENT_BINARY_DIR}"
          "--plugin=protoc-gen-grpc=${plugin}" "${proto}"
  DEPENDS "${proto}" pop_protoc VERBATIM)
add_library(pop_cluster_rpc worker_admin.pb.cc worker_admin.grpc.pb.cc)
target_include_directories(pop_cluster_rpc PUBLIC "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(pop_cluster_rpc PUBLIC pop_protobuf ${control_grpc})
add_library(pop_worker_admin worker_admin.cc)
target_link_libraries(pop_worker_admin PUBLIC pop_runtime PRIVATE
  pop_cluster_rpc pop_control_endpoints pop_cluster_guard)
add_executable(cluster_worker cluster_worker.cc)
target_link_libraries(cluster_worker PRIVATE pop_cluster_rpc pop_control_endpoints)
set_target_properties(cluster_worker PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
