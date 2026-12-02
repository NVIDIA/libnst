# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

add_executable(nstigator)
target_sources(nstigator
    PRIVATE
    "main.cpp"
)
target_link_libraries(nstigator
    PRIVATE
    fmt::fmt
    nst
    nst_uri
)
