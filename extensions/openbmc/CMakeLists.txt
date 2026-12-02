# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# OpenBMC extension of the NST gateway: one generic daemon around a
# libnst_gateway instance (settings object in, D-Bus state out, systemd
# lifecycle). Built only with NST_BUILD_OPENBMC_EXTENSION=ON; dependencies
# come from the build environment (libsystemd for sd-bus, sd-event and
# sd-daemon), never from vendored trees.
#
# Layers, one static library each. The link rules state the intended layer
# dependencies; the one they enforce is the library boundary (nst_gateway.h
# is on no include path but the runner's, so inputs/ or outputs/ including it
# fails to compile). The rest is checked in review from the includes:
#   nst_ext_runner   links nst_gateway only          (the C API boundary)
#   nst_ext_inputs   links libsystemd + contract + log (never nst_gateway)
#   nst_ext_outputs  links libsystemd + contract       (never nst_gateway)
#   nst-gateway-openbmc (main.cpp) links all three.
# Contract: contract.json -> generated/contract.hpp and the README tables.

find_package(PkgConfig REQUIRED)
pkg_check_modules(SYSTEMD REQUIRED IMPORTED_TARGET libsystemd>=246)  # sd_bus_request_name_async
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(Threads REQUIRED)

# ---- contract -----------------------------------------------------------
set(NST_OPENBMC_CONTRACT ${CMAKE_CURRENT_SOURCE_DIR}/contract.json)
set(NST_OPENBMC_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(NST_OPENBMC_CONTRACT_HPP ${NST_OPENBMC_GEN_DIR}/contract.hpp)
add_custom_command(
    OUTPUT ${NST_OPENBMC_CONTRACT_HPP}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${NST_OPENBMC_GEN_DIR}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_contract.py header ${NST_OPENBMC_CONTRACT} ${NST_OPENBMC_CONTRACT_HPP}
    DEPENDS ${NST_OPENBMC_CONTRACT} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_contract.py
    COMMENT "Generating contract.hpp from contract.json"
    VERBATIM)
add_custom_target(nst_ext_contract_gen DEPENDS ${NST_OPENBMC_CONTRACT_HPP})
add_library(nst_ext_contract INTERFACE)
add_dependencies(nst_ext_contract nst_ext_contract_gen)
target_include_directories(nst_ext_contract INTERFACE ${NST_OPENBMC_GEN_DIR} ${CMAKE_CURRENT_SOURCE_DIR})

# ---- outputs: log is its own tiny target so inputs may use it without
#      depending on the D-Bus façade -------------------------------------
add_library(nst_ext_log STATIC outputs/log.cpp)
target_compile_features(nst_ext_log PUBLIC cxx_std_17)
target_include_directories(nst_ext_log PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# ---- runner: the only code that includes nst_gateway.h ----------------
add_library(nst_ext_runner STATIC runner/gateway_runner.cpp)
target_compile_features(nst_ext_runner PUBLIC cxx_std_17)
target_include_directories(nst_ext_runner PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(nst_ext_runner PUBLIC nst_gateway Threads::Threads)
if(NST_ENABLE_STATISTICS)
    target_compile_definitions(nst_ext_runner PUBLIC NST_ENABLE_STATISTICS)
endif()

# ---- inputs: settings object, Truststore, configuration file -----------
add_library(nst_ext_inputs STATIC
    inputs/client_identity.cpp
    inputs/config_file.cpp
    inputs/settings_source.cpp
    inputs/trust_bundle.cpp
)
target_compile_features(nst_ext_inputs PUBLIC cxx_std_17)
target_link_libraries(nst_ext_inputs PUBLIC nst_ext_contract nst_ext_log PkgConfig::SYSTEMD)

# ---- outputs: D-Bus façade, systemd notify ------------------------------
add_library(nst_ext_outputs STATIC
    outputs/dbus_iface.cpp
    outputs/participant_iface.cpp
    outputs/systemd_notify.cpp
)
target_compile_features(nst_ext_outputs PUBLIC cxx_std_17)
target_link_libraries(nst_ext_outputs PUBLIC nst_ext_contract nst_ext_log PkgConfig::SYSTEMD)

# ---- the daemon ---------------------------------------------------------
add_executable(nst-gateway-openbmc main.cpp)
target_link_libraries(nst-gateway-openbmc PRIVATE nst_ext_inputs nst_ext_runner nst_ext_outputs)

include(GNUInstallDirs)
install(TARGETS nst-gateway-openbmc
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    COMPONENT libnst)

# The unit names the installed executable and configuration file, so it is
# generated from the install layout rather than shipped with /usr/bin baked in.
# Like libnst.pc, its paths are the configure-time layout (CMAKE_INSTALL_PREFIX
# and the GNUInstallDirs mapping of sysconfdir); an install-time --prefix
# override is not reflected in it.
set(NST_OPENBMC_SYSCONF_FILE "${CMAKE_INSTALL_FULL_SYSCONFDIR}/nst/gateway.conf")
configure_file(data/nst-gateway-openbmc.service.in ${CMAKE_CURRENT_BINARY_DIR}/nst-gateway-openbmc.service @ONLY)

# Unit and bus-policy directories. Each is a cache variable of type STRING
# (never PATH: cmake turns a relative -D PATH value into an absolute path under
# the working directory, which would defeat a prefix-relative override). A
# value given on the command line is taken as is and pkg-config is not
# probed. Otherwise the default comes from the installed systemd and dbus-1
# pkg-config files, with $PKG_CONFIG_SYSROOT_DIR stripped (Yocto reports
# sysroot paths), when their directory lies under CMAKE_INSTALL_PREFIX, stored
# prefix-relative so that DESTDIR staging, `cmake --install --prefix` and the
# CPack TGZ (relative paths only) all work. When pkg-config names a directory
# outside the prefix (prefix /usr/local, policy dir /usr/share/dbus-1/system.d)
# the conventional prefix-relative directory is used and a warning says what
# to set; an absolute value is installed as is and is not staged by CPack.
# Never ${CMAKE_INSTALL_LIBDIR} for the unit: it is architecture-specific on
# multiarch systems and not searched by systemd.
# Check after configuring: `grep NST_OPENBMC_ build/CMakeCache.txt` shows the
# value exactly as given (README, "Build").
function(nst_openbmc_prefixed_dir out_var pkg variable suffix fallback)
    if(DEFINED CACHE{${out_var}})
        # Given by the user (-D without a type arrives UNINITIALIZED): keep the
        # string as typed, no pkg-config probe, no warning.
        get_property(_type CACHE ${out_var} PROPERTY TYPE)
        if(_type STREQUAL "UNINITIALIZED")
            set_property(CACHE ${out_var} PROPERTY TYPE STRING)
            set_property(CACHE ${out_var} PROPERTY HELPSTRING "Install directory, absolute or relative to CMAKE_INSTALL_PREFIX")
        endif()
        return()
    endif()
    pkg_get_variable(_dir ${pkg} ${variable})
    if(_dir)
        set(_dir "${_dir}${suffix}")
        set(_sysroot "$ENV{PKG_CONFIG_SYSROOT_DIR}")
        if(_sysroot)
            string(LENGTH "${_sysroot}" _slen)
            string(FIND "${_dir}" "${_sysroot}" _sat)
            if(_sat EQUAL 0)
                string(SUBSTRING "${_dir}" ${_slen} -1 _dir)
            endif()
        endif()
        string(LENGTH "${CMAKE_INSTALL_PREFIX}/" _plen)
        string(FIND "${_dir}" "${CMAKE_INSTALL_PREFIX}/" _at)
        if(_at EQUAL 0)
            string(SUBSTRING "${_dir}" ${_plen} -1 _dir)
        else()
            message(WARNING "${pkg} reports ${_dir}, outside CMAKE_INSTALL_PREFIX=${CMAKE_INSTALL_PREFIX}; "
                "installing to ${fallback} under the prefix instead. Set -D${out_var}=${_dir} to install there (absolute paths are not packaged by CPack).")
            set(_dir "${fallback}")
        endif()
    else()
        set(_dir "${fallback}")
    endif()
    set(${out_var} "${_dir}" CACHE STRING "Install directory, absolute or relative to CMAKE_INSTALL_PREFIX")
endfunction()
nst_openbmc_prefixed_dir(NST_OPENBMC_SYSTEMD_UNIT_DIR systemd systemdsystemunitdir "" "lib/systemd/system")
nst_openbmc_prefixed_dir(NST_OPENBMC_DBUS_POLICY_DIR dbus-1 datadir "/dbus-1/system.d" "${CMAKE_INSTALL_DATADIR}/dbus-1/system.d")
message(STATUS "openbmc extension: unit dir ${NST_OPENBMC_SYSTEMD_UNIT_DIR}, bus policy dir ${NST_OPENBMC_DBUS_POLICY_DIR} (relative to ${CMAKE_INSTALL_PREFIX} unless absolute)")

install(FILES ${CMAKE_CURRENT_BINARY_DIR}/nst-gateway-openbmc.service
    DESTINATION ${NST_OPENBMC_SYSTEMD_UNIT_DIR}
    COMPONENT libnst)
install(FILES data/gateway.conf
    DESTINATION ${CMAKE_INSTALL_DOCDIR}/openbmc
    RENAME gateway.conf.example
    COMPONENT libnst)
install(FILES data/xyz.openbmc_project.Telemetry.NstGateway.conf
    DESTINATION ${NST_OPENBMC_DBUS_POLICY_DIR}
    COMPONENT libnst)
install(FILES contract.json README.md
    DESTINATION ${CMAKE_INSTALL_DOCDIR}/openbmc
    COMPONENT libnst)

# ---- tests: mirror the layers (tests/<layer>/) --------------------------
# C++ tests use the repo's vendored Catch2 (populated by the top-level
# CMakeLists under NST_ENABLE_TESTS); script tests need only python3.
if(NST_ENABLE_TESTS OR BUILD_TESTING)
    add_subdirectory(tests)
endif()
