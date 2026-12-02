// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#include "inputs/config_file.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <set>
#include <sstream>
#include <string_view>
#include <sys/stat.h>
#include <systemd/sd-bus.h>
#include <unistd.h>
#include "contract.hpp"
#include "outputs/log.hpp"

namespace nst::openbmc
{
// Upper bound for a configuration file. Twenty short keys never approach it;
// anything larger is not a configuration file and must not be read into memory.
constexpr off_t MAX_CONFIG_BYTES = 1 << 20;


static std::string trim(std::string_view s)
{
    const auto b = s.find_first_not_of(" \t\r");
    if(b == std::string_view::npos)
        return "";
    const auto e = s.find_last_not_of(" \t\r");
    return std::string(s.substr(b, e - b + 1));
}



static bool parse_unsigned(const std::string &value, uint64_t max, uint64_t &out)
{
    if(value.empty())
        return false;
    uint64_t result = 0;
    for(char c : value)
    {
        if(c < '0' || c > '9')
            return false;
        result = result * 10 + static_cast<uint64_t>(c - '0');
        if(result > max)
            return false;
    }
    out = result;
    return true;
}



static bool set_port(const std::string &key, const std::string &value, uint16_t &out, std::string &error)
{
    uint64_t v = 0;
    if(!parse_unsigned(value, std::numeric_limits<uint16_t>::max(), v) || v == 0)
    {
        error = key + ": expected a port between 1 and 65535";
        return false;
    }
    out = static_cast<uint16_t>(v);
    return true;
}


/** The contract entry for a key, or nullptr for a key the contract does not list. */
static const contract::ConfigKey *find_key(const std::string &key)
{
    for(const auto &k : contract::kConfigKeys)
        if(key == k.key)
            return &k;
    return nullptr;
}


/** The retired-key entry for a key of an earlier contract, or nullptr. */
static const contract::RetiredConfigKey *find_retired_key(const std::string &key)
{
    for(const auto &k : contract::kRetiredConfigKeys)
        if(key == k.key)
            return &k;
    return nullptr;
}


/** A key may be left empty exactly when its contract default is empty (the Truststore names, optional files, the SNI override). */
static bool may_be_empty(const contract::ConfigKey &key)
{
    return key.default_value[0] == '\0';
}


/** Read the whole regular file behind fd. Returns false with error on a short or failed read. */
static bool read_all(int fd, off_t size, const std::string &path, std::string &text, std::string &error)
{
    text.clear();
    text.reserve(static_cast<size_t>(size));
    std::string chunk(4096, '\0');
    for(;;)
    {
        const ssize_t n = ::read(fd, chunk.data(), chunk.size());
        if(n == 0)
            return true;
        if(n < 0)
        {
            if(errno == EINTR)
                continue;
            error = path + ": read failed: " + std::strerror(errno);
            return false;
        }
        text.append(chunk.data(), static_cast<size_t>(n));
        if(text.size() > static_cast<size_t>(MAX_CONFIG_BYTES))
        {
            error = path + ": larger than " + std::to_string(MAX_CONFIG_BYTES) + " bytes";
            return false;
        }
    }
}


bool parse_config_text(const std::string &text, Config &config, std::string &error)
{
    std::istringstream in(text);
    std::string line;
    std::set<std::string, std::less<>> seen;
    int line_no = 0;
    // Every error names the line: "line N: <what>".
    const auto fail = [&](const std::string &what)
    {
        error = "line " + std::to_string(line_no) + ": " + what;
        return false;
    };
    while(std::getline(in, line))
    {
        ++line_no;
        const auto hash = line.find('#');
        if(hash != std::string::npos)
            line.erase(hash);
        line = trim(line);
        if(line.empty())
            continue;
        const auto eq = line.find('=');
        if(eq == std::string::npos)
            return fail("expected key=value");
        const std::string key = trim(std::string_view(line).substr(0, eq));
        const std::string value = trim(std::string_view(line).substr(eq + 1));
        const contract::ConfigKey *known = find_key(key);
        if(!known)
        {
            // A key of an earlier contract (dbus_interface, retired with Gateway1 in 2.0) is still in installed
            // files: accepted and ignored with one warning, so the upgrade does not leave the daemon restarting on
            // a file that worked before. Any other unknown key is an error.
            const contract::RetiredConfigKey *retired = find_retired_key(key);
            if(!retired)
                return fail("unknown key '" + key + "'");
            if(!seen.insert(key).second)
                return fail("duplicate key '" + key + "'");
            config.retired_keys_seen.push_back(key);
            log(LogLevel::Warning, "config: key '" + key + "' is retired since contract " + retired->retired_in + " and ignored; remove the line");
            continue;
        }
        // A key given twice is a mistake, not a precedence rule: the file is
        // rejected instead of silently taking the last value.
        if(!seen.insert(key).second)
            return fail("duplicate key '" + key + "'");
        if(value.empty() && !may_be_empty(*known))
            return fail("'" + key + "' has no value");

        if(key == contract::cfg::bus)
        {
            if(value != "system" && value != "session")
                return fail("bus: expected system or session");
            config.bus = value;
        }
        else if(key == contract::cfg::settings_busname)
            config.settings_busname = value;
        else if(key == contract::cfg::settings_path)
        {
            // The channel paths are built from it: an invalid root ("/a/b/", "a") would give paths GetAll can never
            // be sent to, and the daemon would retry for good; say which key at load.
            if(sd_bus_object_path_is_valid(value.c_str()) <= 0)
                return fail("settings_path: '" + value + "' is not a valid D-Bus object path");
            config.settings_path = value;
        }
        else if(key == contract::cfg::settings_interface)
            config.settings_interface = value;
        else if(key == contract::cfg::truststore_busname)
        {
            // An invalid name only shows later as a refused match rule; say which key at load.
            if(!value.empty() && sd_bus_service_name_is_valid(value.c_str()) <= 0)
                return fail("truststore_busname: '" + value + "' is not a valid D-Bus bus name");
            config.truststore_busname = value;
        }
        else if(key == contract::cfg::truststore_path)
        {
            if(!value.empty() && sd_bus_object_path_is_valid(value.c_str()) <= 0)
                return fail("truststore_path: '" + value + "' is not a valid D-Bus object path");
            config.truststore_path = value;
        }
        else if(key == contract::cfg::bundle_dir)
            config.bundle_dir = value;
        else if(key == contract::cfg::dbus_busname)
            config.dbus_busname = value;
        else if(key == contract::cfg::dbus_path)
            config.dbus_path = value;
        else if(key == contract::cfg::udp_bind)
            config.udp_bind = value;
        else if(key == contract::cfg::udp_port)
        {
            if(!set_port(key, value, config.udp_port, error))
                return fail(error);
        }
        else if(key == contract::cfg::udp_rcvbuf)
        {
            uint64_t v = 0;
            if(!parse_unsigned(value, std::numeric_limits<int>::max() / 2, v))
                return fail("udp_rcvbuf: expected a byte count up to INT_MAX/2");
            config.udp_rcvbuf = static_cast<uint32_t>(v);
        }
        else if(key == contract::cfg::quic_server_name)
            config.quic_server_name = value;
        else if(key == contract::cfg::client_cert_file)
            config.client_cert_file = value;
        else if(key == contract::cfg::client_key_file)
            config.client_key_file = value;
        else if(key == contract::cfg::log_level)
            config.log_level = value;
        else
            return fail("key '" + key + "' is in the contract but not handled by the parser"); // unreachable once every generated key has a branch
    }
    return true;
}


bool load_config_file(const std::string &path, Config &config, std::string &error)
{
    // The directory entry itself, without following a symlink: only a missing
    // entry means "no file, defaults apply". A dangling symlink is present and
    // broken, so it is an error like every other unusable file.
    struct stat entry = {};
    if(::lstat(path.c_str(), &entry) < 0)
    {
        if(errno == ENOENT)
            return true;                            // absent file: defaults apply
        error = path + ": " + std::strerror(errno); // ENOTDIR (a parent is a file), ELOOP, EACCES on a parent, ...
        return false;
    }
    // Open without blocking, then judge the file we actually opened: a FIFO
    // without a writer would block a plain open, and a device would feed the
    // read loop forever. fstat on the descriptor cannot be raced by a path swap.
    const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC); // NOSONAR the type is checked on the descriptor below
    if(fd < 0)
    {
        error = path + (errno == ENOENT ? ": dangling symlink" : std::string(": present but not readable: ") + std::strerror(errno));
        return false;
    }
    struct stat st = {};
    const bool opened = ::fstat(fd, &st) == 0;
    if(!opened || !S_ISREG(st.st_mode))
    {
        ::close(fd);
        error = path + ": not a regular file";
        return false;
    }
    if(st.st_size > MAX_CONFIG_BYTES)
    {
        ::close(fd);
        error = path + ": larger than " + std::to_string(MAX_CONFIG_BYTES) + " bytes";
        return false;
    }
    std::string text;
    const bool read_ok = read_all(fd, st.st_size, path, text, error);
    ::close(fd);
    if(!read_ok)
        return false;
    return parse_config_text(text, config, error);
}
}
