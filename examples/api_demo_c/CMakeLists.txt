# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

add_executable(api_demo_c)
target_sources(api_demo_c
    PRIVATE
    "main.c"
)
target_link_libraries(api_demo_c
    PRIVATE
    nst
)
set_target_properties(api_demo_c PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    LINKER_LANGUAGE CXX
)
