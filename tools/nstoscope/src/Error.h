// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdexcept>

namespace nstoscope
{

// Dedicated exception type for nstoscope runtime failures, so call sites throw a
// specific exception rather than a generic std::runtime_error. Derives from
// std::runtime_error so existing catch(const std::runtime_error&) sites (e.g. the
// poll loop) still handle it.
class NstoscopeError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

} // namespace nstoscope
