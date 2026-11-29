# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

Include(FetchContent)

find_package(Threads REQUIRED)

# Catch2 (and the extras/ path that `include(Catch)` below resolves against) is
# populated by the top-level CMakeLists so both this directory and
# tools/nstoscope/tests/ see it.

add_library(nst_gateway_test_impl STATIC
    ../src/gateway/actuation_router.cpp
    ../src/gateway/actuation_router.h
    ../src/gateway/aggregation.cpp
    ../src/gateway/aggregation.h
    ../src/gateway/manifest_cache.cpp
    ../src/gateway/manifest_cache.h
    ../src/gateway/output.cpp
    ../src/gateway/output.h
    ../src/gateway/runtime.cpp
    ../src/gateway/runtime.h
    ../src/gateway/nst_gateway.cpp
)
target_include_directories(nst_gateway_test_impl PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/gateway
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/common
)
if(NST_ENABLE_QUIC)
    target_sources(nst_gateway_test_impl PRIVATE ../src/gateway/output_quic.cpp)
endif()
target_link_libraries(nst_gateway_test_impl PRIVATE
    Threads::Threads
    fmt::fmt
    nst_network
    nst_uri
    nst::schemas_cpp
)
if(NST_ENABLE_STATISTICS)
    target_link_libraries(nst_gateway_test_impl PRIVATE nst_statistics)
endif()
target_compile_definitions(nst_gateway_test_impl PRIVATE NST_GATEWAY_TESTING)
nst_link_msquic(nst_gateway_test_impl)

add_executable(test_nst
    test_actuation.cpp
    test_actuation_router.cpp
    test_statistics.cpp
    test_schema_database.cpp
    test_nst.cpp
    test_network_transport.cpp
    test_gateway.cpp
    test_tcp.cpp
    support/tsan_suppressions.cpp
    ../tools/gateway/cli.cpp
    ../tools/gateway/cli.h
)
target_link_libraries(test_nst
    PRIVATE
    Catch2::Catch2WithMain
    Threads::Threads
    fmt::fmt
    # Before nst: shared nst also exports the common TCP code, and the gateway
    # tests need the archive's copy, whose socket calls the --wrap options reach.
    nst_gateway_test_impl
    nst
    nst::schemas_cpp
)
target_link_options(test_nst
    PRIVATE
    "LINKER:--wrap=recv"
    "LINKER:--wrap=recvfrom"
    "LINKER:--wrap=send"
    "LINKER:--wrap=sendto"
    "LINKER:--wrap=accept4"
    "LINKER:--wrap=setsockopt"
    "LINKER:--wrap=getsockopt"
)
if(IS_ABSOLUTE "${CMAKE_INSTALL_DATADIR}")
    set(_schema_db_install_dir "${CMAKE_INSTALL_DATADIR}/libnst")
else()
    file(RELATIVE_PATH _schema_db_install_dir "${CMAKE_INSTALL_FULL_BINDIR}" "${CMAKE_INSTALL_FULL_DATADIR}/libnst")
endif()
target_compile_definitions(test_nst PRIVATE
    GATEWAY_EXECUTABLE_PATH="$<TARGET_FILE:gateway>"
    NSTENER_EXECUTABLE_PATH="$<TARGET_FILE:nstener>"
    NST_SCHEMA_DB_BINARY_DIR="${NST_SCHEMA_DB_BINARY_DIR}"
    NST_SCHEMA_DB_INSTALL_DIR="${_schema_db_install_dir}"
)
add_dependencies(test_nst gateway nstener)
if(NST_ENABLE_QUIC)
    target_sources(test_nst PRIVATE test_quic.cpp)
endif()
nst_link_msquic(test_nst)

include(CTest)
include(Catch)
# The QUIC payload round trip forks nstener, so it stays off default CTest.
catch_discover_tests(test_nst DISCOVERY_MODE PRE_TEST TEST_SPEC "~[nstener]")

if(NST_ENABLE_QUIC)
    add_custom_target(run_nstener_quic_test
        COMMAND $<TARGET_FILE:test_nst> "[nstener][quic]"
        DEPENDS test_nst
        USES_TERMINAL
        COMMENT "Run the Nstener QUIC integration test")
endif()

add_executable(test_nstener test_nstener.cpp)
target_link_libraries(test_nstener PRIVATE Catch2::Catch2WithMain fmt::fmt nst_tools_network nst_uri nst::schemas_cpp)
target_include_directories(test_nstener PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_BINARY_DIR}/src)
add_dependencies(test_nst test_nstener)
catch_discover_tests(test_nstener DISCOVERY_MODE PRE_TEST)

