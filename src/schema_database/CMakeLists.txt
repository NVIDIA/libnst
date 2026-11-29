# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# The sensor schema database (SchemaDatabase), compiled into libnst and reusable by other
# components such as the gateway. It carries DeviceURN packing so it needs no other libnst code.
add_library(nst_schema_database OBJECT
    "schema_database.cpp"
    "schema_database.h"
    "../private/device_urn.cpp"
    "../private/device_urn.h"
)
target_include_directories(nst_schema_database
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/.."
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../private"
        "${CMAKE_CURRENT_SOURCE_DIR}/../utils"
)
target_link_libraries(nst_schema_database
    PUBLIC
        nst::schemas_cpp
    PRIVATE
        fmt::fmt
)
