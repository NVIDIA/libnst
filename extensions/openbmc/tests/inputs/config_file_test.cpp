// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
// Inputs layer: the configuration file against the contract's config table.
#include <catch2/catch_test_macros.hpp>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include "contract.hpp"
#include "inputs/config_file.hpp"

using namespace nst::openbmc;

TEST_CASE("config defaults equal the contract", "[inputs][config]")
{
    Config c;
    CHECK(c.bus == "system");
    CHECK(c.settings_busname == contract::kSettingsDefaultBusname);
    CHECK(c.settings_path == contract::kSettingsDefaultPath);
    CHECK(c.settings_interface == contract::kSettingsInterface);
    CHECK(c.truststore_busname == contract::kTruststoreDefaultBusname);
    CHECK(c.truststore_path == contract::kTruststoreDefaultPath);
    CHECK(c.truststore_busname.empty()); // no default store: the platform names it
    CHECK(c.truststore_path.empty());
    CHECK(c.dbus_busname == contract::kDbusNamespace);
    CHECK(c.dbus_path == contract::kDbusDefaultPath);
    CHECK(c.udp_bind == "0.0.0.0");
    CHECK(c.udp_port == 10001);
    CHECK(c.udp_rcvbuf == 0);
    CHECK(c.bundle_dir == "/run/nst");
    CHECK(c.log_level == "info");
    CHECK(c.quic_server_name.empty());
}


TEST_CASE("every contract config key is accepted by the parser", "[inputs][config]")
{
    // A file that sets every key the contract lists must parse. Values are
    // chosen to be valid for each key's type.
    std::string text;
    text += std::string(contract::cfg::bus) + "=session\n";
    text += std::string(contract::cfg::settings_busname) + "=a.b\n";
    text += std::string(contract::cfg::settings_path) + "=/a/b\n";
    text += std::string(contract::cfg::settings_interface) + "=a.b.C\n";
    text += std::string(contract::cfg::truststore_busname) + "=a.c\n";
    text += std::string(contract::cfg::truststore_path) + "=/a/c\n";
    text += std::string(contract::cfg::bundle_dir) + "=/tmp/x\n";
    text += std::string(contract::cfg::dbus_busname) + "=a.d\n";
    text += std::string(contract::cfg::dbus_path) + "=/a/d\n";
    text += std::string(contract::cfg::udp_bind) + "=127.0.0.1\n";
    text += std::string(contract::cfg::udp_port) + "=20001\n";
    text += std::string(contract::cfg::udp_rcvbuf) + "=4194304\n";
    text += std::string(contract::cfg::quic_server_name) + "=collector.example\n";
    text += std::string(contract::cfg::client_cert_file) + "=/etc/c.pem\n";
    text += std::string(contract::cfg::client_key_file) + "=/etc/k.pem\n";
    text += std::string(contract::cfg::log_level) + "=debug\n";
    Config c;
    std::string err;
    REQUIRE(parse_config_text(text, c, err));
    CHECK(c.bus == "session");
    CHECK(c.udp_port == 20001);
    CHECK(c.udp_rcvbuf == 4194304);
    CHECK(c.log_level == "debug");
}


TEST_CASE("settings_path must be a D-Bus object path", "[inputs][config]")
{
    // The channel paths are built from it: a trailing slash or a relative name would give paths GetAll can never be
    // sent to, and the daemon would retry for good. The root "/" is valid.
    Config c;
    std::string err;
    CHECK_FALSE(parse_config_text("settings_path=/a/b/\n", c, err));
    CHECK(err.find("settings_path") != std::string::npos);
    CHECK_FALSE(parse_config_text("settings_path=a/b\n", c, err));
    CHECK_FALSE(parse_config_text("settings_path=/a//b\n", c, err));
    REQUIRE(parse_config_text("settings_path=/\n", c, err));
    CHECK(c.settings_path == "/");
}


