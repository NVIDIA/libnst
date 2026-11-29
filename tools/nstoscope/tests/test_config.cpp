// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include "Config.h"
#include "Logging.h"

using nstoscope::Config;
using nstoscope::LogLevel;
using nstoscope::ParseConfig;
using nstoscope::ParseConfigForTest;
using nstoscope::ParseLogLevel;
using nstoscope::ParseOutcome;

namespace
{

nstoscope::ParseResult Parse(const std::vector<std::string> &args, std::ostringstream &out, std::ostringstream &err, std::optional<std::string> ini = std::nullopt)
{
    return ParseConfigForTest(args, out, err, ini);
}

} // namespace

TEST_CASE("Config defaults match documented values", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({}, out, err);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.endpoint == "udp://127.0.0.1:9091");
    CHECK(result.config.pollIntervalMs == 1000);
    // Without an explicit dispatch override, it mirrors the poll cadence so
    // existing configs see no behavior change.
    CHECK(result.config.dispatchIntervalMs == 1000);
    CHECK(result.config.manifestIntervalMs == 5000);
    CHECK(result.config.logLevel == LogLevel::Info);
    CHECK(result.config.printManifest == false);
    CHECK(result.config.useSnapshot == false);
}

TEST_CASE("INI alone overrides defaults", "[config]")
{
    std::ostringstream out, err;
    const std::string ini = R"(
endpoint = udp://192.0.2.10:9000
poll-interval-ms = 250
manifest-interval-ms = 60000
log-level = warn
)";
    auto result = Parse({}, out, err, ini);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.endpoint == "udp://192.0.2.10:9000");
    CHECK(result.config.pollIntervalMs == 250);
    CHECK(result.config.manifestIntervalMs == 60000);
    CHECK(result.config.logLevel == LogLevel::Warn);
}

TEST_CASE("CLI overrides INI", "[config]")
{
    std::ostringstream out, err;
    const std::string ini = R"(
endpoint = udp://192.0.2.10:9000
poll-interval-ms = 250
)";
    auto result = Parse({ "--endpoint=udp://1.2.3.4:5050", "--poll-interval-ms=2500" }, out, err, ini);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.endpoint == "udp://1.2.3.4:5050");
    CHECK(result.config.pollIntervalMs == 2500);
    // Untouched INI values still apply.
    CHECK(result.config.manifestIntervalMs == 5000);
}

TEST_CASE("Invalid CLI yields ParseOutcome::Error", "[config]")
{
    SECTION("zero poll interval")
    {
        std::ostringstream out, err;
        auto result = Parse({ "--poll-interval-ms=0" }, out, err);
        CHECK(result.outcome == ParseOutcome::Error);
        CHECK_FALSE(err.str().empty());
    }
    SECTION("malformed endpoint")
    {
        std::ostringstream out, err;
        auto result = Parse({ "--endpoint=not-a-url" }, out, err);
        CHECK(result.outcome == ParseOutcome::Error);
    }
    SECTION("unknown option")
    {
        std::ostringstream out, err;
        auto result = Parse({ "--definitely-not-a-real-flag" }, out, err);
        CHECK(result.outcome == ParseOutcome::Error);
    }
}

TEST_CASE("Config accepts UDP and TCP endpoints", "[config]")
{
    // Exercise both config sources with only the supported transport schemes.
    const std::string endpoint = GENERATE("udp://127.0.0.1:9091", "tcp://127.0.0.1:9091");
    const bool useIni = GENERATE(false, true);
    std::ostringstream out, err;
    auto result = useIni ? Parse({}, out, err, "endpoint = " + endpoint + "\n") : Parse({ "--endpoint=" + endpoint }, out, err);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.endpoint == endpoint);
    CHECK(err.str().empty());
}

TEST_CASE("Config rejects unsupported endpoint transports", "[config]")
{
    // Reject other transports and incomplete or misleading scheme prefixes.
    const std::string endpoint = GENERATE("", "grpc://127.0.0.1:9091", "mqtt://127.0.0.1:9091", "quic://127.0.0.1:9091", "http://127.0.0.1:9091", "udp:/127.0.0.1:9091", "tcp:/127.0.0.1:9091",
        "udps://127.0.0.1:9091", "tcps://127.0.0.1:9091");
    const bool useIni = GENERATE(false, true);
    std::ostringstream out, err;
    auto result = useIni ? Parse({}, out, err, "endpoint = " + endpoint + "\n") : Parse({ "--endpoint=" + endpoint }, out, err);
    CHECK(result.outcome == ParseOutcome::Error);
    CHECK_FALSE(err.str().empty());
}

TEST_CASE("help flag exits with HelpRequested", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--help" }, out, err);
    CHECK(result.outcome == ParseOutcome::HelpRequested);
    CHECK_FALSE(out.str().empty());
}

TEST_CASE("print-manifest CLI flag is recognized", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--print-manifest" }, out, err);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.printManifest == true);
}

TEST_CASE("snapshot CLI flag is recognized", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--snapshot" }, out, err);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.useSnapshot == true);
}