add_executable(test_gateway_integration test_gateway_integration.cpp support/tsan_suppressions.cpp)
find_program(NST_ENV_EXECUTABLE NAMES env REQUIRED)
find_program(NST_STDBUF_EXECUTABLE NAMES stdbuf REQUIRED)
target_link_libraries(test_gateway_integration
    PRIVATE
    Catch2::Catch2WithMain
    nst_gateway_test_impl
    Threads::Threads
    nst_gateway
    nst::schemas_cpp
)
nst_link_msquic(test_gateway_integration)
if(NST_ENABLE_QUIC)
    find_program(NST_OPENSSL_EXECUTABLE NAMES openssl REQUIRED)
    target_compile_definitions(test_gateway_integration PRIVATE OPENSSL_EXECUTABLE_PATH="${NST_OPENSSL_EXECUTABLE}")
endif()
target_include_directories(test_gateway_integration PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/gateway
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/common
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/network
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${CMAKE_CURRENT_BINARY_DIR}/../src
)
target_compile_definitions(test_gateway_integration PRIVATE
    API_DEMO_EXECUTABLE_PATH="$<TARGET_FILE:api_demo>"
    API_DEMO_C_EXECUTABLE_PATH="$<TARGET_FILE:api_demo_c>"
    ENV_EXECUTABLE_PATH="${NST_ENV_EXECUTABLE}"
    GATEWAY_EXECUTABLE_PATH="$<TARGET_FILE:gateway>"
    STDBUF_EXECUTABLE_PATH="${NST_STDBUF_EXECUTABLE}"
    NSTENER_EXECUTABLE_PATH="$<TARGET_FILE:nstener>"
)
add_dependencies(test_gateway_integration api_demo api_demo_c gateway nstener)

add_custom_target(run_gateway_integration_test
    COMMAND $<TARGET_FILE:test_gateway_integration>
    DEPENDS test_gateway_integration
    USES_TERMINAL
    COMMENT "Run the manual gateway integration test")

target_include_directories(test_nst PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../tools/gateway
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/gateway
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/network
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/utils
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/common
    ${CMAKE_CURRENT_BINARY_DIR}/../src
)

add_executable(test_nst_c_api_compile test_nst_c_api_compile.c)
target_link_libraries(test_nst_c_api_compile
    PRIVATE
    nst
)
set_target_properties(test_nst_c_api_compile PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    LINKER_LANGUAGE CXX
)
add_dependencies(test_nst test_nst_c_api_compile)
add_test(NAME test_nst_c_api_compile COMMAND $<TARGET_FILE:test_nst_c_api_compile>)

add_executable(test_nst_gateway_c_api_compile test_nst_gateway_c_api_compile.c)
target_link_libraries(test_nst_gateway_c_api_compile PRIVATE nst_gateway)
set_target_properties(test_nst_gateway_c_api_compile PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    LINKER_LANGUAGE CXX
)
add_dependencies(test_nst test_nst_gateway_c_api_compile)
add_test(NAME test_nst_gateway_c_api_compile COMMAND $<TARGET_FILE:test_nst_gateway_c_api_compile>)

