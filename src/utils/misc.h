// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>



/**
 * @brief Macro utilities for string conversion
 * @details XSTR converts its argument to a string after macro expansion
 *          STR converts its argument to a string directly
 *
 * Example:
 *   #define VERSION 1.0
 *   STR(VERSION) produces "1.0"
 */
#define XSTR(x) #x
#define STR(x) XSTR(x)


namespace nst
{

uint64_t get_current_timestamp_ms();

}
