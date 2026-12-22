# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

find_package(Threads REQUIRED)

# The gateway is compiled in from its sources, as the unit tests do, so that it shares one MsQuic
# with the benchmark, which limits the MsQuic workers before the gateway starts. The fixtures come
# from the private NstP constructor that takes a transport factory.
add_executable(gateway_path_bench
    main.cpp
    ../../src/gateway/actuation_router.cpp
    ../../src/gateway/aggregation.cpp
    ../../src/gateway/manifest_cache.cpp
    ../../src/gateway/nst_gateway.cpp
    ../../src/gateway/output.cpp
    ../../src/gateway/runtime.cpp
)
if(NST_ENABLE_QUIC)
    find_program(NST_PATH_BENCH_OPENSSL NAMES openssl REQUIRED)
    target_sources(gateway_path_bench PRIVATE ../../src/gateway/output_quic.cpp)
    target_compile_definitions(gateway_path_bench PRIVATE OPENSSL_EXECUTABLE_PATH="${NST_PATH_BENCH_OPENSSL}")
endif()
target_include_directories(gateway_path_bench PRIVATE
    ../../src
    ../../src/gateway
    ../../src/network
    ../../src/utils
    ../../src/common
    ${CMAKE_BINARY_DIR}/src
)
target_link_libraries(gateway_path_bench PRIVATE Threads::Threads fmt::fmt nst_network nst_uri nst nst::schemas_cpp)
if(NST_ENABLE_STATISTICS)
    target_link_libraries(gateway_path_bench PRIVATE nst_statistics)
endif()
nst_link_msquic(gateway_path_bench)
