# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

add_library(nst_statistics INTERFACE)
target_compile_definitions(nst_statistics INTERFACE
    NST_ENABLE_STATISTICS)
target_sources(nst_statistics INTERFACE
    FILE_SET public_api TYPE HEADERS
    FILES nst_statistics.h)
target_include_directories(nst_statistics INTERFACE
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
if(NST_ENABLE_STATISTICS)
    install(TARGETS nst_statistics EXPORT nst-targets
        FILE_SET public_api DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}" COMPONENT libnst)
endif()

add_library(nst_uri OBJECT
    "uri.cpp"
    "uri.h"
)

target_include_directories(nst_uri
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../utils"
    INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(nst_uri PRIVATE fmt::fmt)
