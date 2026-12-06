# 在 Platform 装配市场协调器，在 GameWorker 装配持有角色写权的消息执行器。
add_library(pop_market market.cc worker.cc)
target_include_directories(pop_market PUBLIC "${PROJECT_SOURCE_DIR}")
target_link_libraries(pop_market PUBLIC pop_business_proto PRIVATE pop_assets
  pop_event_channel yaml-cpp::yaml-cpp spdlog::spdlog Threads::Threads)
target_compile_options(pop_market PRIVATE -Wall -Wextra -Wpedantic)
if(BUILD_TESTING)
  add_executable(market_driver "${PROJECT_SOURCE_DIR}/tests/market_driver.cc")
  target_link_libraries(market_driver PRIVATE pop_market)
  add_test(NAME MarketRecovery COMMAND Python3::Interpreter -B
    "${PROJECT_SOURCE_DIR}/tests/market_recovery.py" $<TARGET_FILE:market_driver>)
  set_tests_properties(MarketRecovery PROPERTIES TIMEOUT 180)
endif()
