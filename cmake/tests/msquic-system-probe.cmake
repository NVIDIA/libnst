# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# Cases for nst_msquic_probe_version (cmake/msquic-system-probe.cmake): the
# probe links the imported location of the active build type.
# Run: cmake -P msquic-system-probe.cmake   (ctest: test_cmake_msquic_system_probe)
#
# Two stand-in libmsquic.so are built from a minimal msquic.h, reporting
# 2.6.2 (the "Debug" location) and 2.6.3 (the "Release" location). Each case
# configures a one-file project that imports both and runs the probe for its
# CMAKE_BUILD_TYPE; the version printed tells which library was linked.
# Needs a C compiler; without one the suite is skipped with a message.

cmake_minimum_required(VERSION 3.22)

set(_helper "${CMAKE_CURRENT_LIST_DIR}/../msquic-system-probe.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/scratch.cmake")
nst_test_scratch(msquic-system-probe _tmp)

find_program(_ninja NAMES ninja ninja-build)
# The case projects are host projects about CMake's own behaviour: a
# CMAKE_TOOLCHAIN_FILE exported in the environment (CMake reads it since
# 3.21) must not turn them into cross builds, so it is unset for them.
set(_host_cmake "${CMAKE_COMMAND}" -E env --unset=CMAKE_TOOLCHAIN_FILE "${CMAKE_COMMAND}")
set(_make_program "")
if(DEFINED NST_CASE_GENERATOR AND NST_CASE_GENERATOR)
    if(DEFINED NST_CASE_MAKE_PROGRAM AND NST_CASE_MAKE_PROGRAM)
        set(_make_program "${NST_CASE_MAKE_PROGRAM}")
    endif()
elseif(_ninja)
    set(NST_CASE_GENERATOR "Ninja")
    set(_make_program "${_ninja}")
else()
    set(NST_CASE_GENERATOR "Unix Makefiles")
endif()
set(_program_arg "")
if(_make_program)
    set(_program_arg "-DCMAKE_MAKE_PROGRAM=${_make_program}")
endif()
message(STATUS "case projects use the ${NST_CASE_GENERATOR} generator")

