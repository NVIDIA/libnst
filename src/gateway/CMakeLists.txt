# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

find_package(Threads REQUIRED)

add_library(nst_gateway)
target_sources(nst_gateway
    PRIVATE
        "actuation_router.cpp"
        "actuation_router.h"
        "aggregation.cpp"
        "aggregation.h"
        "manifest_cache.cpp"
        "manifest_cache.h"
        "runtime.cpp"
        "runtime.h"
        "output.cpp"
        "output.h"
        "nst_gateway.cpp"
    PUBLIC FILE_SET public_api
        TYPE HEADERS
        FILES
            "nst_gateway.h"
)

if(NST_ENABLE_QUIC)
    target_sources(nst_gateway PRIVATE "output_quic.cpp")
endif()

target_include_directories(nst_gateway
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>"
        "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/.."
)

target_link_libraries(nst_gateway
    PUBLIC
        Threads::Threads
    PRIVATE
        fmt::fmt
        nst_network
        nst_uri
        nst::schemas_cpp
)
if(NST_ENABLE_STATISTICS)
    target_link_libraries(nst_gateway PUBLIC nst_statistics)
endif()

nst_link_msquic(nst_gateway)

if(BUILD_SHARED_LIBS)
    target_link_options(nst_gateway PRIVATE "LINKER:--exclude-libs,ALL")
endif()

set_target_properties(nst_gateway PROPERTIES
    VERSION "${PROJECT_VERSION}"
    SOVERSION "${PROJECT_VERSION_MAJOR}"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES
)
if(BUILD_SHARED_LIBS)
    target_compile_definitions(nst_gateway PRIVATE NST_GATEWAY_BUILD_SHARED)
endif()

set(NST_GATEWAY_OUTPUTS "UDP")
if(NST_ENABLE_QUIC)
    set(NST_GATEWAY_OUTPUTS "UDP and QUIC")
endif()
set(NST_GATEWAY_PKG_CONFIG_PRIVATE_LIBS "-pthread")
if(NOT BUILD_SHARED_LIBS AND NST_ENABLE_QUIC)
    string(PREPEND NST_GATEWAY_PKG_CONFIG_PRIVATE_LIBS
        "-lmsquic ${NST_MSQUIC_PKG_CONFIG_PRIVATE_LIBS} ")
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    string(APPEND NST_GATEWAY_PKG_CONFIG_PRIVATE_LIBS " -lc++")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    string(APPEND NST_GATEWAY_PKG_CONFIG_PRIVATE_LIBS " -lstdc++")
endif()
configure_file(
    "${CMAKE_SOURCE_DIR}/cmake/libnst_gateway.pc.in"
    "${CMAKE_BINARY_DIR}/libnst_gateway.pc"
    @ONLY)

install(TARGETS nst_gateway
    EXPORT nst-targets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT libnst
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT libnst
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT libnst
    FILE_SET public_api DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}" COMPONENT libnst)

install(FILES "${CMAKE_BINARY_DIR}/libnst_gateway.pc"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig"
    COMPONENT libnst)

if(NOT BUILD_SHARED_LIBS AND NST_ENABLE_QUIC)
    install(FILES "${NST_MSQUIC_LIBRARY}"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        COMPONENT libnst)
endif()
