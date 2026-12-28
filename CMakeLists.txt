cmake_minimum_required(VERSION 3.25)
cmake_policy(VERSION 3.25...4.5)
project(cpp_fpga_trader LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
option(SANITIZE "Build with address and undefined-behaviour sanitizers" OFF)

find_package(Threads REQUIRED)
find_package(GTest REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(XDP REQUIRED IMPORTED_TARGET libxdp libbpf)

add_library(trader INTERFACE)
target_include_directories(trader INTERFACE src)
target_compile_options(trader INTERFACE -march=native -Wall -Wextra -Wpedantic -Wconversion)
target_link_libraries(trader INTERFACE Threads::Threads)
if(SANITIZE)
  target_compile_options(trader INTERFACE -fsanitize=address,undefined -fno-sanitize-recover=all -g)
  target_link_options(trader INTERFACE -fsanitize=address,undefined)
endif()

function(add_tool name)
  add_executable(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE trader)
endfunction()

# The packet filter that runs inside the kernel.
set(BPF_OBJECT ${CMAKE_BINARY_DIR}/feed_filter.bpf.o)
add_custom_command(
  OUTPUT ${BPF_OBJECT}
  COMMAND clang -O2 -g -Wall -target bpf -c ${CMAKE_SOURCE_DIR}/bpf/feed_filter.bpf.c -o ${BPF_OBJECT}
  DEPENDS ${CMAKE_SOURCE_DIR}/bpf/feed_filter.bpf.c)
add_custom_target(bpf_object ALL DEPENDS ${BPF_OBJECT})

add_tool(itch_filter src/itch_filter.cpp)
add_tool(replay src/replay.cpp)
add_tool(feed_server src/feed_server.cpp)
add_tool(engine src/engine.cpp)
target_link_libraries(engine PRIVATE PkgConfig::XDP)
target_compile_definitions(engine PRIVATE BPF_OBJECT="${BPF_OBJECT}")
add_dependencies(engine bpf_object)

add_tool(backtest src/backtest.cpp)

add_tool(replay_bench bench/replay_bench.cpp)
add_tool(latency_bench bench/latency_bench.cpp)
add_tool(jitter bench/jitter.cpp)
add_tool(verify_replay tests/verify_replay.cpp)

# The FPGA design, compiled to a C++ model.
find_package(verilator REQUIRED HINTS $ENV{VERILATOR_ROOT} /usr/share/verilator)
file(GLOB RTL ${CMAKE_SOURCE_DIR}/rtl/*.sv)
list(REMOVE_ITEM RTL ${CMAKE_SOURCE_DIR}/rtl/trader_pkg.sv)
add_library(fpga STATIC)
verilate(fpga TOP_MODULE trader_top PREFIX Vtrader_top
  SOURCES ${CMAKE_SOURCE_DIR}/rtl/lint.vlt ${CMAKE_SOURCE_DIR}/rtl/trader_pkg.sv ${RTL}
  VERILATOR_ARGS -Wall -Wno-DECLFILENAME -O3 --x-initial unique)
target_compile_options(fpga PRIVATE -O2 -march=native)
set_target_properties(fpga PROPERTIES SYSTEM ON)  # no warnings from generated code

add_tool(fpga_replay src/fpga_replay.cpp)
target_link_libraries(fpga_replay PRIVATE fpga)
add_tool(hybrid_sim src/hybrid_sim.cpp)
target_link_libraries(hybrid_sim PRIVATE fpga)

enable_testing()
include(GoogleTest)
add_tool(unit_tests tests/unit_tests.cpp tests/net_tests.cpp tests/exchange_tests.cpp tests/fpga_tests.cpp)
target_link_libraries(unit_tests PRIVATE fpga GTest::gtest_main)
gtest_discover_tests(unit_tests)

# End-to-end checks on real data. They need a small sample, made with:
#   build/itch_filter AAPL,INTC,SPY < data/S112825.itch > data/tiny.itch
set(TINY ${CMAKE_SOURCE_DIR}/data/tiny.itch)
if(EXISTS ${TINY})
  add_test(NAME RealData.BooksMatchReference COMMAND verify_replay ${TINY} 99999999 3)
  foreach(symbol INTC AAPL SPY)
    add_test(NAME RealData.FpgaMatchesEngine.${symbol} COMMAND fpga_replay ${TINY} --symbol ${symbol})
  endforeach()
  add_test(NAME RealData.HybridPositionsAgree
    COMMAND hybrid_sim ${TINY} --symbol INTC --from 09:30:05 --until 09:31:20)
  # Drops 5% of packets on each feed; books and orders must still be right.
  add_test(NAME RealData.NetworkRecoversFromLoss
    COMMAND ${CMAKE_COMMAND} -E env BUILD_DIR=${CMAKE_BINARY_DIR}
      ${CMAKE_SOURCE_DIR}/scripts/net_run.sh socket ${TINY} --speed 0 --loss 0.05 --until 09:31:00)
  set_tests_properties(RealData.NetworkRecoversFromLoss PROPERTIES RUN_SERIAL ON TIMEOUT 60)
endif()
