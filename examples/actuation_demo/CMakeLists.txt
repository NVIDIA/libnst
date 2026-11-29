# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

find_package(Threads REQUIRED)

add_executable(actuation_demo)
target_sources(actuation_demo
    PRIVATE
    "main.cpp"
)
target_link_libraries(actuation_demo
    PRIVATE
    fmt::fmt
    Threads::Threads
    nst
)