# The stand-ins: the subset of the MsQuic API the probe uses.
set(_fake "${_tmp}/fake")
file(MAKE_DIRECTORY "${_fake}/include")
file(WRITE "${_fake}/include/msquic.h" [=[
#pragma once
#include <stdint.h>
typedef uint32_t QUIC_STATUS;
typedef void *HQUIC;
#define QUIC_FAILED(X) ((X) != 0)
#define QUIC_PARAM_GLOBAL_LIBRARY_VERSION 0x01000002
typedef QUIC_STATUS (*QUIC_GET_PARAM_FN)(HQUIC, uint32_t, uint32_t *, void *);
typedef struct QUIC_API_TABLE { QUIC_GET_PARAM_FN GetParam; } QUIC_API_TABLE;
QUIC_STATUS MsQuicOpen2(const QUIC_API_TABLE **api);
void MsQuicClose(const QUIC_API_TABLE *api);
]=])
file(WRITE "${_fake}/fake.c" [=[
#include <msquic.h>
#include <string.h>
static QUIC_STATUS get_param(HQUIC h, uint32_t param, uint32_t *length, void *buffer)
{
    (void)h;
    uint32_t v[4] = {2, 6, NST_FAKE_PATCH, 0};
    if (param != QUIC_PARAM_GLOBAL_LIBRARY_VERSION || *length < sizeof(v)) return 1;
    memcpy(buffer, v, sizeof(v));
    return 0;
}
static const QUIC_API_TABLE table = { get_param };
QUIC_STATUS MsQuicOpen2(const QUIC_API_TABLE **api) { *api = &table; return 0; }
void MsQuicClose(const QUIC_API_TABLE *api) { (void)api; }
]=])
file(WRITE "${_fake}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.22)
project(nst_probe_fakes C)
foreach(_v IN ITEMS 2 3)
    add_library(fake${_v} SHARED fake.c)
    target_include_directories(fake${_v} PRIVATE include)
    target_compile_definitions(fake${_v} PRIVATE NST_FAKE_PATCH=${_v})
    set_target_properties(fake${_v} PROPERTIES OUTPUT_NAME msquic
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib-2.6.${_v}")
endforeach()
]=])
execute_process(
    COMMAND ${_host_cmake} -S "${_fake}" -B "${_fake}/build" -G "${NST_CASE_GENERATOR}" ${_program_arg}
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    if(_out MATCHES "No CMAKE_C_COMPILER could be found" OR _err MATCHES "No CMAKE_C_COMPILER could be found")
        message(STATUS "SKIP: no C compiler, the probe cases need one")
        nst_test_scratch_remove("${_tmp}")
        return()
    endif()
    message(FATAL_ERROR "stand-in libraries: configure failed (exit ${_rc}): ${_out}${_err}")
endif()
execute_process(
    COMMAND ${_host_cmake} --build "${_fake}/build"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "stand-in libraries: build failed (exit ${_rc}): ${_out}${_err}")
endif()
set(_lib_262 "${_fake}/build/lib-2.6.2/libmsquic.so")
set(_lib_263 "${_fake}/build/lib-2.6.3/libmsquic.so")
foreach(_lib IN LISTS _lib_262 _lib_263)
    if(NOT EXISTS "${_lib}")
        message(FATAL_ERROR "stand-in library missing: ${_lib}")
    endif()
endforeach()

set(_failures 0)
set(_count 0)

# nst_case(<name> <build type> <expected version> <property>=<value>...)
function(nst_case name build_type expected)
    math(EXPR _n "${_count} + 1")
    set(_count ${_n} PARENT_SCOPE)
    set(_props "")
    foreach(_assignment IN LISTS ARGN)
        string(REGEX MATCH "^([^=]+)=(.*)$" _m "${_assignment}")
        string(REPLACE "|" ";" _value "${CMAKE_MATCH_2}")
        string(APPEND _props "set_property(TARGET msquic::msquic PROPERTY ${CMAKE_MATCH_1} \"${_value}\")\n")
    endforeach()
    set(_src "${_tmp}/${_count}")
    file(MAKE_DIRECTORY "${_src}")
    file(WRITE "${_src}/CMakeLists.txt"
        "cmake_minimum_required(VERSION 3.22)\n"
        "project(nst_probe_case C)\n"
        "add_library(msquic::msquic SHARED IMPORTED)\n"
        "${_props}"
        "include(\"${_helper}\")\n"
        "nst_msquic_probe_version(msquic::msquic \"${_fake}/include\" \"\${CMAKE_BUILD_TYPE}\" _v _e)\n"
        "message(STATUS \"RESULT=[\${_v}] ERROR=[\${_e}]\")\n")
    execute_process(
        COMMAND ${_host_cmake} -S "${_src}" -B "${_src}/build" -G "${NST_CASE_GENERATOR}"
            "-DCMAKE_BUILD_TYPE=${build_type}" ${_program_arg}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0 OR NOT _out MATCHES "RESULT=\\[([^]]*)\\] ERROR=\\[")
        message(SEND_ERROR "${name}: configure failed (exit ${_rc}): ${_out}${_err}")
        math(EXPR _f "${_failures} + 1")
        set(_failures ${_f} PARENT_SCOPE)
        return()
    endif()
    set(_got "${CMAKE_MATCH_1}")
    if(NOT "${_got}" STREQUAL "${expected}")
        message(SEND_ERROR "${name}: probed '${_got}', expected '${expected}': ${_out}")
        math(EXPR _f "${_failures} + 1")
        set(_failures ${_f} PARENT_SCOPE)
    else()
        message(STATUS "ok   ${name}: probed '${_got}'")
    endif()
endfunction()

set(_both "IMPORTED_CONFIGURATIONS=DEBUG|RELEASE" "IMPORTED_LOCATION_DEBUG=${_lib_262}" "IMPORTED_LOCATION_RELEASE=${_lib_263}")

nst_case("Release build probes the Release location" Release "2.6.3" ${_both})
nst_case("Debug build probes the Debug location" Debug "2.6.2" ${_both})
nst_case("RelWithDebInfo build probes the first listed configuration" RelWithDebInfo "2.6.2" ${_both})
nst_case("single Release location, Debug build" Debug "2.6.3"
    "IMPORTED_CONFIGURATIONS=RELEASE" "IMPORTED_LOCATION_RELEASE=${_lib_263}")
nst_case("unsuffixed location" Release "2.6.3" "IMPORTED_LOCATION=${_lib_263}")
nst_case("mapping decides" Release "2.6.2" ${_both} "MAP_IMPORTED_CONFIG_RELEASE=Debug")
nst_case("no build type probes the first listed configuration" "" "2.6.2" ${_both})
nst_case("no build type, Release listed first" "" "2.6.3" "IMPORTED_CONFIGURATIONS=RELEASE|DEBUG" "IMPORTED_LOCATION_DEBUG=${_lib_262}" "IMPORTED_LOCATION_RELEASE=${_lib_263}")
nst_case("missing library is an error, not a version" Release ""
    "IMPORTED_CONFIGURATIONS=RELEASE" "IMPORTED_LOCATION_RELEASE=${_tmp}/absent/libmsquic.so")
# MAP_IMPORTED_CONFIG_<CFG> set to the empty string is set (get_property SET)
# and names the unsuffixed location, as CMake links it
nst_case("mapping explicitly empty takes the unsuffixed location" Release "2.6.3"
    "IMPORTED_CONFIGURATIONS=RELEASE" "IMPORTED_LOCATION_RELEASE=${_lib_262}" "IMPORTED_LOCATION=${_lib_263}"
    "MAP_IMPORTED_CONFIG_RELEASE=")
nst_case("mapping that resolves to nothing is an error" Release ""
    "IMPORTED_CONFIGURATIONS=RELEASE" "IMPORTED_LOCATION_RELEASE=${_lib_263}" "MAP_IMPORTED_CONFIG_RELEASE=MinSizeRel")
nst_case("no location at all is an error" Release "")

if(_failures)
    message(FATAL_ERROR "${_failures} of ${_count} cases failed; scratch kept at ${_tmp}")
endif()
message(STATUS "${_count} cases passed")
nst_test_scratch_remove("${_tmp}")
