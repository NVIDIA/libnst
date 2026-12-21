# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

find_package(Threads REQUIRED)

# Uses the private NstP constructor that takes a transport factory, as the unit tests do. The
# sink transport derives from NetworkTransport, which libnst does not export, so the network
# objects are linked here as well.
add_executable(producer_bench main.cpp)
target_include_directories(producer_bench PRIVATE
    ../../src
    ../../src/network
    ../../src/utils
    ../../src/common
    ${CMAKE_BINARY_DIR}/src
)
target_link_libraries(producer_bench PRIVATE Threads::Threads fmt::fmt nst_network nst_uri nst nst::schemas_cpp)
nst_link_msquic(producer_bench)
