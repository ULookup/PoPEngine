# 编译 Scene 的战斗裁定与私有检查点，供本地 GameWorker 和恢复工具使用。
set(checkpoint_schema "${CMAKE_CURRENT_SOURCE_DIR}/space_checkpoint.proto")
add_custom_command(
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/space_checkpoint.pb.cc"
         "${CMAKE_CURRENT_BINARY_DIR}/space_checkpoint.pb.h"
  COMMAND pop_protoc --experimental_allow_proto3_optional "-I${CMAKE_CURRENT_SOURCE_DIR}"
          "--cpp_out=${CMAKE_CURRENT_BINARY_DIR}" "${checkpoint_schema}"
  DEPENDS "${checkpoint_schema}" pop_protoc
  VERBATIM)
add_library(pop_checkpoint "${CMAKE_CURRENT_BINARY_DIR}/space_checkpoint.pb.cc")
target_include_directories(pop_checkpoint PUBLIC "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(pop_checkpoint PUBLIC pop_protobuf)
target_sources(pop_runtime PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/combat_space.cc"
  "${CMAKE_CURRENT_SOURCE_DIR}/combat_threats.cc"
  "${CMAKE_CURRENT_SOURCE_DIR}/combat_economy.cc"
  "${CMAKE_CURRENT_SOURCE_DIR}/combat_checkpoint.cc"
  "${CMAKE_CURRENT_SOURCE_DIR}/space_management.cc")
target_link_libraries(pop_runtime PUBLIC pop_checkpoint)
