# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.22) # Ubuntu 22.04 LTS

# project / version
# Version can be forwarded from CI (e.g. -DNST_VERSION=0.3.0-rc1) and isn't always strictly semantic.
set(NST_VERSION "LOCAL" CACHE STRING "Library version")
set(NST_VERSION_DEFAULT "0.0.0")
# Keep the full, human-facing version string before it is trimmed to a strict
# semver below. CI forwards a release tag (-DNST_VERSION=<tag>) or, for untagged
# pipelines, a 0.0.0-<short-sha> string; documentation reports this full value
# (see DOXYGEN_PROJECT_NUMBER). For a plain local build (NST_VERSION unset) fall
# back to `git describe` so the docs still carry a meaningful, dirty-aware tag.
set(NST_VERSION_FULL "${NST_VERSION}")
if(NST_VERSION_FULL STREQUAL "LOCAL")
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" describe --tags --always --dirty
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            OUTPUT_VARIABLE NST_GIT_DESCRIBE
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
        if(NST_GIT_DESCRIBE)
            set(NST_VERSION_FULL "${NST_GIT_DESCRIBE}")
        endif()
    endif()
endif()
if(NST_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)")
    set(NST_VERSION "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.${CMAKE_MATCH_3}")
else()
    set(NST_VERSION "${NST_VERSION_DEFAULT}")
endif()
project("NST"
    DESCRIPTION "NVIDIA Streaming Telemetry client library"
    LANGUAGES C CXX
    VERSION "${NST_VERSION}")

include(GNUInstallDirs)

