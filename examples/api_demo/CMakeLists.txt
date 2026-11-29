# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

add_executable(api_demo)
target_sources(api_demo
    PRIVATE
    "main.cpp"
)
target_link_libraries(api_demo
    PRIVATE
    fmt::fmt
    nst
)
