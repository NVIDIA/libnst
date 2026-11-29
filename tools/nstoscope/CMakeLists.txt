# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# nstoscope: NVML telemetry publisher for NST via libnst.
#

# --- NVML (via CUDAToolkit) ---
find_package(CUDAToolkit REQUIRED)

find_package(Threads REQUIRED)

# --- Internal static library so the executable and test_nstoscope share code ---
add_library(nstoscope_core STATIC
    src/Config.cpp
    src/Logging.cpp
    src/NvmlClient.cpp
    src/PollLoop.cpp
    src/SensorRegistry.cpp
    src/NstPublisher.cpp
)
target_include_directories(nstoscope_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(nstoscope_core
    PUBLIC
        nst
        CUDA::nvml
        Threads::Threads
)

# --- Main executable ---
add_executable(nstoscope src/main.cpp)
target_link_libraries(nstoscope PRIVATE nstoscope_core)

# --- Tests ---
# Wire nstoscope's Catch2 unit tests into the same ctest run as libnst's, but
# only when the parent project has tests enabled.
if(NST_ENABLE_TESTS)
    add_subdirectory(tests)
endif()

# --- Install rules ---
# nstoscope has different runtime requirements than libnst_qa (it needs
# libnvidia-ml.so.1 at runtime), so it ships in its own CPack component.
install(TARGETS nstoscope
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    COMPONENT nstoscope)

# Bundle libnst.so into the component so the archive runs without separately
# shipping libnst (matches the standalone repo's packaging). COMPONENT must be
# repeated per artifact kind: in install(TARGETS) it binds to the artifact group
# it follows, so a single trailing COMPONENT would only tag RUNTIME and leave the
# shared library (a LIBRARY artifact) in the default "Unspecified" component --
# which `cmake --install --component nstoscope` would then skip.
install(TARGETS nst
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT nstoscope
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT nstoscope
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT nstoscope)

install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/nstoscope.conf
    DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/nstoscope
    RENAME nstoscope.conf.example
    COMPONENT nstoscope)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/README.md
    DESTINATION share/doc/libnst/nstoscope
    COMPONENT nstoscope)