if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
    set(NST_PKG_CONFIG_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
else()
    set(NST_PKG_CONFIG_LIBDIR "\${exec_prefix}/${CMAKE_INSTALL_LIBDIR}")
endif()
if(IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
    set(NST_PKG_CONFIG_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}")
else()
    set(NST_PKG_CONFIG_INCLUDEDIR "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
endif()

# build type
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Choose the build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release" "RelWithDebInfo" "MinSizeRel")
endif()
set(CMAKE_CONFIGURATION_TYPES ${CMAKE_BUILD_TYPE} CACHE INTERNAL "Active configuration" FORCE)

# Turn on coverage for Debug build type only, but never together with a
# sanitizer or an explicit opt-out. The asan/tsan/valgrind trees also configure
# as Debug; layering gcov's --coverage on top of -fsanitize writes .gcda files
# into their persistent _out/cmake-{asan,tsan} build dirs, and on any
# incremental rerun gcov fails to merge them ("cannot merge previous GCDA
# file: corrupt arc tag"). Valgrind on a coverage build is also many times
# slower than memcheck needs to be. Coverage is collected from the dedicated
# coverage/unit targets, not from sanitizer or valgrind runs.
option(NST_ENABLE_COVERAGE "Instrument Debug builds for gcovr" ON)
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    if(CMAKE_CXX_FLAGS MATCHES "-fsanitize" OR CMAKE_C_FLAGS MATCHES "-fsanitize")
        message(STATUS "Sanitizer build detected; code coverage disabled")
    elseif(NOT NST_ENABLE_COVERAGE)
        message(STATUS "NST_ENABLE_COVERAGE=OFF; code coverage disabled")
    else()
        message(STATUS "Code coverage enabled for Debug build type")
        # Worker threads share coverage counters; non-atomic updates corrupt gcov data.
        set(CMAKE_CXX_FLAGS " ${CMAKE_CXX_FLAGS} --coverage -fprofile-update=atomic")
        set(CMAKE_C_FLAGS " ${CMAKE_C_FLAGS} --coverage -fprofile-update=atomic")
    endif()
endif()

option(BUILD_SHARED_LIBS "Build shared libraries instead of static ones" ON)
option(NST_ENABLE_TESTS "Enable unit tests (Catch2)" ON)
option(NST_ENABLE_STATISTICS "Enable libnst and gateway statistics" OFF)
option(NST_BUILD_GATEWAY_BENCHMARKS "Build manual gateway performance benchmarks" OFF)
option(NST_BUILD_PRODUCER_BENCHMARKS "Build the manual producer path benchmark" OFF)
option(NST_ENABLE_FUZZING "Enable fuzz testing with libFuzzer (requires Clang)" OFF)
option(NST_BUILD_GATEWAY_PATH_BENCHMARK "Build the manual gateway path benchmark" OFF)
option(NST_GENERATE_DOCS "Generate documentation (Doxygen)" ON)
option(NST_ENABLE_QUIC "Build the QUIC transport (MsQuic and the OpenSSL it links)" ON)
option(NST_BUILD_OPENBMC_EXTENSION
    "Build the OpenBMC extension: a D-Bus lifecycle daemon around libnst_gateway (needs libsystemd; sdbusplus with the lifecycle code)" OFF)

set(NST_STATISTICS_CFLAGS "")
if(NST_ENABLE_STATISTICS)
    set(NST_STATISTICS_CFLAGS " -DNST_ENABLE_STATISTICS")
endif()

# The macro is negative so that a consumer building against a default (QUIC)
# install without our pkg-config flags still sees the whole public API.
set(NST_QUIC_CFLAGS "")
if(NOT NST_ENABLE_QUIC)
    set(NST_QUIC_CFLAGS " -DNST_DISABLE_QUIC")
    add_compile_definitions(NST_DISABLE_QUIC)
    if(NST_BUILD_OPENBMC_EXTENSION)
        message(FATAL_ERROR "NST_BUILD_OPENBMC_EXTENSION requires NST_ENABLE_QUIC: the daemon's only egress is a QUIC stream")
    endif()
    if(NST_BUILD_GATEWAY_BENCHMARKS)
        message(FATAL_ERROR "NST_BUILD_GATEWAY_BENCHMARKS requires NST_ENABLE_QUIC: the benchmark receiver uses MsQuic")
    endif()
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# packaging
set(CPACK_GENERATOR "TGZ")
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _arch)
string(TOLOWER "lib${CMAKE_PROJECT_NAME}-${CMAKE_PROJECT_VERSION}-${CMAKE_SYSTEM_NAME}-${_arch}" PACKAGE_FILE_NAME)
set(CPACK_PACKAGE_FILE_NAME ${PACKAGE_FILE_NAME})

set(CPACK_SOURCE_GENERATOR "TGZ")
string(TOLOWER "lib${CMAKE_PROJECT_NAME}-${CMAKE_PROJECT_VERSION}-${CMAKE_SYSTEM_NAME}-source" NST_SOURCE_PACKAGE_FILE_NAME)
set(CPACK_SOURCE_PACKAGE_FILE_NAME "${NST_SOURCE_PACKAGE_FILE_NAME}")
set(CPACK_SOURCE_INSTALLED_DIRECTORIES "${CMAKE_BINARY_DIR}/nst;/")
set(CPACK_RESOURCE_FILE_README "${CMAKE_SOURCE_DIR}/README.md")

# Binary packages: CPack produces one TGZ per component (see cpack_add_component below).
#   libnst     — libraries, headers, gateway, demos, unit test runner (test_nst)
#   libnst_qa  — nstigator, nstener, actuate + scripts/qa/e2e (functional E2E QA)
set(CPACK_ARCHIVE_COMPONENT_INSTALL ON)
set(CPACK_COMPONENTS_GROUPING IGNORE)

# platform
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(NST_TARGET_LINUX 1)
else()
    message(FATAL_ERROR "Unknown target platform")
endif()

# C/C++
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT NST_ENABLE_FUZZING)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-stdlib=libc++>)
    add_link_options(-stdlib=libc++)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
    add_compile_options(-Wall -Wextra -Werror)
endif()

# code formatting
find_program(CLANG_FORMAT "clang-format-18")
if(CLANG_FORMAT)
    file(GLOB_RECURSE ALL_SOURCE_FILES CONFIGURE_DEPENDS
        "${PROJECT_SOURCE_DIR}/*.c"
        "${PROJECT_SOURCE_DIR}/*.cpp"
        "${PROJECT_SOURCE_DIR}/*.h"
    )
    # Exclude vendored/generated trees from formatting checks.
    list(FILTER ALL_SOURCE_FILES EXCLUDE REGEX "^${PROJECT_SOURCE_DIR}/third_party/")
    list(FILTER ALL_SOURCE_FILES EXCLUDE REGEX "^${PROJECT_SOURCE_DIR}/schema/")
    list(FILTER ALL_SOURCE_FILES EXCLUDE REGEX "^${PROJECT_SOURCE_DIR}/api/generated/")
    list(FILTER ALL_SOURCE_FILES EXCLUDE REGEX "^${PROJECT_SOURCE_DIR}/_out/")
    list(FILTER ALL_SOURCE_FILES EXCLUDE REGEX "^${PROJECT_SOURCE_DIR}/build/")
    list(FILTER ALL_SOURCE_FILES EXCLUDE REGEX "^${PROJECT_SOURCE_DIR}/third_party/")

    add_custom_target(format COMMAND ${CLANG_FORMAT} -i ${ALL_SOURCE_FILES})
    add_custom_target(check-format COMMAND ${CLANG_FORMAT} --dry-run --Werror ${ALL_SOURCE_FILES})
