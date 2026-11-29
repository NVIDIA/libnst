// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace nstoscope
{

enum class LogLevel
{
    Debug,
    Info,
    Warn,
    Error
};

void SetLogLevel(LogLevel level);
LogLevel GetLogLevel();

bool IsLogLevelEnabled(LogLevel level);

void Log(LogLevel level, std::string_view message);

inline void LogDebug(std::string_view m)
{
    if(IsLogLevelEnabled(LogLevel::Debug))
    {
        Log(LogLevel::Debug, m);
    }
}
inline void LogInfo(std::string_view m)
{
    if(IsLogLevelEnabled(LogLevel::Info))
    {
        Log(LogLevel::Info, m);
    }
}
inline void LogWarn(std::string_view m)
{
    if(IsLogLevelEnabled(LogLevel::Warn))
    {
        Log(LogLevel::Warn, m);
    }
}
inline void LogError(std::string_view m)
{
    if(IsLogLevelEnabled(LogLevel::Error))
    {
        Log(LogLevel::Error, m);
    }
}

std::optional<LogLevel> ParseLogLevel(std::string_view text);
std::string_view LogLevelToString(LogLevel level);

} // namespace nstoscope
