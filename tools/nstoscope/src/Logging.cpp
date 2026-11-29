// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "Logging.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>

namespace nstoscope
{

namespace
{
// Mutable logger state is held in function-local statics (accessed via these
// helpers) rather than namespace-scope globals.
std::atomic<LogLevel> &LogLevelState()
{
    static std::atomic level{ LogLevel::Info };
    return level;
}

std::mutex &LogMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::string FormatTimestamp()
{
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto t = system_clock::to_time_t(now);
    const auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    std::tm tm{};
    gmtime_r(&t, &tm);
    std::ostringstream os;
    os << std::put_time(&tm, "%Y-%m-%dT%H:%M:%S") << '.' << std::setfill('0') << std::setw(3) << ms.count() << 'Z';
    return os.str();
}

std::string ToLower(std::string_view s)
{
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}
} // namespace

void SetLogLevel(LogLevel level)
{
    LogLevelState().store(level, std::memory_order_relaxed);
}

LogLevel GetLogLevel()
{
    return LogLevelState().load(std::memory_order_relaxed);
}

bool IsLogLevelEnabled(LogLevel level)
{
    return static_cast<int>(level) >= static_cast<int>(GetLogLevel());
}

void Log(LogLevel level, std::string_view message)
{
    if(!IsLogLevelEnabled(level))
    {
        return;
    }

    std::ostringstream line;
    line << '[' << FormatTimestamp() << "] [" << LogLevelToString(level) << "] " << message;

    std::ostream &out = (level == LogLevel::Warn || level == LogLevel::Error) ? std::cerr : std::cout;

    std::scoped_lock lock(LogMutex());
    out << line.str() << '\n';
    out.flush();
}

std::optional<LogLevel> ParseLogLevel(std::string_view text)
{
    const auto lower = ToLower(text);
    if(lower == "debug")
    {
        return LogLevel::Debug;
    }
    if(lower == "info")
    {
        return LogLevel::Info;
    }
    if(lower == "warn" || lower == "warning")
    {
        return LogLevel::Warn;
    }
    if(lower == "error" || lower == "err")
    {
        return LogLevel::Error;
    }
    return std::nullopt;
}

std::string_view LogLevelToString(LogLevel level)
{
    switch(level)
    {
    case LogLevel::Debug:
        return "DEBUG";
    case LogLevel::Info:
        return "INFO";
    case LogLevel::Warn:
        return "WARN";
    case LogLevel::Error:
        return "ERROR";
    }
    return "UNKNOWN";
}

} // namespace nstoscope