TEST_CASE("ParseLogLevel accepts case-insensitive values", "[logging]")
{
    CHECK(ParseLogLevel("debug") == LogLevel::Debug);
    CHECK(ParseLogLevel("INFO") == LogLevel::Info);
    CHECK(ParseLogLevel("Warn") == LogLevel::Warn);
    CHECK(ParseLogLevel("warning") == LogLevel::Warn);
    CHECK(ParseLogLevel("ERROR") == LogLevel::Error);
    CHECK(ParseLogLevel("err") == LogLevel::Error);
    CHECK_FALSE(ParseLogLevel("trace").has_value());
    CHECK_FALSE(ParseLogLevel("").has_value());
}

TEST_CASE("Config rejects unknown log-level", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--log-level=trace" }, out, err);
    CHECK(result.outcome == ParseOutcome::Error);
}

TEST_CASE("version flag prints version and exits with HelpRequested", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--version" }, out, err);
    CHECK(result.outcome == ParseOutcome::HelpRequested);
    CHECK(out.str().find("nstoscope") != std::string::npos);
}

TEST_CASE("Short option aliases work", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "-e", "udp://9.9.9.9:9", "-p", "777", "-m", "8888", "-l", "warn" }, out, err);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.endpoint == "udp://9.9.9.9:9");
    CHECK(result.config.pollIntervalMs == 777);
    CHECK(result.config.manifestIntervalMs == 8888);
    CHECK(result.config.logLevel == LogLevel::Warn);
}

TEST_CASE("manifest-interval-ms must be non-zero", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--manifest-interval-ms=0" }, out, err);
    CHECK(result.outcome == ParseOutcome::Error);
    CHECK_FALSE(err.str().empty());
}

TEST_CASE("dispatch-interval-ms defaults to poll-interval-ms when unset", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--poll-interval-ms=50" }, out, err);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.pollIntervalMs == 50);
    CHECK(result.config.dispatchIntervalMs == 50);
}

TEST_CASE("dispatch-interval-ms can be set independently of poll-interval-ms", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--poll-interval-ms=50", "--dispatch-interval-ms=1000" }, out, err);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.pollIntervalMs == 50);
    CHECK(result.config.dispatchIntervalMs == 1000);
}

TEST_CASE("dispatch-interval-ms can be set via INI", "[config]")
{
    std::ostringstream out, err;
    const std::string ini = R"(
poll-interval-ms = 50
dispatch-interval-ms = 1000
manifest-interval-ms = 10000
)";
    auto result = Parse({}, out, err, ini);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.pollIntervalMs == 50);
    CHECK(result.config.dispatchIntervalMs == 1000);
    CHECK(result.config.manifestIntervalMs == 10000);
}

TEST_CASE("dispatch-interval-ms must be non-zero", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--dispatch-interval-ms=0" }, out, err);
    CHECK(result.outcome == ParseOutcome::Error);
    CHECK_FALSE(err.str().empty());
}

TEST_CASE("Short -d alias drives dispatch-interval-ms", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "-p", "25", "-d", "500" }, out, err);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.pollIntervalMs == 25);
    CHECK(result.config.dispatchIntervalMs == 500);
}

TEST_CASE("Endpoint without scheme is rejected", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--endpoint=127.0.0.1:9091" }, out, err);
    CHECK(result.outcome == ParseOutcome::Error);
}

TEST_CASE("INI with comments and blank lines parses cleanly", "[config]")
{
    std::ostringstream out, err;
    const std::string ini = R"(
# top-of-file comment
endpoint = udp://192.0.2.10:9000

# poll cadence
poll-interval-ms = 333
log-level = error
)";
    auto result = Parse({}, out, err, ini);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.endpoint == "udp://192.0.2.10:9000");
    CHECK(result.config.pollIntervalMs == 333);
    CHECK(result.config.logLevel == LogLevel::Error);
}

TEST_CASE("Pointing config flag at a missing file is an error", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--config=/does/not/exist/nstoscope.conf" }, out, err);
    CHECK(result.outcome == ParseOutcome::Error);
    CHECK_FALSE(err.str().empty());
}

TEST_CASE("config flag reads an INI file from disk", "[config]")
{
    namespace fs = std::filesystem;
    auto path = fs::temp_directory_path() / "nstoscope-cfg-test.ini";
    {
        std::ofstream f(path);
        REQUIRE(f.good());
        f << "endpoint = udp://192.0.2.20:7000\n"
          << "poll-interval-ms = 444\n"
          << "manifest-interval-ms = 22000\n"
          << "log-level = debug\n";
    }

    std::ostringstream out, err;
    auto result = Parse({ "--config=" + path.string() }, out, err);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.endpoint == "udp://192.0.2.20:7000");
    CHECK(result.config.pollIntervalMs == 444);
    CHECK(result.config.manifestIntervalMs == 22000);
    CHECK(result.config.logLevel == LogLevel::Debug);
    REQUIRE(result.config.configPath.has_value());
    CHECK(*result.config.configPath == path.string());

    fs::remove(path);
}

