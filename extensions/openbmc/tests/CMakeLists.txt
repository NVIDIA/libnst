# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# Tests mirror the layers. Each layer is tested alone against a double at its
# boundary; only tests/integration/ runs the real daemon on a session bus.
# Exit code 77 = skipped (tool missing), mapped with SKIP_RETURN_CODE.

set(_ext_src ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(_py ${Python3_EXECUTABLE})
# The session-bus wrappers run the executables themselves, so CMake's implicit
# emulator handling (a bare target name as COMMAND) does not apply; the
# emulator is passed explicitly, empty on a native build.
set(_emulator ${CMAKE_CROSSCOMPILING_EMULATOR})

# ---- contract -----------------------------------------------------------
add_test(NAME openbmc_extension_contract_schema
    COMMAND ${_py} -I ${CMAKE_CURRENT_SOURCE_DIR}/contract/contract_schema_test.py ${NST_OPENBMC_CONTRACT})
add_test(NAME openbmc_extension_contract_gateway_conf
    COMMAND ${_py} -I ${CMAKE_CURRENT_SOURCE_DIR}/contract/gateway_conf_test.py ${NST_OPENBMC_CONTRACT} ${_ext_src}/data/gateway.conf)
add_test(NAME openbmc_extension_contract_readme
    COMMAND ${_py} ${_ext_src}/scripts/gen_contract.py check ${NST_OPENBMC_CONTRACT} ${_ext_src}/README.md)

if(TARGET Catch2::Catch2WithMain)
    # ---- inputs ---------------------------------------------------------
    add_executable(nst_ext_inputs_test
        inputs/client_identity_test.cpp
        inputs/config_file_test.cpp
        inputs/desired_state_test.cpp
        inputs/settings_source_test.cpp
        inputs/trust_bundle_test.cpp)
    target_link_libraries(nst_ext_inputs_test PRIVATE nst_ext_inputs Catch2::Catch2WithMain)
    # The bus-tagged cases open a session bus and skip without one; the wrapper provides it.
    add_test(NAME openbmc_extension_inputs
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/with_session_bus.sh $<TARGET_FILE:nst_ext_inputs_test>)
    set_tests_properties(openbmc_extension_inputs PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)

    # ---- outputs (needs a session bus; the wrapper skips when absent) ---
    add_executable(nst_ext_outputs_test outputs/dbus_iface_test.cpp outputs/participant_iface_test.cpp)
    target_link_libraries(nst_ext_outputs_test PRIVATE nst_ext_outputs Catch2::Catch2WithMain)
    add_test(NAME openbmc_extension_outputs
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/with_session_bus.sh ${_emulator} $<TARGET_FILE:nst_ext_outputs_test>)
    set_tests_properties(openbmc_extension_outputs PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)

    # ---- runner: compiled again against a fake C API, never the library ---
    add_executable(nst_ext_runner_test
        runner/gateway_runner_test.cpp
        runner/fake_gateway_api.cpp
        ${_ext_src}/runner/gateway_runner.cpp)
    target_include_directories(nst_ext_runner_test PRIVATE
        ${_ext_src}
        ${_ext_src}/../../src/gateway
        ${_ext_src}/../../src/common)
    target_compile_features(nst_ext_runner_test PRIVATE cxx_std_17)
    target_link_libraries(nst_ext_runner_test PRIVATE Catch2::Catch2WithMain Threads::Threads)
    add_test(NAME openbmc_extension_runner COMMAND nst_ext_runner_test)
    set_tests_properties(openbmc_extension_runner PROPERTIES TIMEOUT 60)
else()
    message(STATUS "openbmc extension: Catch2 not available (NST_ENABLE_TESTS=OFF); C++ layer tests skipped")
endif()

# ---- integration: the daemon on a private session bus -------------------
add_test(NAME openbmc_extension_integration
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/integration/run_session_bus.sh $<TARGET_FILE:nst-gateway-openbmc> ${NST_OPENBMC_CONTRACT} ${_emulator})
set_tests_properties(openbmc_extension_integration PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
