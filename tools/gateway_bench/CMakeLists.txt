# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(Threads REQUIRED)
find_program(NST_BENCH_OPENSSL NAMES openssl REQUIRED)

add_executable(gateway_bench_io main.cpp fixtures.cpp ../../src/gateway/aggregation.cpp)
target_include_directories(gateway_bench_io PRIVATE ../../src ../../src/gateway)
target_link_libraries(gateway_bench_io PRIVATE Threads::Threads nst::schemas_cpp)
target_compile_definitions(gateway_bench_io PRIVATE OPENSSL_EXECUTABLE_PATH="${NST_BENCH_OPENSSL}")
nst_link_msquic(gateway_bench_io)

configure_file(build_info.txt.in ${CMAKE_BINARY_DIR}/tools/gateway_bench_build.txt @ONLY)
add_custom_target(run_gateway_benchmark
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run.py --bin-dir ${CMAKE_BINARY_DIR}/tools
    DEPENDS gateway gateway_bench_io USES_TERMINAL)
add_custom_target(run_gateway_benchmark_smoke
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_runner.py --bin-dir ${CMAKE_BINARY_DIR}/tools
    DEPENDS gateway gateway_bench_io USES_TERMINAL)
