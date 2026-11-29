// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "Config.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <istream>
#include <map>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace nstoscope
{

namespace
{

constexpr const char *kDefaultConfigPath = "./nstoscope.conf";

// One row per option. BuildDescription's job is now split between this table
// (used by both parsers and --help) and ApplyValues (typed defaults).
struct OptionSpec
{
    const char *name;        // long name
    char shortName;          // '\0' when there is no short alias
    bool takesValue;         // false for the boolean switches
    bool cliOnly;            // not accepted inside the INI file
    const char *defaultText; // shown by --help; nullptr when there is none
    const char *help;
};

const std::array<OptionSpec, 10> &Options()
{
    // Trailing // on each row pins one option per line through clang-format.
    static const std::array<OptionSpec, 10> options = {
        {
         { "help", 'h', false, true, nullptr, "Show this help message and exit." },                                                                                 //
            { "version", 'V', false, true, nullptr, "Print version and exit." },                                                                                       //
            { "config", 'c', true, true, nullptr, "Path to INI-style configuration file. Defaults to ./nstoscope.conf if present." },                                  //
            { "endpoint", 'e', true, false, "udp://127.0.0.1:9091", "libnst endpoint URL. Supports udp:// and tcp:// only." },                                         //
            { "poll-interval-ms", 'p', true, false, "1000", "How often to sample NVML and buffer readings (milliseconds)." },                                          //
            { "dispatch-interval-ms", 'd', true, false, nullptr,                                                                                                       //
                "How often to flush buffered readings as a time series (milliseconds). Defaults to poll-interval-ms when unset." },                                    //
            { "manifest-interval-ms", 'm', true, false, "5000", "How often libnst resends the sensor manifest (milliseconds)." },                                      //
            { "log-level", 'l', true, false, "info", "Logging threshold: debug, info, warn, error." },                                                                 //
            { "print-manifest", '\0', false, false, nullptr, "Enumerate GPUs, print the discovered sensor manifest to stdout, and exit without sending." },            //
            { "snapshot", '\0', false, false, nullptr, "Publish each dispatch as a single Snapshot (one value per sensor) instead of time-series InstanceReadings." }, //
        }
    };
    return options;
}

const OptionSpec *FindLong(const std::string &name)
{
    for(const auto &opt : Options())
    {
        if(name == opt.name)
        {
            return &opt;
        }
    }
    return nullptr;
}

const OptionSpec *FindShort(char shortName)
{
    for(const auto &opt : Options())
    {
        if(opt.shortName != '\0' && opt.shortName == shortName)
        {
            return &opt;
        }
    }
    return nullptr;
}

std::string UsageText()
{
    std::ostringstream os;
    os << "nstoscope options:\n";
    for(const auto &opt : Options())
    {
        std::string left;
        if(opt.shortName != '\0')
        {
            left = std::string("-") + opt.shortName + " [ --" + opt.name + " ]";
        }
        else
        {
            left = std::string("   --") + opt.name;
        }
        if(opt.takesValue)
        {
            left += " arg";
            if(opt.defaultText != nullptr)
            {
                left += std::string(" (=") + opt.defaultText + ")";
            }
        }
        os << "  " << left << "\n      " << opt.help << '\n';
    }
    return os.str();
}

using ValueMap = std::map<std::string, std::string>;

void SetValue(ValueMap &values, const std::string &name, const std::string &value)
{
    if(!values.emplace(name, value).second)
    {
        throw std::invalid_argument("option '--" + name + "' specified more than once");
    }
}

std::string Trim(const std::string &text)
{
    const char *whitespace = " \t\r\n\f\v";
    const auto begin = text.find_first_not_of(whitespace);
    if(begin == std::string::npos)
    {
        return "";
    }
    const auto end = text.find_last_not_of(whitespace);
    return text.substr(begin, end - begin + 1);
}

std::string StripComment(const std::string &line)
{
    const auto hash = line.find('#');
    if(hash == std::string::npos)
    {
        return line;
    }
    return line.substr(0, hash);
}

ValueMap ParseCli(const std::vector<std::string> &args)
{
    ValueMap values;
    for(size_t i = 0; i < args.size(); ++i)
    {
        const std::string &arg = args[i];
        if(arg.rfind("--", 0) == 0)
        {
            std::string body = arg.substr(2);
            std::string name = body;
            std::optional<std::string> inlineValue;
            const auto eq = body.find('=');
            if(eq != std::string::npos)
            {
                name = body.substr(0, eq);
                inlineValue = body.substr(eq + 1);
            }
            const OptionSpec *spec = FindLong(name);
            if(spec == nullptr)
            {
                throw std::invalid_argument("unknown option: --" + name);
            }
            if(!spec->takesValue)
            {
                if(inlineValue)
                {
                    throw std::invalid_argument("option '--" + name + "' does not take a value");
                }
                SetValue(values, spec->name, "true");
                continue;
            }
            if(inlineValue)
            {
                SetValue(values, spec->name, *inlineValue);
                continue;
            }
            if(i + 1 >= args.size())
            {
                throw std::invalid_argument("option '--" + name + "' requires a value");
            }
            SetValue(values, spec->name, args[++i]);
        }
        else if(arg.size() >= 2 && arg[0] == '-')
        {
            const char shortName = arg[1];
            const OptionSpec *spec = FindShort(shortName);
            if(spec == nullptr)
            {
                throw std::invalid_argument(std::string("unknown option: -") + shortName);
            }
            if(!spec->takesValue)
            {
                if(arg.size() > 2)
                {
                    throw std::invalid_argument(std::string("option '-") + shortName + "' does not take a value");
                }
                SetValue(values, spec->name, "true");
                continue;
            }
            if(arg.size() > 2)
            {
                SetValue(values, spec->name, arg.substr(2));
                continue;
            }
            if(i + 1 >= args.size())
            {
                throw std::invalid_argument(std::string("option '-") + shortName + "' requires a value");
            }
            SetValue(values, spec->name, args[++i]);
        }
        else
        {
            throw std::invalid_argument("unexpected argument: " + arg);
        }
    }
    return values;
}

ValueMap ParseIni(const std::string &text)
{
    ValueMap values;
    std::istringstream stream(text);
    std::string line;
    while(std::getline(stream, line))
    {
        const std::string trimmed = Trim(StripComment(line));
        if(trimmed.empty())
        {
            continue;
        }
        if(trimmed.front() == '[')
        {
            throw std::invalid_argument("config sections are not supported: " + trimmed);
        }
        const auto eq = trimmed.find('=');
        if(eq == std::string::npos)
        {
            throw std::invalid_argument("config line is not 'key = value': " + trimmed);
        }
        const std::string key = Trim(trimmed.substr(0, eq));
        const std::string value = Trim(trimmed.substr(eq + 1));
        const OptionSpec *spec = FindLong(key);
        if(spec == nullptr || spec->cliOnly)
        {
            throw std::invalid_argument("unknown config key: " + key);
        }
        SetValue(values, spec->name, value);
    }
    return values;
}

uint64_t ParseUint(const std::string &name, const std::string &text)
{
    uint64_t out = 0;
    const char *begin = text.data();
    const char *end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, out);
    if(ec != std::errc() || ptr != end || text.empty())
    {
        throw std::invalid_argument("invalid value for '--" + name + "': " + text);
    }
    return out;
}

bool ParseBool(const std::string &name, const std::string &text)
{
    std::string lower = text;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
    if(lower == "true" || lower == "1" || lower == "yes" || lower == "on")
    {
        return true;
    }
    if(lower == "false" || lower == "0" || lower == "no" || lower == "off")
    {
        return false;
    }
    throw std::invalid_argument("invalid boolean for '--" + name + "': " + text);
}

std::string GetString(const ValueMap &values, const std::string &name, const std::string &fallback)
{
    const auto it = values.find(name);
    return it != values.end() ? it->second : fallback;
}

uint64_t GetUint(const ValueMap &values, const std::string &name, uint64_t fallback)
{
    const auto it = values.find(name);
    return it != values.end() ? ParseUint(name, it->second) : fallback;
}

bool GetBool(const ValueMap &values, const std::string &name)
{
    const auto it = values.find(name);
    return it != values.end() ? ParseBool(name, it->second) : false;
}

void ApplyValues(const ValueMap &values, Config &cfg)
{
    if(const auto it = values.find("config"); it != values.end())
    {
        cfg.configPath = it->second;
    }
    cfg.endpoint = GetString(values, "endpoint", "udp://127.0.0.1:9091");
    cfg.pollIntervalMs = GetUint(values, "poll-interval-ms", 1000);
    // dispatch-interval-ms has no default: when the user (or INI) omits it, we
    // mirror poll-interval-ms so legacy configs keep their old behavior.
    if(const auto it = values.find("dispatch-interval-ms"); it != values.end())
    {
        cfg.dispatchIntervalMs = ParseUint("dispatch-interval-ms", it->second);
    }
    else
    {
        cfg.dispatchIntervalMs = cfg.pollIntervalMs;
    }
    cfg.manifestIntervalMs = GetUint(values, "manifest-interval-ms", 5000);

    const std::string levelStr = GetString(values, "log-level", "info");
    const auto parsed = ParseLogLevel(levelStr);
    if(!parsed)
    {
        throw std::invalid_argument("invalid value for '--log-level': " + levelStr);
    }
    cfg.logLevel = *parsed;

    cfg.printManifest = GetBool(values, "print-manifest");
    cfg.useSnapshot = GetBool(values, "snapshot");
}

void ValidateConfig(const Config &cfg)
{
    if(cfg.pollIntervalMs == 0)
    {
        throw std::invalid_argument("invalid value for '--poll-interval-ms': must be non-zero");
    }
    if(cfg.dispatchIntervalMs == 0)
    {
        throw std::invalid_argument("invalid value for '--dispatch-interval-ms': must be non-zero");
    }
    if(cfg.manifestIntervalMs == 0)
    {
        throw std::invalid_argument("invalid value for '--manifest-interval-ms': must be non-zero");
    }
    // Accept only the UDP and TCP schemes supported by this publisher.
    if(cfg.endpoint.rfind("udp://", 0) != 0 && cfg.endpoint.rfind("tcp://", 0) != 0)
    {
        throw std::invalid_argument("invalid value for '--endpoint': " + cfg.endpoint);
    }
}

ParseResult RunParse(const std::vector<std::string> &args, std::ostream &out, std::ostream &err, bool searchDefaultConfig, const std::optional<std::string> &overrideIniText)
{
    ParseResult result;

    try
    {
        ValueMap values = ParseCli(args);

        if(values.count("help") > 0)
        {
            out << UsageText() << '\n';
            result.outcome = ParseOutcome::HelpRequested;
            return result;
        }
        if(values.count("version") > 0)
        {
            out << "nstoscope 0.1.0\n";
            result.outcome = ParseOutcome::HelpRequested;
            return result;
        }

        std::optional<std::string> iniPath;
        if(const auto it = values.find("config"); it != values.end())
        {
            iniPath = it->second;
        }
        else if(searchDefaultConfig && std::filesystem::exists(kDefaultConfigPath))
        {
            iniPath = kDefaultConfigPath;
        }

        std::optional<std::string> iniText;
        if(overrideIniText)
        {
            iniText = *overrideIniText;
        }
        else if(iniPath)
        {
            std::ifstream file(*iniPath);
            if(!file)
            {
                throw std::invalid_argument("could not open config file: " + *iniPath);
            }
            std::stringstream buffer;
            buffer << file.rdbuf();
            iniText = buffer.str();
        }

        if(iniText)
        {
            // CLI values win: emplace keeps whatever the command line already set.
            const ValueMap iniValues = ParseIni(*iniText);
            for(const auto &entry : iniValues)
            {
                values.emplace(entry.first, entry.second);
            }
        }

        ApplyValues(values, result.config);
        if(!result.config.configPath && iniPath)
        {
            result.config.configPath = *iniPath;
        }
        ValidateConfig(result.config);
    }
    catch(const std::exception &e)
    {
        err << "Failed to parse configuration: " << e.what() << '\n' << UsageText() << '\n';
        result.outcome = ParseOutcome::Error;
        return result;
    }

    return result;
}

} // namespace

ParseResult ParseConfig(int argc, const char *const argv[], std::ostream &out, std::ostream &err)
{
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc > 1 ? argc - 1 : 0));
    for(int i = 1; i < argc; ++i)
    {
        args.emplace_back(argv[i]);
    }
    return RunParse(args, out, err, /*searchDefaultConfig=*/true, std::nullopt);
}

ParseResult ParseConfigForTest(const std::vector<std::string> &args, std::ostream &out, std::ostream &err, const std::optional<std::string> &iniText)
{
    return RunParse(args, out, err, /*searchDefaultConfig=*/false, iniText);
}

} // namespace nstoscope
