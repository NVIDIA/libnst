# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# NST_USE_SYSTEM_MSQUIC=ON: link the MsQuic the build environment installed
# instead of building the vendored MsQuic and OpenSSL trees. Distributions that
# already package MsQuic (an OpenBMC/Yocto layer with a msquic recipe built
# against the platform OpenSSL) get one QUIC stack and one OpenSSL on the image,
# visible to their CVE and licence tooling. The vendored path in msquic.cmake is
# unchanged and remains the default.
#
# What is different in this mode:
# - MsQuic is the shared library its own CMake package exports
#   (share/msquic/msquic-config.cmake: msquic::msquic, msquic::inc, and the
#   legacy alias `msquic`). Only a shared libnst is supported: a static
#   libnst would have to carry the installed library's directory in its
#   pkg-config Libs.private, which this version does not do, so the
#   combination is refused at configure time.
# - No OpenSSL symbol prefix: there is only one OpenSSL in the process, the
#   platform's, so nothing can collide.
# - Trust: stock MsQuic adds a configured CA file to the system roots;
#   libnst then accepts a peer only when its verified chain ends at a
#   certificate from that file, so no MsQuic change is needed.
# - The MsQuic package exports no version. The packager states the version it
#   installed in NST_SYSTEM_MSQUIC_VERSION; it must have the same major.minor
#   as NST_MSQUIC_VERSION (a patch release, such as a CVE fix of MsQuic, is
#   accepted without a libnst release). Native builds also ask the installed
#   library for its version at configure time (msquic-system-probe.cmake) and
#   apply the same rule; cross builds rely on the stated value.
# - The source package vendors the pinned trees when the checkout has them
#   (third_party/msquic, third_party/openssl); otherwise the source-package
#   targets are not defined.

set(NST_SYSTEM_MSQUIC_VERSION "" CACHE STRING
    "Version of the installed MsQuic used with NST_USE_SYSTEM_MSQUIC (same major.minor as ${NST_MSQUIC_VERSION})")

if(NOT BUILD_SHARED_LIBS)
    message(FATAL_ERROR
        "Static libnst with the installed MsQuic (NST_USE_SYSTEM_MSQUIC=ON) is not supported in this version; "
        "build shared (BUILD_SHARED_LIBS=ON) or use the vendored MsQuic (NST_USE_SYSTEM_MSQUIC=OFF)")
endif()

find_package(msquic CONFIG REQUIRED)
if(NOT TARGET msquic::msquic)
    message(FATAL_ERROR
        "msquic-config.cmake provided no msquic::msquic target; "
        "NST_USE_SYSTEM_MSQUIC needs a shared MsQuic install (QUIC_BUILD_SHARED=ON)")
endif()
if(NOT TARGET msquic)
    # msquic-config.cmake adds this legacy alias itself; keep it for configs that do not.
    add_library(msquic ALIAS msquic::msquic)
endif()
if(NOT TARGET msquic_lib)
    # Consumers order their build after the vendored MsQuic archive through this
    # target; an installed library needs nothing built first.
    add_custom_target(msquic_lib)
endif()

# Accepted: the pin's major.minor with any patch level.
string(REGEX MATCH "^[0-9]+\\.[0-9]+" _nst_msquic_pin_mm "${NST_MSQUIC_VERSION}")
function(_nst_msquic_check_version version what)
    string(REGEX MATCH "^[0-9]+\\.[0-9]+" _mm "${version}")
    if(NOT _mm STREQUAL _nst_msquic_pin_mm)
        message(FATAL_ERROR
            "Installed MsQuic is ${version} (${what}); libnst requires ${_nst_msquic_pin_mm}.x "
            "(built and tested against ${NST_MSQUIC_VERSION})")
    endif()
endfunction()
if(NST_SYSTEM_MSQUIC_VERSION STREQUAL "")
    message(FATAL_ERROR
        "NST_USE_SYSTEM_MSQUIC=ON needs -DNST_SYSTEM_MSQUIC_VERSION=<version of the installed MsQuic>; "
        "libnst ${PROJECT_VERSION} is built and tested against MsQuic ${NST_MSQUIC_VERSION} and accepts ${_nst_msquic_pin_mm}.x")
