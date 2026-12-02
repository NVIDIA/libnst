# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

add_executable(gateway)

target_sources(gateway
    PRIVATE
    "cli.cpp"
    "cli.h"
    "main.cpp"
)

target_include_directories(gateway
    PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(gateway
    PRIVATE
    nst_gateway
)
if(NST_ENABLE_QUIC)
    target_link_libraries(gateway PRIVATE nst_uri fmt::fmt)
endif()

install(TARGETS gateway
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    COMPONENT libnst)