TEST_CASE("load_config_file: absent is defaults; directory, unreadable, dangling symlink and FIFO are errors", "[inputs][config]")
{
    Config c;
    std::string err;
    // A private 0700 directory under the test's own build tree (not a shared
    // /tmp), so no other user can pre-create or swap the files the test reads.
    std::string templ = (std::filesystem::current_path() / "nst-ext-cfg-XXXXXX").string();
    REQUIRE(::mkdtemp(templ.data()) != nullptr);                                // NOSONAR private directory under the build tree, mode 0700
    const std::filesystem::path tmp(templ);
    CHECK(load_config_file((tmp / "absent.conf").string(), c, err));            // absent: defaults, no error
    CHECK(err.empty());
    CHECK(load_config_file((tmp / "absent" / "deeper.conf").string(), c, err)); // absent parent directory: still "no file"
    {
        // A parent that is a regular file (ENOTDIR) is a broken path, not an absent file.
        std::ofstream(tmp / "notadir") << "x\n";
        CHECK_FALSE(load_config_file((tmp / "notadir" / "gateway.conf").string(), c, err));
        CHECK_FALSE(err.empty());
    }
    CHECK_FALSE(load_config_file(tmp.string(), c, err)); // a directory is not a regular file
    CHECK(err.find("not a regular file") != std::string::npos);
    {
        std::ofstream(tmp / "ok.conf") << "udp_port = 20001\n";
        Config d;
        REQUIRE(load_config_file((tmp / "ok.conf").string(), d, err));
        CHECK(d.udp_port == 20001);
    }
    {
        // A symlink whose target is missing is a present, broken configuration,
        // not an absent one: the daemon must not start with defaults.
        std::filesystem::create_symlink(tmp / "gone.conf", tmp / "dangling.conf");
        CHECK_FALSE(load_config_file((tmp / "dangling.conf").string(), c, err));
        CHECK(err.find("dangling symlink") != std::string::npos);
        // The same symlink becomes valid once the target exists.
        std::ofstream(tmp / "gone.conf") << "udp_port = 20002\n";
        Config d;
        REQUIRE(load_config_file((tmp / "dangling.conf").string(), d, err));
        CHECK(d.udp_port == 20002);
    }
    {
        // A FIFO with no writer: a blocking open would hang the daemon before
        // READY; the loader must return an error without a writer ever appearing.
        const auto fifo = tmp / "pipe.conf";
        REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
        CHECK_FALSE(load_config_file(fifo.string(), c, err));
        CHECK(err.find("not a regular file") != std::string::npos);
    }
    {
        // A regular file the process may not read is an error, not defaults.
        // root reads every file, so the permission case is only provable unprivileged.
        const auto locked = tmp / "locked.conf";
        std::ofstream(locked) << "udp_port = 20003\n";
        REQUIRE(::chmod(locked.c_str(), 0) == 0);
        if(::geteuid() != 0)
        {
            Config d;
            CHECK_FALSE(load_config_file(locked.string(), d, err));
            CHECK(err.find("not readable") != std::string::npos);
            CHECK(d.udp_port == 10001); // nothing was applied
        }
        else
            WARN("running as root: the permission-denied case cannot be exercised");
        ::chmod(locked.c_str(), 0600);
    }
    std::filesystem::remove_all(tmp);
}


TEST_CASE("parser accepts comments, blanks and whitespace", "[inputs][config]")
{
    Config c;
    std::string err;
    REQUIRE(parse_config_text("# comment\n\n  udp_port = 20001  # trailing\n\tudp_bind=127.0.0.1\n", c, err));
    CHECK(c.udp_port == 20001);
    CHECK(c.udp_bind == "127.0.0.1");
}


TEST_CASE("parser rejects bad values and names the key", "[inputs][config]")
{
    Config c;
    std::string err;
    CHECK_FALSE(parse_config_text("udp_port=0\n", c, err));
    CHECK(err.find("udp_port") != std::string::npos);
    CHECK(err.rfind("line 1: ", 0) == 0); // every error carries the line prefix
    CHECK_FALSE(parse_config_text("udp_port=70000\n", c, err));
    CHECK(err.find("udp_port") != std::string::npos);
    CHECK_FALSE(parse_config_text("\nudp_rcvbuf=abc\n", c, err));
    CHECK(err.rfind("line 2: udp_rcvbuf", 0) == 0);
    CHECK_FALSE(parse_config_text("bus=net\n", c, err));
    CHECK(err.rfind("line 1: bus", 0) == 0);
    // quic_mode is gone with the datagram egress (D5-23): an unknown key like any other
    CHECK_FALSE(parse_config_text("quic_mode=stream\n", c, err));
    CHECK(err.find("unknown key 'quic_mode'") != std::string::npos);
    // dbus_interface left with Gateway1 (contract 2.0) but is still in installed files: accepted, ignored, warned about
    Config upgraded;
    REQUIRE(parse_config_text("dbus_interface=xyz.openbmc_project.Telemetry.NstGateway.Gateway1\nudp_port=20001\n", upgraded, err));
    CHECK(upgraded.udp_port == 20001);
    REQUIRE(upgraded.retired_keys_seen.size() == 1);
    CHECK(upgraded.retired_keys_seen.front() == "dbus_interface");
    CHECK(std::string(contract::kRetiredConfigKeys[0].key) == "dbus_interface");
    CHECK(std::string(contract::kRetiredConfigKeys[0].retired_in) == "2.0");
    // extra_ca_file left in 3.1 (the Truststore is the only trust source): accepted, ignored, warned about
    Config extra;
    REQUIRE(parse_config_text("extra_ca_file=/etc/nst/collector-ca.pem\n", extra, err));
    REQUIRE(extra.retired_keys_seen.size() == 1);
    CHECK(extra.retired_keys_seen.front() == "extra_ca_file");
    CHECK(std::string(contract::kRetiredConfigKeys[1].key) == "extra_ca_file");
    CHECK(std::string(contract::kRetiredConfigKeys[1].retired_in) == "3.1");
    CHECK_FALSE(parse_config_text("trust_system_roots=true\n", c, err)); // never released: an unknown key
    CHECK(err.find("unknown key 'trust_system_roots'") != std::string::npos);
    Config twice;
    CHECK_FALSE(parse_config_text("dbus_interface=a\ndbus_interface=b\n", twice, err)); // given twice is still a mistake
    CHECK(err.find("duplicate key 'dbus_interface'") != std::string::npos);
    CHECK(c.retired_keys_seen.empty());
    // The separate actuation keys are gone (D5-21): the TCP ingress follows udp_bind/udp_port.
    CHECK_FALSE(parse_config_text("tcp_port=9100\n", c, err));
    CHECK(err.find("tcp_port") != std::string::npos);
    CHECK_FALSE(parse_config_text("tcp_bind=0.0.0.0\n", c, err));
    CHECK_FALSE(parse_config_text("udp_port=abc\n", c, err));
    CHECK_FALSE(parse_config_text("bus=net\n", c, err));
    CHECK_FALSE(parse_config_text("nosuchkey=1\n", c, err));
    CHECK(err.find("unknown key") != std::string::npos);
    CHECK_FALSE(parse_config_text("just text\n", c, err));
    CHECK(err.find("line 1") != std::string::npos);
    CHECK_FALSE(parse_config_text("udp_rcvbuf=99999999999\n", c, err));
}


