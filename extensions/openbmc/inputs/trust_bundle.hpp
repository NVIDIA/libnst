// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>
#include <systemd/sd-bus.h>
#include <vector>
#include "inputs/config_file.hpp"

namespace nst::openbmc
{
/** One authority certificate read from the Truststore: its object path and PEM text. */
struct TrustCertificate
{
    std::string path;
    std::string pem;
};

/**
 * Ask the Truststore service for its certificate objects (ObjectManager
 * GetManagedObjects on truststore_busname at truststore_path). Nothing waits:
 * the reply reaches handler from the loop, and unreferencing *slot cancels
 * the call. Returns the sd_bus_call_method_async result.
 */
template<typename Context>
int request_truststore(sd_bus *bus, const Config &config, sd_bus_slot **slot, sd_bus_message_handler_t handler, Context *userdata)
{
    return sd_bus_call_method_async(bus, slot, config.truststore_busname.c_str(), config.truststore_path.c_str(), "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", handler, userdata, "");
}

/**
 * Read a GetManagedObjects reply: every object under truststore_path that
 * carries the contract's Truststore interface contributes its
 * CertificateString. Objects without it, other interfaces and other
 * properties are skipped. Returns false with error on a malformed reply.
 */
bool parse_truststore_reply(sd_bus_message *reply, const Config &config, std::vector<TrustCertificate> &out, std::string &error);

/** FNV-1a, 64 bit, as 16 hex digits: names a file by its content; not a security property. */
std::string content_hash(const std::string &text);

/**
 * Read a regular file whole. False when it cannot be opened, is not a
 * regular file (errno EINVAL) or a read fails; errno says why.
 */
bool read_file(const std::string &path, std::string &text);

/** The CA path for the gateway, or why there is none. */
struct TrustBundle
{
    std::string path;  // empty: no certificate
    std::string error; // non-empty: the bundle could not be built
    size_t certificates = 0;
};

/**
 * The CA file the gateway validates the collector against.
 *
 * The Truststore certificates are concatenated in object-path order and
 * written to bundle_dir/trust-<content hash>.pem, so an unchanged trust set
 * yields the same path and the runner keeps the running instance. An
 * existing file of that name is used only when its bytes are the same, and
 * rewritten otherwise. Older trust-*.pem files are removed except those in
 * keep, the bundles the runner may still read (a start in progress, the
 * running instance); no other file in bundle_dir is touched. Without
 * certificates the path is empty and the older bundles are removed the same
 * way. Runs on the caller's thread: a few kilobytes on a tmpfs.
 */
TrustBundle write_trust_bundle(std::vector<TrustCertificate> certificates, const Config &config, const std::vector<std::string> &keep);

/**
 * Remove every trust-*.pem in bundle_dir but current (empty: all of them).
 * For the daemon once the runner has finished every apply it was handed, so
 * no start can still read an older bundle; no other file is touched.
 */
void prune_trust_bundles(const Config &config, const std::string &current);

/** What the daemon does with one Truststore read (decide_trust). */
struct TrustDecision
{
    bool run = false;                        // start or keep an instance on bundle
    bool keep = false;                       // the read failed and bundle was in use: it stays, unchanged
    bool wait_for_store = false;             // with run false: only a Truststore or configuration change clears it
    std::string bundle;                      // the bundle to run with; empty when run is false
    std::string reason;                      // why not, when run is false
    size_t certificates = 0;                 // Truststore certificates in bundle
    std::vector<std::string> bundles_in_use; // the bundles the runner may still read, for the next prune
};

/**
 * Decide from one Truststore read. read_error is empty for a successful
 * read; bundle is the bundle in use (empty: none); runner_idle says the
 * runner has handled every apply, so it reads nothing but bundle.
 *  - Read failed, a bundle in use: keep it (a restarting Truststore must not
 *    take a working trust set away).
 *  - Read failed, no bundle: no start; the reason names the unavailable
 *    Truststore; the caller retries the read.
 *  - Read succeeded, certificates: run on their bundle.
 *  - Read succeeded, none, or no Truststore configured: no start; only a
 *    Truststore change (or a configuration change) clears it.
 *  - Bundle not writable: no start, retried.
 * Without a start the previous bundle is no longer in use (a later failed
 * read must not bring back a deleted CA) and, with the runner idle, its file
 * is removed.
 */
TrustDecision decide_trust(std::vector<TrustCertificate> certificates, const std::string &read_error, const Config &config, const std::string &bundle, std::vector<std::string> bundles_in_use,
    bool runner_idle);
}