if(NST_ENABLE_QUIC)
    # The system-MsQuic version probe (cmake/msquic-system-probe.cmake) has its
    # own cases, run as a cmake -P script against stand-in libraries; each case is
    # a one-file project, so a wrong library or a refusal is a failing process.
    # Every run works in a directory of its own under nst-cmake-tests
    # (cmake/tests/scratch.cmake), so ctest -j is safe.
    add_test(NAME test_cmake_msquic_system_probe
        COMMAND "${CMAKE_COMMAND}"
            "-DNST_CMAKE_TEST_DIR=${CMAKE_BINARY_DIR}/nst-cmake-tests"
            "-DNST_CASE_GENERATOR=${CMAKE_GENERATOR}"
            "-DNST_CASE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
            -P "${CMAKE_SOURCE_DIR}/cmake/tests/msquic-system-probe.cmake"
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
endif()

find_program(NST_PKG_CONFIG_EXECUTABLE NAMES pkg-config)
if(NST_PKG_CONFIG_EXECUTABLE)
    add_test(NAME test_pkg_config_version
        COMMAND "${NST_PKG_CONFIG_EXECUTABLE}" --exact-version=${PROJECT_VERSION} libnst)
    add_test(NAME test_pkg_config_flags
        COMMAND "${NST_PKG_CONFIG_EXECUTABLE}" --cflags --libs libnst)
    add_test(NAME test_nst_gateway_pkg_config_version
        COMMAND "${NST_PKG_CONFIG_EXECUTABLE}" --exact-version=${PROJECT_VERSION} libnst_gateway)
    add_test(NAME test_nst_gateway_pkg_config_flags
        COMMAND "${NST_PKG_CONFIG_EXECUTABLE}" --cflags --libs libnst_gateway)
    add_test(NAME test_nst_gateway_pkg_config_static_flags
        COMMAND "${NST_PKG_CONFIG_EXECUTABLE}" --cflags --libs --static libnst_gateway)
    set(_nst_pkg_config_relocated_prefix "/tmp/libnst-pkg-config-relocated")
    add_test(NAME test_pkg_config_relocated_flags
        COMMAND "${NST_PKG_CONFIG_EXECUTABLE}"
            --define-variable=prefix=${_nst_pkg_config_relocated_prefix}
            --cflags --libs libnst)

    set(_nst_pkg_config_environment
        "PKG_CONFIG_PATH="
        "PKG_CONFIG_LIBDIR=${CMAKE_BINARY_DIR}"
        "PKG_CONFIG_ALLOW_SYSTEM_CFLAGS=1"
        "PKG_CONFIG_ALLOW_SYSTEM_LIBS=1")
    set_tests_properties(
        test_pkg_config_version
        test_pkg_config_flags
        test_pkg_config_relocated_flags
        test_nst_gateway_pkg_config_version
        test_nst_gateway_pkg_config_flags
        test_nst_gateway_pkg_config_static_flags
        PROPERTIES
        ENVIRONMENT "${_nst_pkg_config_environment}")

    set(_nst_pkg_config_feature_flags "")
    set(_nst_pkg_config_forbidden_flags "")
    if(NST_ENABLE_STATISTICS)
        set(_nst_pkg_config_feature_flags "-DNST_ENABLE_STATISTICS.*")
    else()
        list(APPEND _nst_pkg_config_forbidden_flags "NST_ENABLE_STATISTICS")
    endif()
    # Statistics flags precede the QUIC flag in Cflags; a build without QUIC
    # links no MsQuic, even statically.
    if(NST_ENABLE_QUIC)
        list(APPEND _nst_pkg_config_forbidden_flags "NST_DISABLE_QUIC")
    else()
        string(APPEND _nst_pkg_config_feature_flags "-DNST_DISABLE_QUIC.*")
        list(APPEND _nst_pkg_config_forbidden_flags "-lmsquic")
    endif()
    set_tests_properties(
        test_pkg_config_flags
        test_pkg_config_relocated_flags
        test_nst_gateway_pkg_config_flags
        test_nst_gateway_pkg_config_static_flags
        PROPERTIES FAIL_REGULAR_EXPRESSION "${_nst_pkg_config_forbidden_flags}")
    set(_nst_pkg_config_expected_flags
        "-I${CMAKE_INSTALL_FULL_INCLUDEDIR}.*${_nst_pkg_config_feature_flags}-L${CMAKE_INSTALL_FULL_LIBDIR}.*-lnst")
    set_tests_properties(test_pkg_config_flags PROPERTIES
        PASS_REGULAR_EXPRESSION "${_nst_pkg_config_expected_flags}")
    set_tests_properties(test_nst_gateway_pkg_config_flags PROPERTIES
        PASS_REGULAR_EXPRESSION
            "-I${CMAKE_INSTALL_FULL_INCLUDEDIR}.*${_nst_pkg_config_feature_flags}-L${CMAKE_INSTALL_FULL_LIBDIR}.*-lnst_gateway")
    set_tests_properties(test_nst_gateway_pkg_config_static_flags PROPERTIES
        PASS_REGULAR_EXPRESSION "${_nst_pkg_config_feature_flags}-lnst_gateway.*-pthread")

    if(IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
        set(_nst_pkg_config_expected_relocated_includedir "${CMAKE_INSTALL_INCLUDEDIR}")
    else()
        set(_nst_pkg_config_expected_relocated_includedir
            "${_nst_pkg_config_relocated_prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
    endif()
    if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
        set(_nst_pkg_config_expected_relocated_libdir "${CMAKE_INSTALL_LIBDIR}")
    else()
        set(_nst_pkg_config_expected_relocated_libdir
            "${_nst_pkg_config_relocated_prefix}/${CMAKE_INSTALL_LIBDIR}")
    endif()
    set(_nst_pkg_config_expected_relocated_flags
        "-I${_nst_pkg_config_expected_relocated_includedir}.*${_nst_pkg_config_feature_flags}-L${_nst_pkg_config_expected_relocated_libdir}.*-lnst")
    set_tests_properties(test_pkg_config_relocated_flags PROPERTIES
        PASS_REGULAR_EXPRESSION "${_nst_pkg_config_expected_relocated_flags}")
else()
    message(STATUS "pkg-config not found; pkg-config metadata tests will be skipped")
endif()

install(TARGETS test_nst DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT libnst_qa)