else()
    message(WARNING "clang-format-18 not found, source code formatting targets will not be available")
endif()

# documentation
if(NST_GENERATE_DOCS)
    find_package(Doxygen)
    if(DOXYGEN_FOUND)
        set(DOXYGEN_GENERATE_HTML YES)
        set(DOXYGEN_GENERATE_XML YES)
        # Report the full version string (release tag / 0.0.0-<short-sha> /
        # git-describe) rather than the strict semver PROJECT_VERSION, which
        # doxygen_add_docs would otherwise use for PROJECT_NUMBER by default.
        set(DOXYGEN_PROJECT_NUMBER "${NST_VERSION_FULL}")

        # Document only libnst's own code. Point Doxygen at the libraries and
        # gateway sources rather than the whole project directory so it never
        # descends into fetched dependencies (FetchContent trees), the vendored
        # schemas, tests, other tools, or generated build output.
        doxygen_add_docs(
            doxygen
            "${PROJECT_SOURCE_DIR}/src"
            "${PROJECT_SOURCE_DIR}/tools/gateway"
            COMMENT "Generate doxygen documentation"
        )
    else()
        message(WARNING "Doxygen not found, documentation target will not be available")
    endif()
endif()

# dependencies. Sources are the pinned trees under third_party/.
include(FetchContent)
# Distributions (OpenBMC/Yocto, Debian) already package fmt.
# NST_USE_SYSTEM_DEPS=ON takes it from the build environment (find_package)
# instead of the vendored tree; the default keeps the vendored, pinned build.
option(NST_USE_SYSTEM_DEPS
    "Use the installed fmt package instead of the vendored tree" OFF)
if(NST_USE_SYSTEM_DEPS)
    find_package(fmt 11 CONFIG REQUIRED)
    message(STATUS "Using system fmt ${fmt_VERSION}")
else()
    set(_nst_fmt_src "${CMAKE_CURRENT_LIST_DIR}/third_party/fmt")
    if(NOT EXISTS "${_nst_fmt_src}/include/fmt/base.h")
        message(FATAL_ERROR "Vendored fmt is missing at ${_nst_fmt_src}")
    endif()
    file(READ "${_nst_fmt_src}/include/fmt/base.h" _nst_fmt_base)
    if(NOT _nst_fmt_base MATCHES "#define FMT_VERSION 120200")
        message(FATAL_ERROR "Vendored fmt at ${_nst_fmt_src} is not 12.2.0")
    endif()
    message(STATUS "Using vendored fmt 12.2.0 at ${_nst_fmt_src}")
    FetchContent_Declare(fmt
        SOURCE_DIR "${_nst_fmt_src}"
        SOURCE_SUBDIR _nst_fetch_only
    )
    FetchContent_MakeAvailable(fmt)
    add_library(fmt_headers INTERFACE)
    add_library(fmt::fmt ALIAS fmt_headers)
    target_include_directories(fmt_headers INTERFACE ${fmt_SOURCE_DIR}/include)
endif()
add_compile_definitions(FMT_HEADER_ONLY)

# MsQuic and the OpenSSL it links: the vendored trees by default, or the
# installed MsQuic package with NST_USE_SYSTEM_MSQUIC=ON (cmake/msquic-system.cmake).
# Without QUIC neither is configured, and the source package, which vendors
# both trees, is not offered.
if(NST_ENABLE_QUIC)
    include("${CMAKE_SOURCE_DIR}/cmake/msquic.cmake")
else()
    set(NST_SOURCE_DIST_AVAILABLE OFF)
endif()
# Gives a target MsQuic's headers and library; a no-op without QUIC.
function(nst_link_msquic target)
    if(NST_ENABLE_QUIC)
        target_include_directories(${target} PRIVATE "${NST_MSQUIC_INCLUDE_DIR}")
        target_link_libraries(${target} PRIVATE msquic)
        add_dependencies(${target} msquic_lib)
    endif()
endfunction()

