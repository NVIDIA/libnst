// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <catch2/catch_test_macros.hpp>
#include "Logging.h"

using nstoscope::GetLogLevel;
using nstoscope::IsLogLevelEnabled;
using nstoscope::Log;
using nstoscope::LogDebug;
using nstoscope::LogError;
using nstoscope::LogInfo;
using nstoscope::LogLevel;
using nstoscope::LogLevelToString;
using nstoscope::LogWarn;
using nstoscope::ParseLogLevel;
using nstoscope::SetLogLevel;

namespace
{

// RAII guard so test cases that mutate the global log level can't bleed into
// other tests (which Catch2 may run in any order).
struct LogLevelScope
{
    LogLevel previous;
    explicit LogLevelScope(LogLevel level)
        : previous(GetLogLevel())
    {
        SetLogLevel(level);
    }
    ~LogLevelScope()
    {
        SetLogLevel(previous);
    }
};

} // namespace

TEST_CASE("SetLogLevel / GetLogLevel round-trip", "[logging]")
{
    LogLevelScope scope(LogLevel::Info);

    SetLogLevel(LogLevel::Debug);
    CHECK(GetLogLevel() == LogLevel::Debug);
    SetLogLevel(LogLevel::Info);
    CHECK(GetLogLevel() == LogLevel::Info);
    SetLogLevel(LogLevel::Warn);
    CHECK(GetLogLevel() == LogLevel::Warn);
    SetLogLevel(LogLevel::Error);
    CHECK(GetLogLevel() == LogLevel::Error);
}

TEST_CASE("IsLogLevelEnabled gates by threshold ordering", "[logging]")
{
    LogLevelScope scope(LogLevel::Warn);

    // At Warn, only Warn+Error fire.
    CHECK_FALSE(IsLogLevelEnabled(LogLevel::Debug));
    CHECK_FALSE(IsLogLevelEnabled(LogLevel::Info));
    CHECK(IsLogLevelEnabled(LogLevel::Warn));
    CHECK(IsLogLevelEnabled(LogLevel::Error));

    SetLogLevel(LogLevel::Debug);
    CHECK(IsLogLevelEnabled(LogLevel::Debug));
    CHECK(IsLogLevelEnabled(LogLevel::Info));
    CHECK(IsLogLevelEnabled(LogLevel::Warn));
    CHECK(IsLogLevelEnabled(LogLevel::Error));

    SetLogLevel(LogLevel::Error);
    CHECK_FALSE(IsLogLevelEnabled(LogLevel::Debug));
    CHECK_FALSE(IsLogLevelEnabled(LogLevel::Info));
    CHECK_FALSE(IsLogLevelEnabled(LogLevel::Warn));
    CHECK(IsLogLevelEnabled(LogLevel::Error));
}

TEST_CASE("Log helper functions exercise both stdout and stderr paths", "[logging]")
{
    LogLevelScope scope(LogLevel::Debug);

    // Catch2 captures stdout/stderr by default, so this won't pollute test output.
    // We're not asserting output here -- the goal is to walk every formatting branch
    // (timestamp, level tag, stream selection, mutex) for coverage.
    LogDebug("debug message");
    LogInfo("info message");
    LogWarn("warn message");
    LogError("error message");

    // Direct Log() with level-below-threshold should short-circuit the format path.
    SetLogLevel(LogLevel::Error);
    Log(LogLevel::Debug, "filtered out");
    Log(LogLevel::Info, "also filtered");

    // Helpers also early-return when the level is below threshold.
    LogDebug("squelched");
    LogInfo("squelched");
    LogWarn("squelched");
}

TEST_CASE("LogLevelToString covers all enum values", "[logging]")
{
    CHECK(LogLevelToString(LogLevel::Debug) == "DEBUG");
    CHECK(LogLevelToString(LogLevel::Info) == "INFO");
    CHECK(LogLevelToString(LogLevel::Warn) == "WARN");
    CHECK(LogLevelToString(LogLevel::Error) == "ERROR");
    CHECK(LogLevelToString(static_cast<LogLevel>(99)) == "UNKNOWN");
}

TEST_CASE("LogError early-returns when global level is above Error", "[logging]")
{
    LogLevelScope scope(LogLevel::Info);
    SetLogLevel(static_cast<LogLevel>(999));
    LogError("filtered by invalid high threshold");
}

TEST_CASE("ParseLogLevel mixed-case variants and surrounding whitespace", "[logging]")
{
    CHECK(ParseLogLevel("DEBUG") == LogLevel::Debug);
    CHECK(ParseLogLevel("DeBuG") == LogLevel::Debug);
    CHECK(ParseLogLevel("info") == LogLevel::Info);
    CHECK(ParseLogLevel("Info") == LogLevel::Info);
    CHECK(ParseLogLevel("warn") == LogLevel::Warn);
    CHECK(ParseLogLevel("WARNING") == LogLevel::Warn);
    CHECK(ParseLogLevel("error") == LogLevel::Error);
    CHECK(ParseLogLevel("ERR") == LogLevel::Error);

    // Negative cases.
    CHECK_FALSE(ParseLogLevel("verbose").has_value());
    CHECK_FALSE(ParseLogLevel("inf").has_value());
    CHECK_FALSE(ParseLogLevel(" debug").has_value()); // we don't trim
    CHECK_FALSE(ParseLogLevel("0").has_value());
}
