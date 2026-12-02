// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
// Inputs layer: the Truststore trust bundle. The GetManagedObjects parser on
// messages built on a session bus, the bundle writer on a temporary directory,
// and request_truststore against a missing service, which must return before
// the bus answers (bus cases skipped without a session bus).
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <systemd/sd-bus.h>
#include <utility>
#include <vector>
#include "contract.hpp"
#include "inputs/trust_bundle.hpp"

using namespace nst::openbmc;
namespace fs = std::filesystem;

namespace
{
struct Bus
{
    sd_bus *bus = nullptr;
    Bus()
    {
        if(sd_bus_open_user(&bus) < 0)
            bus = nullptr;
    }
    Bus(const Bus &) = delete;
    Bus &operator=(const Bus &) = delete;
    ~Bus()
    {
        if(bus)
            sd_bus_flush_close_unref(bus);
    }
};

struct TempDir
{
    fs::path path;
    TempDir()
    {
        std::string tmpl = (fs::current_path() / "nst-trust-XXXXXX").string();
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

TrustCertificate cert(const char *path, const char *pem)
{
    return TrustCertificate{ path, pem };
}

std::string slurp(const fs::path &p)
{
    std::ifstream in(p);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

size_t bundles_in(const fs::path &dir)
{
    size_t n = 0;
    for(const auto &e : fs::directory_iterator(dir))
        n += e.path().filename().string().rfind("trust-", 0) == 0 ? 1 : 0;
    return n;
}

/** One object of a GetManagedObjects reply: path and, for each interface, string properties. */
struct Object
{
    const char *path;
    const char *interface;
    std::vector<std::pair<const char *, const char *>> properties;
};

sd_bus_message *managed_objects(sd_bus *bus, const std::vector<Object> &objects)
{
    sd_bus_message *m = nullptr;
    REQUIRE(sd_bus_message_new_signal(bus, &m, "/test/truststore", "test.Truststore", "Reply") >= 0);
    REQUIRE(sd_bus_message_open_container(m, 'a', "{oa{sa{sv}}}") >= 0);
    for(const auto &o : objects)
    {
        REQUIRE(sd_bus_message_open_container(m, 'e', "oa{sa{sv}}") >= 0);
        REQUIRE(sd_bus_message_append(m, "o", o.path) >= 0);
        REQUIRE(sd_bus_message_open_container(m, 'a', "{sa{sv}}") >= 0);
        REQUIRE(sd_bus_message_open_container(m, 'e', "sa{sv}") >= 0);
        REQUIRE(sd_bus_message_append(m, "s", o.interface) >= 0);
        REQUIRE(sd_bus_message_open_container(m, 'a', "{sv}") >= 0);
        for(const auto &[name, value] : o.properties)
            REQUIRE(sd_bus_message_append(m, "{sv}", name, "s", value) >= 0);
        REQUIRE(sd_bus_message_append(m, "{sv}", "ValidNotAfter", "t", uint64_t{ 4102444800 }) >= 0); // a non-string property is skipped
        REQUIRE(sd_bus_message_close_container(m) >= 0);
        REQUIRE(sd_bus_message_close_container(m) >= 0);
        REQUIRE(sd_bus_message_close_container(m) >= 0);
        REQUIRE(sd_bus_message_close_container(m) >= 0);
    }
    REQUIRE(sd_bus_message_close_container(m) >= 0);
    REQUIRE(sd_bus_message_seal(m, 1, 0) >= 0);
    REQUIRE(sd_bus_message_rewind(m, 1) >= 0);
    return m;
}
}


TEST_CASE("parse_truststore_reply keeps the certificate objects under the Truststore path", "[inputs][trust][bus]")
{
    Bus b;
    if(!b.bus)
        SKIP("no session bus");
    Config c;
    c.truststore_path = "/xyz/openbmc_project/certs/authority/truststoreTlsClient";
    const char *cert = contract::kTruststoreInterface;
    sd_bus_message *m =
        managed_objects(b.bus, {
                                   { "/xyz/openbmc_project/certs/authority/truststoreTlsClient/2", cert,                                { { "CertificateString", "PEM-B" }, { "Subject", "CN=b" } } },
                                   { "/xyz/openbmc_project/certs/authority/truststoreTlsClient/1", cert,                                { { "CertificateString", "PEM-A" } }                        },
                                   { "/xyz/openbmc_project/certs/authority/truststoreTlsClient/3", "xyz.openbmc_project.Object.Delete", { { "CertificateString", "not a certificate interface" } }  },
                                   { "/xyz/openbmc_project/certs/authority/truststoreTlsClient/4", cert,                                { { "CertificateString", "" } }                             },
                                   { "/xyz/openbmc_project/certs/authority/truststore/5",          cert,                                { { "CertificateString", "another store" } }                },
                                   { "/xyz/openbmc_project/certs/authority/truststoreTlsClient",   cert,                                { { "CertificateString", "the store object itself" } }      },
    });
    std::vector<TrustCertificate> out;
    std::string err;
    REQUIRE(parse_truststore_reply(m, c, out, err));
    REQUIRE(out.size() == 2);
    CHECK(out[0].path == "/xyz/openbmc_project/certs/authority/truststoreTlsClient/2");
    CHECK(out[0].pem == "PEM-B");
    CHECK(out[1].pem == "PEM-A");
    sd_bus_message_unref(m);
}


TEST_CASE("parse_truststore_reply with the Truststore at / keeps every certificate object but the root", "[inputs][trust][bus]")
{
    Bus b;
    if(!b.bus)
        SKIP("no session bus");
    Config c;
    c.truststore_path = "/";
    const char *cert = contract::kTruststoreInterface;
    sd_bus_message *m = managed_objects(b.bus, {
                                                   { "/certificates/1", cert, { { "CertificateString", "PEM-A" } }           },
                                                   { "/",               cert, { { "CertificateString", "the root itself" } } },
    });
    std::vector<TrustCertificate> out;
    std::string err;
    REQUIRE(parse_truststore_reply(m, c, out, err));
    REQUIRE(out.size() == 1);
    CHECK(out[0].pem == "PEM-A");
    sd_bus_message_unref(m);
}


TEST_CASE("parse_truststore_reply rejects a reply of another shape", "[inputs][trust][bus]")
{
    Bus b;
    if(!b.bus)
        SKIP("no session bus");
    sd_bus_message *m = nullptr;
    REQUIRE(sd_bus_message_new_signal(b.bus, &m, "/test/truststore", "test.Truststore", "Reply") >= 0);
    REQUIRE(sd_bus_message_append(m, "s", "not a dictionary") >= 0);
    REQUIRE(sd_bus_message_seal(m, 1, 0) >= 0);
    REQUIRE(sd_bus_message_rewind(m, 1) >= 0);
    Config c;
    std::vector<TrustCertificate> out{ cert("/kept", "untouched") };
    std::string err;
    CHECK_FALSE(parse_truststore_reply(m, c, out, err));
    CHECK(err.find("GetManagedObjects") != std::string::npos);
    CHECK(out.size() == 1); // a failed parse leaves the output alone
    sd_bus_message_unref(m);
}


TEST_CASE("write_trust_bundle: no certificate is no bundle, and the earlier bundles go too", "[inputs][trust]")
{
    TempDir t;
    Config c;
    c.bundle_dir = (t.path / "run").string();
    TrustBundle b = write_trust_bundle({}, c, {});
    CHECK(b.path.empty());
    CHECK(b.error.empty());
    CHECK_FALSE(fs::exists(c.bundle_dir)); // nothing written
    const TrustBundle used = write_trust_bundle({ cert("/s/1", "PEM-A") }, c, {});
    REQUIRE(used.error.empty());
    b = write_trust_bundle({}, c, { used.path }); // the runner may still read it
    CHECK(fs::exists(used.path));
    b = write_trust_bundle({}, c, {});            // last CA deleted, runner idle
    CHECK_FALSE(fs::exists(used.path));
}


TEST_CASE("write_trust_bundle: certificates in path order, named by content, 0644", "[inputs][trust]")
{
    TempDir t;
    Config c;
    c.bundle_dir = (t.path / "run").string();
    const TrustBundle b = write_trust_bundle({ cert("/s/2", "PEM-B\n"), cert("/s/1", "PEM-A") }, c, {});
    REQUIRE(b.error.empty());
    CHECK(b.certificates == 2);
    const fs::path p = b.path;
    CHECK(p.parent_path() == c.bundle_dir);
    CHECK(p.filename().string().rfind("trust-", 0) == 0);
    CHECK(p.extension() == ".pem");
    CHECK(slurp(p) == "PEM-A\nPEM-B\n");
    struct stat st = {};
    REQUIRE(::stat(b.path.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0644);

    const TrustBundle again = write_trust_bundle({ cert("/s/1", "PEM-A"), cert("/s/2", "PEM-B\n") }, c, { b.path });
    CHECK(again.path == b.path); // same trust set, same path: the runner keeps the instance
    CHECK(bundles_in(c.bundle_dir) == 1);
}


TEST_CASE("write_trust_bundle: a changed set gets a new file; the running one is kept until the next change", "[inputs][trust]")
{
    TempDir t;
    Config c;
    c.bundle_dir = (t.path / "run").string();
    const TrustBundle first = write_trust_bundle({ cert("/s/1", "PEM-A") }, c, {});
    const TrustBundle second = write_trust_bundle({ cert("/s/1", "PEM-A"), cert("/s/2", "PEM-B") }, c, { first.path });
    REQUIRE(second.error.empty());
    CHECK(second.path != first.path);
    CHECK(fs::exists(first.path)); // the running instance may still read it
    CHECK(bundles_in(c.bundle_dir) == 2);
    const TrustBundle third = write_trust_bundle({ cert("/s/2", "PEM-B") }, c, { second.path });
    CHECK_FALSE(fs::exists(first.path));
    CHECK(fs::exists(second.path));
    CHECK(fs::exists(third.path));
    CHECK(bundles_in(c.bundle_dir) == 2);
}


TEST_CASE("write_trust_bundle: every bundle in keep survives, a start in progress included", "[inputs][trust]")
{
    TempDir t;
    Config c;
    c.bundle_dir = (t.path / "run").string();
    const TrustBundle starting = write_trust_bundle({ cert("/s/1", "PEM-A") }, c, {});
    const TrustBundle queued = write_trust_bundle({ cert("/s/1", "PEM-B") }, c, { starting.path });
    const TrustBundle latest = write_trust_bundle({ cert("/s/1", "PEM-C") }, c, { starting.path, queued.path });
    REQUIRE(latest.error.empty());
    CHECK(fs::exists(starting.path)); // the runner may still be reading it
    CHECK(fs::exists(queued.path));
    CHECK(fs::exists(latest.path));
    CHECK(bundles_in(c.bundle_dir) == 3);
    write_trust_bundle({ cert("/s/1", "PEM-C") }, c, { latest.path });
    CHECK_FALSE(fs::exists(starting.path));
    CHECK_FALSE(fs::exists(queued.path));
    CHECK(bundles_in(c.bundle_dir) == 1);
}


TEST_CASE("write_trust_bundle: a file with the bundle's name but other bytes is rewritten", "[inputs][trust]")
{
    TempDir t;
    Config c;
    c.bundle_dir = (t.path / "run").string();
    const TrustBundle b = write_trust_bundle({ cert("/s/1", "PEM-A") }, c, {});
    REQUIRE(b.error.empty());
    std::ofstream(b.path, std::ios::trunc) << "PEM-X\n"; // same name, same size, other content
    const TrustBundle again = write_trust_bundle({ cert("/s/1", "PEM-A") }, c, {});
    REQUIRE(again.error.empty());
    CHECK(again.path == b.path);
    CHECK(slurp(again.path) == "PEM-A\n");
    fs::remove(b.path);
    REQUIRE(::mkfifo(b.path.c_str(), 0600) == 0); // not a regular file: replaced, never opened for a blocking read
    const TrustBundle fifo = write_trust_bundle({ cert("/s/1", "PEM-A") }, c, {});
    REQUIRE(fifo.error.empty());
    CHECK(slurp(fifo.path) == "PEM-A\n");
}


TEST_CASE("write_trust_bundle: only the names the writer gives are pruned", "[inputs][trust]")
{
    TempDir t;
    Config c;
    c.bundle_dir = (t.path / "run").string();
    fs::create_directories(c.bundle_dir);
    const std::string other = c.bundle_dir + "/trust-other.pem";
    const std::string hidden = c.bundle_dir + "/.trust-keep";
    std::ofstream(other) << "someone else's\n";
    std::ofstream(hidden) << "someone else's\n";
    const TrustBundle first = write_trust_bundle({ cert("/s/1", "PEM-A") }, c, {});
    const TrustBundle second = write_trust_bundle({ cert("/s/1", "PEM-B") }, c, {});
    REQUIRE(second.error.empty());
    CHECK_FALSE(fs::exists(first.path));
    CHECK(fs::exists(other));
    CHECK(fs::exists(hidden));
}


TEST_CASE("write_trust_bundle: an unusable bundle_dir is an error", "[inputs][trust]")
{
    TempDir t;
    Config c;
    c.bundle_dir = (t.path / "file").string();
    std::ofstream(c.bundle_dir) << "a file, not a directory\n";
    const TrustBundle b = write_trust_bundle({ cert("/s/1", "PEM-A") }, c, {});
    CHECK(b.path.empty());
    CHECK(b.error.find("bundle_dir") != std::string::npos);
}


static Config decide_config(const TempDir &t)
{
    Config c;
    c.bundle_dir = (t.path / "run").string();
    c.truststore_busname = "xyz.openbmc_project.Certs.Manager.Authority.TruststoreTlsClient";
    c.truststore_path = "/xyz/openbmc_project/certs/authority/truststoreTlsClient";
    return c;
}


TEST_CASE("decide_trust: certificates run on their bundle, which joins the bundles in use", "[inputs][trust]")
{
    TempDir t;
    const Config c = decide_config(t);
    const TrustDecision d = decide_trust({ cert("/s/1", "PEM-A"), cert("/s/2", "PEM-B") }, "", c, "", {}, true);
    REQUIRE(d.run);
    CHECK_FALSE(d.keep);
    CHECK(d.certificates == 2);
    CHECK(slurp(d.bundle) == "PEM-A\nPEM-B\n");
    CHECK(d.bundles_in_use == std::vector<std::string>{ d.bundle });
}


TEST_CASE("decide_trust: an empty store does not start and waits for a Truststore change", "[inputs][trust]")
{
    TempDir t;
    const Config c = decide_config(t);
    const TrustDecision used = decide_trust({ cert("/s/1", "PEM-A") }, "", c, "", {}, true);
    REQUIRE(used.run);
    const TrustDecision d = decide_trust({}, "", c, used.bundle, used.bundles_in_use, true);
    CHECK_FALSE(d.run);
    CHECK(d.wait_for_store);
    CHECK(d.reason == "no certificate authority for the quic:// collector: no certificate in the Truststore " + c.truststore_path);
    CHECK(d.bundles_in_use.empty()); // the runner is idle: nothing reads the old bundle any more
    CHECK_FALSE(fs::exists(used.bundle));
}


TEST_CASE("decide_trust: the last CA deleted removes its bundle once the runner no longer reads it", "[inputs][trust]")
{
    TempDir t;
    const Config c = decide_config(t);
    const TrustDecision used = decide_trust({ cert("/s/1", "PEM-A") }, "", c, "", {}, true);
    REQUIRE(used.run);
    const TrustDecision busy = decide_trust({}, "", c, used.bundle, used.bundles_in_use, false);
    CHECK_FALSE(busy.run);
    CHECK(fs::exists(used.bundle)); // a start in progress may still read it
    CHECK(busy.bundles_in_use == used.bundles_in_use);
    // The daemon forgets the bundle and does not read the empty store again; once the runner is idle it prunes.
    prune_trust_bundles(c, "");
    CHECK_FALSE(fs::exists(used.bundle));
}


TEST_CASE("prune_trust_bundles keeps the current bundle and files it did not write", "[inputs][trust]")
{
    TempDir t;
    const Config c = decide_config(t);
    const TrustDecision a = decide_trust({ cert("/s/1", "PEM-A") }, "", c, "", {}, true);
    const TrustDecision b = decide_trust({ cert("/s/1", "PEM-B") }, "", c, a.bundle, a.bundles_in_use, false); // runner busy: a stays
    REQUIRE(a.run);
    REQUIRE(b.run);
    REQUIRE(fs::exists(a.bundle));
    const std::string other = c.bundle_dir + "/other.pem";
    std::ofstream(other) << "not ours";
    prune_trust_bundles(c, b.bundle);
    CHECK_FALSE(fs::exists(a.bundle));
    CHECK(fs::exists(b.bundle));
    CHECK(fs::exists(other));
}


TEST_CASE("decide_trust: no Truststore configured does not start and says so", "[inputs][trust]")
{
    TempDir t;
    Config c;
    c.bundle_dir = (t.path / "run").string();
    const TrustDecision d = decide_trust({}, "", c, "", {}, true);
    CHECK_FALSE(d.run);
    CHECK(d.wait_for_store);
    CHECK(d.reason == "no certificate authority for the quic:// collector: no Truststore configured (truststore_busname and truststore_path are not set)");
}


TEST_CASE("decide_trust: a failed read keeps the bundle in use", "[inputs][trust]")
{
    TempDir t;
    const Config c = decide_config(t);
    const TrustDecision used = decide_trust({ cert("/s/1", "PEM-A") }, "", c, "", {}, true);
    REQUIRE(used.run);
    const TrustDecision d = decide_trust({}, "timeout", c, used.bundle, used.bundles_in_use, true);
    CHECK(d.run);
    CHECK(d.keep);
    CHECK(d.bundle == used.bundle);
    CHECK(fs::exists(used.bundle));
}


TEST_CASE("decide_trust: a failed read without a bundle names the unavailable Truststore and is retried", "[inputs][trust]")
{
    TempDir t;
    const Config c = decide_config(t);
    const TrustDecision d = decide_trust({}, "The name was not provided by any .service files", c, "", {}, true);
    CHECK_FALSE(d.run);
    CHECK_FALSE(d.keep);
    CHECK_FALSE(d.wait_for_store); // a read failure is retried, unlike an empty store
    CHECK(d.reason == "Truststore " + c.truststore_busname + " " + c.truststore_path + " unavailable: The name was not provided by any .service files");
}


TEST_CASE("decide_trust: a bundle that cannot be written does not start and is retried", "[inputs][trust]")
{
    TempDir t;
    Config c = decide_config(t);
    c.bundle_dir = (t.path / "file").string();
    std::ofstream(c.bundle_dir) << "a file, not a directory\n";
    const TrustDecision d = decide_trust({ cert("/s/1", "PEM-A") }, "", c, "", {}, true);
    CHECK_FALSE(d.run);
    CHECK_FALSE(d.wait_for_store);
    CHECK(d.reason.rfind("trust bundle: bundle_dir ", 0) == 0);
}


TEST_CASE("decide_trust: with the runner busy every bundle it was handed stays", "[inputs][trust]")
{
    TempDir t;
    const Config c = decide_config(t);
    const TrustDecision a = decide_trust({ cert("/s/1", "PEM-A") }, "", c, "", {}, true);
    const TrustDecision b = decide_trust({ cert("/s/1", "PEM-B") }, "", c, a.bundle, a.bundles_in_use, false);
    REQUIRE(b.run);
    CHECK(fs::exists(a.bundle));
    CHECK(b.bundles_in_use == std::vector<std::string>{ a.bundle, b.bundle });
    const TrustDecision idle = decide_trust({ cert("/s/1", "PEM-B") }, "", c, b.bundle, b.bundles_in_use, true);
    CHECK(idle.bundles_in_use == std::vector<std::string>{ b.bundle });
    CHECK_FALSE(fs::exists(a.bundle));
}


namespace
{
struct Reply
{
    bool got = false;
    std::string error_name;
};

int on_reply(sd_bus_message *m, void *userdata, sd_bus_error *)
{
    auto &r = *static_cast<Reply *>(userdata);
    r.got = true;
    const sd_bus_error *e = sd_bus_message_get_error(m);
    r.error_name = e && e->name ? e->name : "";
    return 0;
}
}

TEST_CASE("request_truststore returns before the bus answers; a missing service is an error reply", "[inputs][trust][bus]")
{
    Bus b;
    if(!b.bus)
        SKIP("no session bus");
    Config c;
    c.truststore_busname = "test.nst.nosuch.truststore";
    c.truststore_path = "/test/nst/nosuch/truststore";
    Reply reply;
    sd_bus_slot *slot = nullptr;
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(request_truststore(b.bus, c, &slot, on_reply, &reply) >= 0);
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() < 100);
    CHECK_FALSE(reply.got);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while(!reply.got && std::chrono::steady_clock::now() < deadline)
    {
        const int r = sd_bus_process(b.bus, nullptr);
        REQUIRE(r >= 0);
        if(r == 0)
            sd_bus_wait(b.bus, 100000);
    }
    REQUIRE(reply.got);
    CHECK(reply.error_name == "org.freedesktop.DBus.Error.ServiceUnknown");
    sd_bus_slot_unref(slot);
}