set(NST_PKG_CONFIG_PRIVATE_LIBS "")
if(NOT BUILD_SHARED_LIBS)
    set(NST_PKG_CONFIG_PRIVATE_LIBS "-pthread")
    if(NST_ENABLE_QUIC)
        set(NST_PKG_CONFIG_PRIVATE_LIBS "-lmsquic ${NST_MSQUIC_PKG_CONFIG_PRIVATE_LIBS} -pthread")
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT NST_ENABLE_FUZZING)
        string(APPEND NST_PKG_CONFIG_PRIVATE_LIBS " -lc++")
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        string(APPEND NST_PKG_CONFIG_PRIVATE_LIBS " -lstdc++")
    endif()
endif()
configure_file(
    "${CMAKE_SOURCE_DIR}/cmake/libnst.pc.in"
    "${CMAKE_BINARY_DIR}/libnst.pc"
    @ONLY)

# Catch2 backs the unit tests in both tests/ and tools/nstoscope/tests/, and is
# populated here, in the top-level scope, so that both see it. Catch2 exports its
# extras/ directory (which holds the Catch module providing
# catch_discover_tests) into the CMAKE_MODULE_PATH of the populating scope only,
# so fetching it from one test subdirectory leaves `include(Catch)` unresolvable
# in the other, whichever CMake reaches second.
if(NST_ENABLE_TESTS)
    # Keep Catch2 static so the test runners need no Catch2 shared object at
    # runtime, then restore the project-wide setting for libnst itself.
    set(_nst_catch2_src "${CMAKE_CURRENT_LIST_DIR}/third_party/Catch2")
    if(NOT EXISTS "${_nst_catch2_src}/CMakeLists.txt")
        message(FATAL_ERROR "Vendored Catch2 is missing at ${_nst_catch2_src}")
    endif()
    file(READ "${_nst_catch2_src}/src/catch2/catch_version_macros.hpp" _nst_catch2_version)
    if(NOT _nst_catch2_version MATCHES "#define CATCH_VERSION_MAJOR 3" OR
            NOT _nst_catch2_version MATCHES "#define CATCH_VERSION_MINOR 16" OR
            NOT _nst_catch2_version MATCHES "#define CATCH_VERSION_PATCH 1")
        message(FATAL_ERROR "Vendored Catch2 at ${_nst_catch2_src} is not 3.16.1")
    endif()
    message(STATUS "Using vendored Catch2 3.16.1 at ${_nst_catch2_src}")
    set(NST_BUILD_SHARED_LIBS_SAVED ${BUILD_SHARED_LIBS})
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    include("${CMAKE_SOURCE_DIR}/cmake/vendored.cmake")
    FetchContent_Declare(Catch2 SOURCE_DIR "${_nst_catch2_src}")
    nst_without_coverage_begin()
    FetchContent_MakeAvailable(Catch2)
    nst_without_coverage_end()
    set(BUILD_SHARED_LIBS ${NST_BUILD_SHARED_LIBS_SAVED} CACHE BOOL "" FORCE)
endif()

enable_testing()

add_subdirectory("src")
add_subdirectory("schema_db")
add_subdirectory("tools")
add_subdirectory("examples")
if(NST_BUILD_OPENBMC_EXTENSION)
    add_subdirectory("extensions/openbmc")
endif()
if(NST_ENABLE_TESTS)
    add_subdirectory("tests")
endif()
if(NST_ENABLE_FUZZING)
    add_subdirectory("tests/fuzz")
endif()

install(FILES "${CMAKE_BINARY_DIR}/libnst.pc"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig"
    COMPONENT libnst)

