# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# Catch2 (and the extras/ path that `include(Catch)` below resolves against) is
# populated by libnst's top-level CMakeLists, which this tool builds as part of.

add_executable(test_nstoscope
    test_config.cpp
    test_logging.cpp
    test_nvml_client.cpp
    test_poll_loop.cpp
    test_sensor_registry.cpp
    test_nst_publisher.cpp
)

target_include_directories(test_nstoscope PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/tests
)

target_link_libraries(test_nstoscope
    PRIVATE
        Catch2::Catch2WithMain
        nstoscope_core
        nst_network
)

include(CTest)
include(Catch)
catch_discover_tests(test_nstoscope DISCOVERY_MODE PRE_TEST)