TEST_CASE("ParseConfig argv overload covers the production entry point", "[config]")
{
    // ParseConfig is what main.cpp calls; ParseConfigForTest skips a few branches
    // (argv slicing, default-config file probing) so we drive ParseConfig directly here.
    std::ostringstream out, err;
    const char *argv[] = { "nstoscope", "--endpoint=udp://203.0.113.5:5050", "--poll-interval-ms=1500" };

    auto result = ParseConfig(static_cast<int>(std::size(argv)), argv, out, err);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.endpoint == "udp://203.0.113.5:5050");
    CHECK(result.config.pollIntervalMs == 1500);
}

TEST_CASE("ParseConfig with no arguments still produces defaults", "[config]")
{
    std::ostringstream out, err;
    const char *argv[] = { "nstoscope" };
    auto result = ParseConfig(1, argv, out, err);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.endpoint == "udp://127.0.0.1:9091");
}

TEST_CASE("ParseConfig loads ./nstoscope.conf when present in cwd", "[config]")
{
    namespace fs = std::filesystem;
    const auto original = fs::current_path();
    const auto temp = fs::temp_directory_path() / "nstoscope-default-conf-test";
    fs::create_directories(temp);
    const auto guard = [&]()
    {
        fs::current_path(original);
        fs::remove(temp / "nstoscope.conf");
        fs::remove(temp);
    };

    fs::current_path(temp);
    {
        std::ofstream conf(temp / "nstoscope.conf");
        REQUIRE(conf.good());
        conf << "endpoint = udp://192.0.2.1:7777\n"
             << "poll-interval-ms = 432\n";
    }

    std::ostringstream out, err;
    const char *argv[] = { "nstoscope" };
    auto result = ParseConfig(1, argv, out, err);
    guard();

    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.endpoint == "udp://192.0.2.1:7777");
    CHECK(result.config.pollIntervalMs == 432);
    REQUIRE(result.config.configPath.has_value());
    CHECK(*result.config.configPath == "./nstoscope.conf");
}

TEST_CASE("Long option accepts a space-separated value", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--poll-interval-ms", "50" }, out, err);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.pollIntervalMs == 50);
}

TEST_CASE("Short option accepts an attached value", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "-p50" }, out, err);
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.pollIntervalMs == 50);
}

TEST_CASE("Option missing its value is an error", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--endpoint" }, out, err);
    CHECK(result.outcome == ParseOutcome::Error);
    CHECK_FALSE(err.str().empty());
}

TEST_CASE("Positional argument is rejected", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "unexpected" }, out, err);
    CHECK(result.outcome == ParseOutcome::Error);
    CHECK_FALSE(err.str().empty());
}

TEST_CASE("Duplicate CLI option is rejected", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--endpoint=udp://1.1.1.1:1", "--endpoint=udp://2.2.2.2:2" }, out, err);
    CHECK(result.outcome == ParseOutcome::Error);
    CHECK_FALSE(err.str().empty());
}

TEST_CASE("Non-numeric interval is rejected", "[config]")
{
    const std::string value = GENERATE("abc", "-1", "99999999999999999999999", "12ms");
    std::ostringstream out, err;
    auto result = Parse({ "--poll-interval-ms=" + value }, out, err);
    CHECK(result.outcome == ParseOutcome::Error);
    CHECK_FALSE(err.str().empty());
}

TEST_CASE("Switch given a value on the CLI is rejected", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({ "--snapshot=1" }, out, err);
    CHECK(result.outcome == ParseOutcome::Error);
    CHECK_FALSE(err.str().empty());
}

TEST_CASE("INI unknown key is rejected", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({}, out, err, "not-a-real-key = 1\n");
    CHECK(result.outcome == ParseOutcome::Error);
    CHECK_FALSE(err.str().empty());
}

TEST_CASE("INI CLI-only key is rejected", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({}, out, err, "help = true\n");
    CHECK(result.outcome == ParseOutcome::Error);
}

TEST_CASE("INI line without '=' is rejected", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({}, out, err, "garbage line\n");
    CHECK(result.outcome == ParseOutcome::Error);
    CHECK_FALSE(err.str().empty());
}

TEST_CASE("INI section header is rejected", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({}, out, err, "[main]\nendpoint = udp://127.0.0.1:9091\n");
    CHECK(result.outcome == ParseOutcome::Error);
}

TEST_CASE("INI switch accepts a boolean value", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({}, out, err, "snapshot = true\n");
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.useSnapshot == true);
}

TEST_CASE("INI switch accepts the boost yes/no/on/off spellings", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({}, out, err, "snapshot = Yes\nprint-manifest = off\n");
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.useSnapshot == true);
    CHECK(result.config.printManifest == false);

    result = Parse({}, out, err, "snapshot = no\nprint-manifest = ON\n");
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.useSnapshot == false);
    CHECK(result.config.printManifest == true);
}

TEST_CASE("INI value keeps a trailing comment out", "[config]")
{
    std::ostringstream out, err;
    auto result = Parse({}, out, err, "poll-interval-ms = 333 # inline comment\n");
    REQUIRE(result.outcome == ParseOutcome::Run);
    CHECK(result.config.pollIntervalMs == 333);
}
