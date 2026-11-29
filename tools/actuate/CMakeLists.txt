# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# Links the network transport statically, like the gateway, because libnst hides it.
add_executable(actuate)
target_sources(actuate
    PRIVATE
    "main.cpp"
)
target_link_libraries(actuate
    PRIVATE
    fmt::fmt
    nst_tools_network
    nst_uri
    nst::schemas_cpp
)
target_include_directories(actuate
    PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
nst_link_msquic(actuate)
