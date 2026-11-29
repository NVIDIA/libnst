// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>

namespace nst::openbmc
{
/** Log levels, ordered from most to least severe. Mirrors syslog/journal. */
enum class LogLevel
{
    Error = 3,
    Warning = 4,
    Info = 6,
    Debug = 7
};

/** Parse "error|warning|info|debug" (case-insensitive). Returns false on an unknown word. */
bool parse_log_level(const std::string &text, LogLevel &out);

/** Set the threshold; messages less severe than it are dropped. */
void set_log_level(LogLevel level);
LogLevel log_level();

/**
 * Write one line to stderr with the sd-daemon "<N>" prefix so journald
 * records the level. Lines are never longer than one message.
 */
void log(LogLevel level, const std::string &message);
}