install(DIRECTORY "${CMAKE_SOURCE_DIR}/scripts/qa/e2e/"
    DESTINATION share/libnst/scripts/qa/e2e
    COMPONENT libnst_qa
    FILES_MATCHING
    PATTERN "*.sh"
    PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
install(FILES "${CMAKE_SOURCE_DIR}/scripts/qa/e2e/qa-e2e-defaults.yaml"
    DESTINATION share/libnst/scripts/qa/e2e
    COMPONENT libnst_qa)

# License attribution: ship LICENSE, NOTICE.md, the concatenated THIRD_PARTY
# notice and the third-party license texts in both binary components.
foreach(_nst_pkg_component IN ITEMS libnst libnst_qa)
    install(FILES "${CMAKE_SOURCE_DIR}/LICENSE" "${CMAKE_SOURCE_DIR}/NOTICE.md"
                  "${CMAKE_CURRENT_LIST_DIR}/third_party/THIRD_PARTY"
            DESTINATION share/doc/libnst
            COMPONENT ${_nst_pkg_component})
    install(DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/third_party/licenses/"
            DESTINATION share/doc/libnst/third_party_licenses
            COMPONENT ${_nst_pkg_component})
endforeach()

# Omit Unspecified (e.g. FetchContent stduuid gsl/) from binary archives; only ship named components.
set(CPACK_COMPONENTS_ALL libnst libnst_qa)
# Stable TGZ basenames for release uploads (see .gitlab-ci.yml curl --upload-file patterns).
set(CPACK_ARCHIVE_LIBNST_FILE_NAME "${CPACK_PACKAGE_FILE_NAME}")
set(CPACK_ARCHIVE_LIBNST_QA_FILE_NAME "${CPACK_PACKAGE_FILE_NAME}-qa")
# nstoscope (NVML publisher) ships in its own component when built; it has
# different runtime requirements (needs libnvidia-ml.so.1) than libnst_qa.
if(NST_BUILD_NSTOSCOPE)
    list(APPEND CPACK_COMPONENTS_ALL nstoscope)
    set(CPACK_ARCHIVE_NSTOSCOPE_FILE_NAME "${CPACK_PACKAGE_FILE_NAME}-nstoscope")
endif()

# Build minimal source TGZ as part of `cmake --build ... --target package` (CPack binary run).
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/cmake")
configure_file(
    "${CMAKE_SOURCE_DIR}/cmake/cpack-install-source-first.cmake.in"
    "${CMAKE_BINARY_DIR}/cmake/cpack-install-source-first.cmake"
    @ONLY)
if(NOT DEFINED NST_SOURCE_DIST_AVAILABLE OR NST_SOURCE_DIST_AVAILABLE)
    set(CPACK_INSTALL_SCRIPTS "${CMAKE_BINARY_DIR}/cmake/cpack-install-source-first.cmake")
endif()

include(CPack)

cpack_add_component(libnst
    DISPLAY_NAME "libnst"
    DESCRIPTION "Libraries, headers, UDP/TCP input gateway with UDP/QUIC output, demos, nstener, and unit test runner (test_nst)")
cpack_add_component(libnst_qa
    DISPLAY_NAME "libnst QA"
    DESCRIPTION "libnst runtime, nstigator, nstener, actuate, and scripts under scripts/qa/e2e (functional E2E QA)")
if(NST_BUILD_NSTOSCOPE)
    cpack_add_component(nstoscope
        DISPLAY_NAME "nstoscope"
        DESCRIPTION "NVML telemetry publisher (nstoscope) plus bundled libnst runtime; requires libnvidia-ml.so.1 at runtime")
endif()

# The source package vendors the MsQuic and OpenSSL trees. A system-MsQuic
# build whose checkout lacks them (cmake/msquic-system.cmake sets
# NST_SOURCE_DIST_AVAILABLE=OFF) defines no source-package targets.
if(NOT DEFINED NST_SOURCE_DIST_AVAILABLE)
    set(NST_SOURCE_DIST_AVAILABLE ON)
endif()
if(NST_SOURCE_DIST_AVAILABLE)
add_custom_target(nst_stage_minimal_source_dist
    COMMAND ${CMAKE_COMMAND}
        -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DSTAGING_DIR=${CMAKE_BINARY_DIR}/nst
        -DNST_MSQUIC_SRC_DIR=${msquic_SOURCE_DIR}
        -DNST_OPENSSL_SRC_DIR=${NST_OPENSSL_SRC_DIR}
        -P ${CMAKE_SOURCE_DIR}/cmake/source-dist.cmake
    COMMENT "Stage minimal source tree under ${CMAKE_BINARY_DIR}/nst"
    VERBATIM)

# Minimal source tree TGZ (CPack package_source). Staging runs before CPack source step.
add_custom_target(nst_package_source
    COMMAND ${CMAKE_CPACK_COMMAND} --config "${CMAKE_BINARY_DIR}/CPackSourceConfig.cmake"
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
    DEPENDS nst_stage_minimal_source_dist
    COMMENT "Create minimal source TGZ (CPack)"
    VERBATIM)
endif()

# QA-only archive (matches CI target name). Requires a built tree; depends on nstigator so tools link.
add_custom_target(qa_package
    COMMAND ${CMAKE_CPACK_COMMAND}
        -G TGZ
        -D CPACK_COMPONENTS_ALL=libnst_qa
        --config "${CMAKE_BINARY_DIR}/CPackConfig.cmake"
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
    COMMENT "Create QA TGZ (QA tools + E2E scripts only)"
    VERBATIM)
add_dependencies(qa_package actuate nstener nstigator)
