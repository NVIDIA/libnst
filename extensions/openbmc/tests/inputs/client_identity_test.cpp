// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
// Inputs layer: the client certificate files gateway.conf names, read on a
// temporary directory, and what they put into the desired value.
#include <catch2/catch_test_macros.hpp>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include "inputs/client_identity.hpp"

using namespace nst::openbmc;
namespace fs = std::filesystem;

namespace
{
struct TempDir
{
    fs::path path;
    TempDir()
    {
        std::string tmpl = (fs::current_path() / "nst-client-XXXXXX").string();
        REQUIRE(::mkdtemp(tmpl.data()) != nullptr);
        path = tmpl;
    }
    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void put(const fs::path &p, const std::string &text)
{
    std::ofstream out(p, std::ios::trunc);
    out << text;
}

Config with_files(const std::string &cert, const std::string &key)
{
    Config c;
    c.client_cert_file = cert;
    c.client_key_file = key;
    return c;
}

Desired desired_with(const Config &c)
{
    Desired d;
    d.run = true;
    d.client_cert_file = c.client_cert_file;
    d.client_key_file = c.client_key_file;
    return d;
}

const char *const kCertAndKey = "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n-----BEGIN PRIVATE KEY-----\nBBBB\n-----END PRIVATE KEY-----\n";
}


TEST_CASE("no client keys: no identity, nothing changes in the desired value", "[inputs][client]")
{
    const Config c;
    const ClientIdentity id = read_client_identity(c);
    CHECK_FALSE(id.configured);
    CHECK_FALSE(id.present);
    CHECK(id.error.empty());
    Desired d = desired_with(c);
    apply_client_identity(d, id);
    CHECK(d.client_cert_file.empty());
    CHECK(d.client_key_file.empty());
    CHECK(d.client_identity.empty());
}

TEST_CASE("no certificate file: no identity, both paths cleared (server authentication only)", "[inputs][client]")
{
    TempDir t;
    const std::string file = (t.path / "client.pem").string();
    const Config c = with_files(file, file);
    const ClientIdentity id = read_client_identity(c);
    CHECK(id.configured);
    CHECK_FALSE(id.present);
    CHECK(id.error.empty());
    CHECK(id.fingerprint.empty());
    Desired d = desired_with(c);
    apply_client_identity(d, id);
    CHECK(d.client_cert_file.empty());
    CHECK(d.client_key_file.empty());
    CHECK(d.client_identity.empty());
}

TEST_CASE("one file holding the certificate and the key: presented, paths kept, fingerprint set", "[inputs][client]")
{
    TempDir t;
    const std::string file = (t.path / "client.pem").string();
    put(file, kCertAndKey);
    const Config c = with_files(file, file);
    const ClientIdentity id = read_client_identity(c);
    CHECK(id.present);
    CHECK(id.error.empty());
    CHECK(id.fingerprint.size() == 16);
    Desired d = desired_with(c);
    apply_client_identity(d, id);
    CHECK(d.client_cert_file == file);
    CHECK(d.client_key_file == file);
    CHECK(d.client_identity == id.fingerprint);
}

TEST_CASE("the fingerprint follows the content of both files, so only new content recreates the instance", "[inputs][client]")
{
    TempDir t;
    const std::string cert = (t.path / "client.crt").string();
    const std::string key = (t.path / "client.key").string();
    put(cert, "certificate one");
    put(key, "key one");
    const Config c = with_files(cert, key);
    const std::string first = read_client_identity(c).fingerprint;
    put(cert, "certificate one"); // written again with the same bytes
    CHECK(read_client_identity(c).fingerprint == first);
    put(cert, "certificate two");
    const std::string second = read_client_identity(c).fingerprint;
    CHECK(second != first);
    put(key, "key two");
    CHECK(read_client_identity(c).fingerprint != second);

    Desired a = desired_with(c);
    Desired b = desired_with(c);
    a.client_identity = first;
    b.client_identity = second;
    CHECK(a != b);
    b.client_identity = first;
    CHECK(a == b);
}

TEST_CASE("what the library must refuse is passed on with an error, not taken for no identity", "[inputs][client]")
{
    TempDir t;
    const std::string cert = (t.path / "client.crt").string();
    put(cert, "certificate");

    SECTION("one key set without the other")
    {
        const Config c = with_files(cert, "");
        const ClientIdentity id = read_client_identity(c);
        CHECK(id.present);
        CHECK(id.error == "client_cert_file and client_key_file are set together or not at all");
        Desired d = desired_with(c);
        apply_client_identity(d, id);
        CHECK(d.client_cert_file == cert);
        CHECK(d.client_key_file.empty());
    }
    SECTION("a key file missing next to the certificate")
    {
        const std::string key = (t.path / "client.key").string();
        const ClientIdentity id = read_client_identity(with_files(cert, key));
        CHECK(id.present);
        CHECK(id.error == "client_key_file " + key + ": No such file or directory");
        CHECK(id.fingerprint.empty());
    }
    SECTION("a directory in place of the certificate")
    {
        const std::string dir = (t.path / "client.pem").string();
        fs::create_directory(dir);
        const ClientIdentity id = read_client_identity(with_files(dir, dir));
        CHECK(id.present);
        CHECK(id.error == "client_cert_file " + dir + ": Invalid argument");
    }
}
