# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# Sample programs showing how to use the libnst APIs. Executables land flat
# under <build>/examples/; each subdirectory's build tree goes to
# <build>/examples/_build/<name> so it does not collide with the executable.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/examples")

add_subdirectory(actuation_demo "${CMAKE_CURRENT_BINARY_DIR}/_build/actuation_demo")
add_subdirectory(api_demo       "${CMAKE_CURRENT_BINARY_DIR}/_build/api_demo")
add_subdirectory(api_demo_c     "${CMAKE_CURRENT_BINARY_DIR}/_build/api_demo_c")
add_subdirectory(sensor_db_demo "${CMAKE_CURRENT_BINARY_DIR}/_build/sensor_db_demo")

# `cmake --build . --target examples` builds every example in one step.
add_custom_target(examples)
add_dependencies(examples actuation_demo api_demo api_demo_c sensor_db_demo)

install(TARGETS api_demo api_demo_c COMPONENT libnst)