endif()
_nst_msquic_check_version("${NST_SYSTEM_MSQUIC_VERSION}" "NST_SYSTEM_MSQUIC_VERSION")

# Public headers: msquic::msquic carries the install include directory. The
# property is a list; the entry holding msquic.h is the one used.
get_target_property(_nst_msquic_sys_inc_dirs msquic::msquic INTERFACE_INCLUDE_DIRECTORIES)
if(NOT _nst_msquic_sys_inc_dirs)
    find_path(_nst_msquic_sys_inc_dirs NAMES msquic.h)
endif()
set(_nst_msquic_sys_inc "")
foreach(_nst_msquic_sys_inc_dir IN LISTS _nst_msquic_sys_inc_dirs)
    if(_nst_msquic_sys_inc_dir AND EXISTS "${_nst_msquic_sys_inc_dir}/msquic.h")
        set(_nst_msquic_sys_inc "${_nst_msquic_sys_inc_dir}")
        break()
    endif()
endforeach()
if(NOT _nst_msquic_sys_inc)
    message(FATAL_ERROR
        "msquic.h not found for the installed MsQuic (looked in '${_nst_msquic_sys_inc_dirs}')")
endif()

# Native builds: confirm the library's own version. The probe is built for
# CMAKE_BUILD_TYPE, so it links the imported location the build links.
include("${CMAKE_CURRENT_LIST_DIR}/msquic-system-probe.cmake")
if(NOT CMAKE_CROSSCOMPILING)
    nst_msquic_probe_version(msquic::msquic "${_nst_msquic_sys_inc}" "${CMAKE_BUILD_TYPE}"
        _nst_msquic_probe_version _nst_msquic_probe_error)
    if(_nst_msquic_probe_error)
        message(FATAL_ERROR "System MsQuic: ${_nst_msquic_probe_error}")
    endif()
    _nst_msquic_check_version("${_nst_msquic_probe_version}" "reported by the library")
    message(STATUS "Using system MsQuic ${_nst_msquic_probe_version} (${_nst_msquic_sys_inc})")
else()
    message(STATUS "Using system MsQuic ${NST_SYSTEM_MSQUIC_VERSION} (${_nst_msquic_sys_inc}, stated by the packager)")
endif()

set(NST_MSQUIC_INCLUDE_DIR "${_nst_msquic_sys_inc}")
# Nothing of MsQuic is installed by libnst in this mode; the shared library is
# already on the system and carries its own private link dependencies.
set(NST_MSQUIC_LIBRARY "")
set(NST_MSQUIC_PKG_CONFIG_PRIVATE_LIBS "")

# Source package: vendor the checked-out trees when present, else no targets.
set(_nst_msquic_vendored "${CMAKE_CURRENT_LIST_DIR}/../third_party/msquic")
set(_nst_openssl_vendored "${CMAKE_CURRENT_LIST_DIR}/../third_party/openssl")
cmake_path(NORMAL_PATH _nst_msquic_vendored)
cmake_path(NORMAL_PATH _nst_openssl_vendored)
if(EXISTS "${_nst_msquic_vendored}/CMakeLists.txt" AND EXISTS "${_nst_openssl_vendored}/Configure")
    set(msquic_SOURCE_DIR "${_nst_msquic_vendored}")
    file(REAL_PATH "${_nst_openssl_vendored}" NST_OPENSSL_SRC_DIR)
    set(NST_SOURCE_DIST_AVAILABLE ON)
else()
    set(NST_SOURCE_DIST_AVAILABLE OFF)
    message(STATUS
        "Source-package targets (nst_stage_minimal_source_dist, nst_package_source) not defined: "
        "${_nst_msquic_vendored} or ${_nst_openssl_vendored} is absent in this system-MsQuic build")
endif()
