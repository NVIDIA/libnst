# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

add_executable(sensor_db_demo)
target_sources(sensor_db_demo
    PRIVATE
    "main.cpp"
)
target_link_libraries(sensor_db_demo
    PRIVATE
    fmt::fmt
    nst
)