TEST_CASE("the Truststore keys are checked at load: a bus name, an object path, or empty", "[inputs][config]")
{
    Config c;
    std::string err;
    REQUIRE(parse_config_text("truststore_busname = xyz.openbmc_project.Certs.Manager.Authority.TruststoreTlsClient\n" "truststore_path = /xyz/openbmc_project/certs/authority/truststoreTlsClient\n",
        c, err));
    CHECK(c.truststore_path == "/xyz/openbmc_project/certs/authority/truststoreTlsClient");
    CHECK_FALSE(parse_config_text("truststore_path = /xyz/openbmc_project/certs/authority/\n", c, err)); // trailing slash
    CHECK(err.rfind("line 1: truststore_path", 0) == 0);
    CHECK_FALSE(parse_config_text("truststore_busname = notabusname\n", c, err));
    CHECK(err.rfind("line 1: truststore_busname", 0) == 0);
    Config e;
    REQUIRE(parse_config_text("truststore_busname =\ntruststore_path =\n", e, err));
    CHECK(e.truststore_busname.empty());
}


TEST_CASE("parser rejects duplicate keys and empty values that need one", "[inputs][config]")
{
    Config c;
    std::string err;
    CHECK_FALSE(parse_config_text("udp_port=20001\nudp_port=20002\n", c, err));
    CHECK(err.find("duplicate key 'udp_port'") != std::string::npos);
    CHECK(err.find("line 2") != std::string::npos);
    CHECK_FALSE(parse_config_text("udp_bind =\n", c, err));
    CHECK(err.find("'udp_bind' has no value") != std::string::npos);
    CHECK_FALSE(parse_config_text("udp_port=\n", c, err));
    CHECK(err.find("udp_port") != std::string::npos);
    CHECK_FALSE(parse_config_text("bus=\n", c, err));
    CHECK_FALSE(parse_config_text("log_level=\n", c, err));
    CHECK_FALSE(parse_config_text("unknown_key=\n", c, err));
    CHECK(err.find("unknown key") != std::string::npos); // unknown wins over empty
    // The optional files and the SNI override may be set to empty explicitly.
    Config d;
    REQUIRE(parse_config_text("quic_server_name =  \nclient_cert_file=\nclient_key_file=\n", d, err));
    CHECK(d.quic_server_name.empty());
    // CRLF line endings and trailing whitespace are tolerated.
    Config e;
    REQUIRE(parse_config_text("udp_port = 20001 \r\nudp_bind=127.0.0.1\t\r\n", e, err));
    CHECK(e.udp_port == 20001);
    CHECK(e.udp_bind == "127.0.0.1");
}


TEST_CASE("the generated key list matches the parser", "[inputs][config]")
{
    // Every key the contract lists is accepted with a valid value, and the
    // list has as many entries as the contract table (the header is generated).
    for(const auto &entry : contract::kConfigKeys)
    {
        Config c;
        std::string err;
        std::string value = "x";
        const std::string k(entry.key);
        if(k == "bus")
            value = "session";
        else if(k == "udp_port")
            value = "1";
        else if(k == "udp_rcvbuf")
            value = "0";
        else if(k == "truststore_busname")
            value = "a.b";
        else if(k == "truststore_path" || k == "settings_path")
            value = "/a";
        INFO("key " << k);
        CHECK(parse_config_text(k + "=" + value + "\n", c, err));
        CHECK(err.empty());
        // The empty-value rule follows the contract default: empty default, empty value allowed.
        Config e;
        CHECK(parse_config_text(k + "=\n", e, err) == (entry.default_value[0] == '\0'));
    }
}


TEST_CASE("an absent file leaves the defaults", "[inputs][config]")
{
    Config c;
    std::string err;
    CHECK(load_config_file("/nonexistent/nst/gateway.conf", c, err));
    CHECK(c.udp_port == 10001);
}
