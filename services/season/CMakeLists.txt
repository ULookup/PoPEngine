# 装配赛季排行、玩家邮件和分片消息泵，复用会话数据库及现有 AMQP、Redis 库。
add_library(pop_season season.cc delivery.cc)
target_include_directories(pop_season PUBLIC "${PROJECT_SOURCE_DIR}"
  PRIVATE "${REDIS_PLUS_PLUS_INCLUDE_DIR}" "${HIREDIS_INCLUDE_DIR}")
target_link_libraries(pop_season PUBLIC pop_business_proto PRIVATE pop_assets
  pop_event_channel spdlog::spdlog yaml-cpp::yaml-cpp Threads::Threads
  "${REDIS_PLUS_PLUS_LIBRARY}" "${HIREDIS_LIBRARY}")
target_compile_options(pop_season PRIVATE -Wall -Wextra -Wpedantic)

if(TARGET gRPC::grpc_cpp_plugin)
  set(season_plugin "$<TARGET_FILE:gRPC::grpc_cpp_plugin>")
else()
  find_program(season_plugin grpc_cpp_plugin REQUIRED)
endif()
set(season_authority_proto "${CMAKE_CURRENT_SOURCE_DIR}/season_authority.proto")
add_custom_command(
  OUTPUT season_authority.pb.cc season_authority.pb.h season_authority.grpc.pb.cc season_authority.grpc.pb.h
  COMMAND pop_protoc "-I${CMAKE_CURRENT_SOURCE_DIR}" "--cpp_out=${CMAKE_CURRENT_BINARY_DIR}"
          "--grpc_out=${CMAKE_CURRENT_BINARY_DIR}" "--plugin=protoc-gen-grpc=${season_plugin}"
          "${season_authority_proto}" DEPENDS "${season_authority_proto}" pop_protoc VERBATIM)
add_library(pop_season_rpc season_authority.pb.cc season_authority.grpc.pb.cc)
target_include_directories(pop_season_rpc PUBLIC "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(pop_season_rpc PUBLIC pop_protobuf ${control_grpc})
target_sources(pop_season PRIVATE authority.cc)
target_link_libraries(pop_season PRIVATE pop_season_rpc pop_control_endpoints pop_net)
if(BUILD_TESTING)
  add_executable(season_authority_driver "${PROJECT_SOURCE_DIR}/tests/season_authority_driver.cc")
  target_link_libraries(season_authority_driver PRIVATE pop_season_rpc pop_control_endpoints)
endif()
