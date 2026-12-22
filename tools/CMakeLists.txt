# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# Each tool lives in its own subdirectory. Keep every tool executable landing
# flat under <build>/tools/ (not <build>/tools/<tool>/) so CI artifact paths,
# packaging, and the QA E2E scripts (NST_BIN_DIR) keep working unchanged after
# the per-tool split.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tools")

# nstoscope needs CUDAToolkit (NVML), which the lean CI and cross environments
# don't have. Default OFF; it is built in its own CUDA-image job (CI target
# //tools/bazel:nstoscope; see ci/Dockerfile.nstoscope). Turn on with
# -DNST_BUILD_NSTOSCOPE=ON where NVML is present.
option(NST_BUILD_NSTOSCOPE "Build the nstoscope NVML telemetry publisher (needs CUDAToolkit/NVML)" OFF)

# Each tool's source subdirectory (tools/<name>/) would otherwise map to a build
# subdirectory of the same name (build/tools/<name>/), which collides with the
# flattened executable path build/tools/<name>. Point each subdirectory's build
# tree at build/tools/_build/<name> to keep build/tools/<name> free for the exe.
add_subdirectory(actuate    "${CMAKE_CURRENT_BINARY_DIR}/_build/actuate")
add_subdirectory(gateway    "${CMAKE_CURRENT_BINARY_DIR}/_build/gateway")
add_subdirectory(nstener     "${CMAKE_CURRENT_BINARY_DIR}/_build/nstener")
add_subdirectory(nstigator "${CMAKE_CURRENT_BINARY_DIR}/_build/nstigator")
if(NST_BUILD_GATEWAY_BENCHMARKS)
    add_subdirectory(gateway_bench "${CMAKE_CURRENT_BINARY_DIR}/_build/gateway_bench")
endif()
if(NST_BUILD_PRODUCER_BENCHMARKS)
    add_subdirectory(producer_bench "${CMAKE_CURRENT_BINARY_DIR}/_build/producer_bench")
endif()
if(NST_BUILD_NSTOSCOPE)
    add_subdirectory(nstoscope "${CMAKE_CURRENT_BINARY_DIR}/_build/nstoscope")
endif()
if(NST_BUILD_GATEWAY_PATH_BENCHMARK)
    add_subdirectory(gateway_path_bench "${CMAKE_CURRENT_BINARY_DIR}/_build/gateway_path_bench")
endif()

# `cmake --build . --target tools` builds every tool in one step.
add_custom_target(tools)
add_dependencies(tools actuate gateway nstener nstigator)
if(NST_BUILD_NSTOSCOPE)
    add_dependencies(tools nstoscope)
endif()

install(TARGETS nstener COMPONENT libnst)
install(TARGETS nstener nstigator actuate COMPONENT libnst_qa)
