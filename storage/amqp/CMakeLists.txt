# 编译资产事件与隔离恢复用例共用的 AMQP-CPP 传输实现。
find_package(amqpcpp CONFIG REQUIRED)
find_path(POP_LIBEV_INCLUDE_DIR ev.h REQUIRED)
find_library(POP_LIBEV_LIBRARY NAMES ev REQUIRED)
add_library(pop_event_channel channel.cc)
target_include_directories(pop_event_channel PUBLIC "${PROJECT_SOURCE_DIR}" PRIVATE "${POP_LIBEV_INCLUDE_DIR}")
target_link_libraries(pop_event_channel PRIVATE amqpcpp "${POP_LIBEV_LIBRARY}")
