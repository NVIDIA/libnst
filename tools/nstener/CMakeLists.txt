# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

add_executable(nstener)
target_sources(nstener
    PRIVATE
    "main.cpp"
    # The spawned listener closes QUIC sockets on its own. Under ThreadSanitizer
    # it needs the same msquic datapath suppression as the in-process tests
    # (harmless in a build without QUIC).
    "${CMAKE_SOURCE_DIR}/tests/support/tsan_suppressions.cpp"
)
target_link_libraries(nstener
    PRIVATE
    fmt::fmt
    nst_statistics
    nst_tools_network
    nst_uri
    nst::schemas_cpp
)
target_include_directories(nstener
    PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_BINARY_DIR}/src
)
