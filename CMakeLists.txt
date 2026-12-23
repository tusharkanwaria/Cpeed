cmake_minimum_required(VERSION 3.20)
project(cpeed LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(CPEED_SANITIZE "" CACHE STRING "Sanitizers to enable, e.g. address,undefined or thread")

find_package(Threads REQUIRED)

add_library(cpeed INTERFACE)
target_include_directories(cpeed INTERFACE include)
target_link_libraries(cpeed INTERFACE Threads::Threads)
target_compile_options(cpeed INTERFACE -Wall -Wextra -Wpedantic)
if(CPEED_SANITIZE)
  target_compile_options(cpeed INTERFACE -fsanitize=${CPEED_SANITIZE} -fno-omit-frame-pointer -g)
  target_link_options(cpeed INTERFACE -fsanitize=${CPEED_SANITIZE})
endif()

add_executable(cpeed_sim apps/cpeed_sim.cpp)
target_link_libraries(cpeed_sim PRIVATE cpeed)

enable_testing()
add_executable(cpeed_tests tests/test_main.cpp)
target_link_libraries(cpeed_tests PRIVATE cpeed)
add_test(NAME cpeed_tests COMMAND cpeed_tests)

add_executable(cpeed_backtest apps/cpeed_backtest.cpp)
target_link_libraries(cpeed_backtest PRIVATE cpeed)

add_executable(cpeed_bench apps/cpeed_bench.cpp)
target_link_libraries(cpeed_bench PRIVATE cpeed)

add_executable(cpeed_backtest_tests tests/test_backtest.cpp)
target_link_libraries(cpeed_backtest_tests PRIVATE cpeed)
add_test(NAME cpeed_backtest_tests COMMAND cpeed_backtest_tests)

add_executable(cpeed_binance_tests tests/test_binance.cpp)
target_link_libraries(cpeed_binance_tests PRIVATE cpeed)
add_test(NAME cpeed_binance_tests COMMAND cpeed_binance_tests)

# Live Binance market data (paper trading). Needs OpenSSL.
find_package(OpenSSL)
if(OpenSSL_FOUND)
  add_executable(cpeed_live apps/cpeed_live.cpp)
  target_link_libraries(cpeed_live PRIVATE cpeed OpenSSL::SSL OpenSSL::Crypto)
  add_executable(cpeed_trader apps/cpeed_trader.cpp)
  target_link_libraries(cpeed_trader PRIVATE cpeed OpenSSL::SSL OpenSSL::Crypto)
  add_executable(cpeed_trading_tests tests/test_trading.cpp)
  target_link_libraries(cpeed_trading_tests PRIVATE cpeed OpenSSL::SSL OpenSSL::Crypto)
  add_test(NAME cpeed_trading_tests COMMAND cpeed_trading_tests)
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_FOUND)
    add_test(NAME cpeed_live_integration
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/live_integration.py
                     $<TARGET_FILE:cpeed_live>)
    add_test(NAME cpeed_trader_integration
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/trader_integration.py
                     $<TARGET_FILE:cpeed_trader>)
  endif()
else()
  message(STATUS "OpenSSL not found: cpeed_live and cpeed_trader will not be built")
endif()
