// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#include "outputs/log.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>

namespace nst::openbmc
{
static LogLevel &threshold()
{
    static LogLevel level = LogLevel::Info;
    return level;
}


bool parse_log_level(const std::string &text, LogLevel &out)
{
    std::string word(text);
    std::transform(word.begin(), word.end(), word.begin(), [](unsigned char c) { return std::tolower(c); });
    if(word == "error")
        out = LogLevel::Error;
    else if(word == "warning" || word == "warn")
        out = LogLevel::Warning;
    else if(word == "info")
        out = LogLevel::Info;
    else if(word == "debug")
        out = LogLevel::Debug;
    else
        return false;
    return true;
}


void set_log_level(LogLevel level)
{
    threshold() = level;
}


LogLevel log_level()
{
    return threshold();
}


void log(LogLevel level, const std::string &message)
{
    if(static_cast<int>(level) > static_cast<int>(threshold()))
        return;
    std::fprintf(stderr, "<%d>nst-gateway-openbmc: %s\n", static_cast<int>(level), message.c_str());
    std::fflush(stderr);
}
}
