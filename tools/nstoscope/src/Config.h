// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <iosfwd>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>
#include "Logging.h"

namespace nstoscope
{

struct Config
{
    std::string endpoint = "udp://127.0.0.1:9091";
    // How often to sample NVML and buffer readings (the "collection" cadence).
    uint64_t pollIntervalMs = 1000;
    // How often to flush buffered readings as a time-series datagram (the
    // "publish" cadence). When unset, defaults to pollIntervalMs so existing
    // configs see no behavioral change. Setting dispatch > poll lets a single
    // dispatch carry multiple samples per sensor.
    uint64_t dispatchIntervalMs = 1000;
    uint64_t manifestIntervalMs = 5000;
    LogLevel logLevel = LogLevel::Info;
    std::optional<std::string> configPath;
    bool printManifest = false;
    // When true, dispatch sends one Snapshot with the latest value per sensor
    // instead of time-series InstanceReadings.
    bool useSnapshot = false;
};

enum class ParseOutcome
{
    Run,           // proceed with normal startup
    HelpRequested, // --help / --version was handled, exit 0
    Error          // a parse or validation error was raised, exit 1
};

struct ParseResult
{
    ParseOutcome outcome = ParseOutcome::Run;
    Config config;
};

// Parses CLI args, then optionally an INI file pointed to by --config (or the default
// path ./nstoscope.conf if it exists). Help text and version are written to `out`;
// errors are written to `err`. CLI options override INI values, which override defaults.
ParseResult ParseConfig(int argc, const char *const argv[], std::ostream &out, std::ostream &err);

// Test seam: parse a vector of arguments without touching the filesystem-default config path.
ParseResult ParseConfigForTest(const std::vector<std::string> &args, std::ostream &out, std::ostream &err, const std::optional<std::string> &iniText = std::nullopt);

} // namespace nstoscope
