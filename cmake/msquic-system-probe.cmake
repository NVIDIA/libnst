# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# Configure-time version probe for an installed MsQuic (NST_USE_SYSTEM_MSQUIC
# on a native build). QUIC_PARAM_GLOBAL_LIBRARY_VERSION is the only version an
# installed MsQuic exposes, so a small program is built against the imported
# target and run. Cases: cmake/tests/msquic-system-probe.cmake.
#
# nst_msquic_imported_location(<imported target> <build type> <out-var>)
#   The library file the imported target links for <build type>, resolved as
#   CMake does: MAP_IMPORTED_CONFIG_<CFG> when set (get_property SET, so a
#   mapping set to the empty string counts and names the unsuffixed
#   IMPORTED_LOCATION; nothing else is tried when the mapping has no
#   location), else IMPORTED_LOCATION_<CFG>, then IMPORTED_LOCATION, then the
#   first IMPORTED_CONFIGURATIONS entry with a location. "" when none. Used
#   to name the file in messages and to refuse a target without a location
#   before try_run fails on it opaquely.
function(nst_msquic_imported_location target build_type out_var)
    set(${out_var} "" PARENT_SCOPE)
    # entries are "@<CFG>" (IMPORTED_LOCATION_<CFG>) or "@" (IMPORTED_LOCATION),
    # so an empty configuration survives list handling
    set(_try "@")
    set(_mapped FALSE)
    if(build_type)
        string(TOUPPER "${build_type}" _cfg)
        get_property(_mapped TARGET ${target} PROPERTY "MAP_IMPORTED_CONFIG_${_cfg}" SET)
        if(_mapped)
            get_property(_map TARGET ${target} PROPERTY "MAP_IMPORTED_CONFIG_${_cfg}")
            string(TOUPPER "${_map}" _map)
            set(_try)
            foreach(_c IN LISTS _map)
                list(APPEND _try "@${_c}")
            endforeach()
            if(NOT _try)
                set(_try "@")
            endif()
        else()
            set(_try "@${_cfg}" "@")
        endif()
    endif()
    if(NOT _mapped)
        get_target_property(_configs ${target} IMPORTED_CONFIGURATIONS)
        if(_configs)
            foreach(_c IN LISTS _configs)
                string(TOUPPER "${_c}" _c)
                list(APPEND _try "@${_c}")
            endforeach()
        endif()
    endif()
    foreach(_c IN LISTS _try)
        string(SUBSTRING "${_c}" 1 -1 _c)
        if(_c)
            get_target_property(_loc ${target} "IMPORTED_LOCATION_${_c}")
        else()
            get_target_property(_loc ${target} IMPORTED_LOCATION)
        endif()
        if(_loc)
            set(${out_var} "${_loc}" PARENT_SCOPE)
            return()
        endif()
    endforeach()
endfunction()

# nst_msquic_probe_version(<imported target> <include dir> <build type>
#                           <out-version> <out-error>)
#   <out-version> is "<major>.<minor>.<patch>" as the library reports it, or
#   "" with <out-error> saying what failed (no imported location for the
#   build type, compile/link log, or the exit code of the probe). The probe is
#   built for <build type> (CMAKE_TRY_COMPILE_CONFIGURATION), so the imported
#   location it links is the one the real build links: a package exporting
#   Debug and Release locations is probed in the active one, not in try_run's
#   own default configuration. With no build type (a multi-configuration
#   generator) try_run's default stands, which resolves the location as the
#   build would.
function(nst_msquic_probe_version target include_dir build_type out_version out_error)
    set(${out_version} "" PARENT_SCOPE)
    set(${out_error} "" PARENT_SCOPE)
    nst_msquic_imported_location(${target} "${build_type}" _location)
    if(NOT _location)
        get_target_property(_configs ${target} IMPORTED_CONFIGURATIONS)
        set(${out_error} "${target} exposes no IMPORTED_LOCATION for CMAKE_BUILD_TYPE='${build_type}' (IMPORTED_CONFIGURATIONS: '${_configs}')" PARENT_SCOPE)
        return()
    endif()
    set(_dir "${CMAKE_BINARY_DIR}/nst_msquic_probe")
    file(MAKE_DIRECTORY "${_dir}")
    file(WRITE "${_dir}/probe.c" [=[
#include <msquic.h>
#include <stdio.h>
int main(void)
{
    const QUIC_API_TABLE *api = NULL;
    uint32_t version[4] = {0, 0, 0, 0};
    uint32_t length = sizeof(version);
    if (QUIC_FAILED(MsQuicOpen2(&api))) {
        return 2;
    }
    if (QUIC_FAILED(api->GetParam(NULL, QUIC_PARAM_GLOBAL_LIBRARY_VERSION, &length, version))) {
        MsQuicClose(api);
        return 3;
    }
    printf("%u.%u.%u", (unsigned)version[0], (unsigned)version[1], (unsigned)version[2]);
    MsQuicClose(api);
    return 0;
}
]=])
    if(build_type)
        # function scope: the real project's value (if any) is untouched
        set(CMAKE_TRY_COMPILE_CONFIGURATION "${build_type}")
    endif()
    try_run(_run _compiled
        "${_dir}/build" "${_dir}/probe.c"
        LINK_LIBRARIES ${target}
        CMAKE_FLAGS "-DINCLUDE_DIRECTORIES=${include_dir}"
        COMPILE_OUTPUT_VARIABLE _compile_log
        RUN_OUTPUT_VARIABLE _version)
    if(NOT _compiled)
        set(${out_error} "could not compile or link against the installed MsQuic (${_location}):\n${_compile_log}" PARENT_SCOPE)
        return()
    endif()
    if(NOT _run EQUAL 0)
        set(${out_error} "the installed MsQuic (${_location}) did not report its version (exit ${_run})" PARENT_SCOPE)
        return()
    endif()
    set(${out_version} "${_version}" PARENT_SCOPE)
endfunction()
