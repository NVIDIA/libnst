// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <fmt/format.h>
#include <stdexcept>


/**
 * @brief Utility macro for throwing formatted error messages
 * @details Creates and throws a std::runtime_error with formatted message using fmt::format
 *          In debug builds, automatically includes file name and line number information
 *
 * Example:
 *   throw_error("failed to process data: {}", error_code);
 */
#ifdef NDEBUG
#define throw_error(...) throw std::runtime_error(fmt::format(__VA_ARGS__))
#else
#define throw_error(...) throw std::runtime_error(fmt::format("{} {{{}:{}}}", fmt::format(__VA_ARGS__), __FILE__, __LINE__))
#endif
