# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

set(NST_MSQUIC_VERSION "2.6.4")
# third_party/msquic is MsQuic v2.6.4
# (4504c53564948c8075d6854a08c77e574c5cd3f9).
# OpenSSL is the official 3.6.5 release in third_party/openssl, not the MsQuic
# openssl git submodule (that submodule stays on a post-3.5.8 development commit).
set(NST_OPENSSL_VERSION "3.6.5")

# Distributions that package MsQuic (built against the platform OpenSSL) can
# link that one instead of building the vendored MsQuic and OpenSSL trees. The
# default keeps the vendored, pinned build below; msquic-system.cmake documents
# what differs when the option is on.
option(NST_USE_SYSTEM_MSQUIC
    "Use the installed MsQuic package instead of the vendored MsQuic and OpenSSL trees" OFF)
if(NST_USE_SYSTEM_MSQUIC)
    include("${CMAKE_CURRENT_LIST_DIR}/msquic-system.cmake")
    return()
endif()

set(QUIC_BUILD_SHARED OFF CACHE BOOL "" FORCE)
# MsQuic's own clang-tidy/cppcheck pass stays off. Libnst audits its sources
# separately and does not run those checkers on this tree.
set(QUIC_CODE_CHECK OFF CACHE BOOL "" FORCE)
set(QUIC_BUILD_TEST OFF CACHE BOOL "" FORCE)
set(QUIC_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(QUIC_BUILD_PERF OFF CACHE BOOL "" FORCE)
set(QUIC_ENABLE_LOGGING OFF CACHE BOOL "" FORCE)
set(QUIC_EMBED_GIT_HASH OFF CACHE BOOL "" FORCE)
set(QUIC_TLS_LIB "openssl" CACHE STRING "" FORCE)
set(QUIC_OPENSSL_SYMBOL_PREFIX "nst_gateway_msquic_" CACHE STRING "" FORCE)

include(FetchContent)

set(_nst_msquic_vendored "${CMAKE_CURRENT_LIST_DIR}/../third_party/msquic")
if(NOT EXISTS "${_nst_msquic_vendored}/CMakeLists.txt")
    message(FATAL_ERROR
        "Vendored MsQuic ${NST_MSQUIC_VERSION} is missing at ${_nst_msquic_vendored}")
endif()
file(READ "${_nst_msquic_vendored}/CMakeLists.txt" _nst_msquic_cmake)
string(REPLACE "." "\\." _nst_msquic_version_re "${NST_MSQUIC_VERSION}")
if(NOT _nst_msquic_cmake MATCHES "set\\(QUIC_FULL_VERSION ${_nst_msquic_version_re}\\)")
    message(FATAL_ERROR
        "Vendored MsQuic at ${_nst_msquic_vendored} is not ${NST_MSQUIC_VERSION}")
endif()
# Vulnerability triage relies on OpenSSL being built without the datagram BIO
# (which also drops OpenSSL's native QUIC stack) and without AES-SIV/GCM-SIV.
file(READ "${_nst_msquic_vendored}/submodules/CMakeLists.txt" _nst_msquic_openssl_cmake)
string(REGEX MATCH "set\\(OPENSSL_CONFIG_FLAGS[^)]*\\)" _nst_msquic_openssl_flags
    "${_nst_msquic_openssl_cmake}")
foreach(_nst_openssl_flag IN ITEMS no-dgram no-siv)
    if(NOT _nst_msquic_openssl_flags MATCHES "[ \t\n]${_nst_openssl_flag}[ \t\n)]")
        message(FATAL_ERROR
            "Vendored MsQuic no longer configures OpenSSL with ${_nst_openssl_flag}")
    endif()
endforeach()
message(STATUS "Using vendored MsQuic ${NST_MSQUIC_VERSION} at ${_nst_msquic_vendored}")
FetchContent_Declare(msquic
    SOURCE_DIR "${_nst_msquic_vendored}"
    SOURCE_SUBDIR _nst_fetch_only)

# MsQuic builds OpenSSL from <OpenSSLQuic source>/openssl. A git checkout keeps
# the release in third_party/openssl, so MsQuic's submodules/ project is staged
# in the build tree with an openssl link to it; the checked-out MsQuic openssl
# submodule is never used. The source package ships the release at
# msquic/submodules/openssl instead. NST_OPENSSL_SRC_DIR is the real tree so the
# source package copies files, not a link.
function(nst_openssl_is_release openssl_dir result_var)
    set(${result_var} FALSE PARENT_SCOPE)
    if(NOT EXISTS "${openssl_dir}/VERSION.dat")
        return()
    endif()
    file(READ "${openssl_dir}/VERSION.dat" _nst_openssl_version)
    if(_nst_openssl_version MATCHES "MAJOR=3\n" AND
            _nst_openssl_version MATCHES "MINOR=6\n" AND
            _nst_openssl_version MATCHES "PATCH=5\n" AND
            _nst_openssl_version MATCHES "PRE_RELEASE_TAG=\n")
        set(${result_var} TRUE PARENT_SCOPE)
    endif()
endfunction()

function(nst_prepare_openssl_release msquic_source_dir)
    set(_nst_openssl_vendored "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../third_party/openssl")
    set(_nst_openssl_packaged "${msquic_source_dir}/submodules/openssl")
    nst_openssl_is_release("${_nst_openssl_vendored}" _nst_openssl_ready)
    if(_nst_openssl_ready)
        file(REAL_PATH "${_nst_openssl_vendored}" _nst_openssl_real)
        set(_nst_openssl_quic_dir "${CMAKE_BINARY_DIR}/_deps/nst-openssl-quic-src")
        configure_file("${msquic_source_dir}/submodules/CMakeLists.txt"
            "${_nst_openssl_quic_dir}/CMakeLists.txt" COPYONLY)
        file(REMOVE "${_nst_openssl_quic_dir}/openssl")
        file(CREATE_LINK "${_nst_openssl_real}" "${_nst_openssl_quic_dir}/openssl" SYMBOLIC)
        set(FETCHCONTENT_SOURCE_DIR_OPENSSLQUIC "${_nst_openssl_quic_dir}" PARENT_SCOPE)
    else()
        nst_openssl_is_release("${_nst_openssl_packaged}" _nst_openssl_ready)
        if(NOT _nst_openssl_ready)
            message(FATAL_ERROR
                "Vendored OpenSSL ${NST_OPENSSL_VERSION} is missing at "
                "${_nst_openssl_vendored} (git checkout) and "
                "${_nst_openssl_packaged} (source package)")
        endif()
        file(REAL_PATH "${_nst_openssl_packaged}" _nst_openssl_real)
    endif()
    message(STATUS "Using OpenSSL ${NST_OPENSSL_VERSION} at ${_nst_openssl_real}")
    set(NST_OPENSSL_SRC_DIR "${_nst_openssl_real}" PARENT_SCOPE)
endfunction()

include("${CMAKE_CURRENT_LIST_DIR}/vendored.cmake")
FetchContent_GetProperties(msquic)
if(NOT msquic_POPULATED)
    FetchContent_MakeAvailable(msquic)
    nst_prepare_openssl_release("${msquic_SOURCE_DIR}")
    nst_without_coverage_begin()
    add_subdirectory("${msquic_SOURCE_DIR}" "${msquic_BINARY_DIR}" EXCLUDE_FROM_ALL)
    nst_without_coverage_end()
endif()

if(TARGET OpenSSLQuicPrefixed_Build AND TARGET OpenSSL_Target)
    add_dependencies(OpenSSLQuicPrefixed_Build OpenSSL_Target)
endif()

set(NST_MSQUIC_PKG_CONFIG_PRIVATE_LIBS "-ldl")
target_link_libraries(msquic INTERFACE ${CMAKE_DL_LIBS})

if(ATOMIC)
    target_link_libraries(msquic INTERFACE "${ATOMIC}")
    string(APPEND NST_MSQUIC_PKG_CONFIG_PRIVATE_LIBS " -latomic")
endif()

set(_nst_msquic_numa_header "${NUMA-HEADER}")
if(NUMA AND _nst_msquic_numa_header)
    target_link_libraries(msquic INTERFACE "${NUMA}")
    string(APPEND NST_MSQUIC_PKG_CONFIG_PRIVATE_LIBS " -lnuma")
endif()

if(LIBURING)
    target_link_libraries(msquic INTERFACE "${LIBURING}")
    string(APPEND NST_MSQUIC_PKG_CONFIG_PRIVATE_LIBS " -luring-ffi")
endif()

set(NST_MSQUIC_INCLUDE_DIR "${msquic_SOURCE_DIR}/src/inc")
set(NST_MSQUIC_LIBRARY "${msquic_BINARY_DIR}/bin/$<IF:$<CONFIG:Debug>,Debug,Release>/libmsquic.a")
