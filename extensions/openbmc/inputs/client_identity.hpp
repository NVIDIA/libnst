// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#pragma once

// Inputs layer: the BMC's client certificate for mutual TLS, the files
// gateway.conf names with client_cert_file and client_key_file. A platform
// may point both keys at one file another service manages, such as a
// certificate manager client store, which keeps the certificate and its key
// in one PEM file and has no file until an identity is installed.

#include <string>
#include "inputs/config_file.hpp"
#include "runner/desired_state.hpp"

namespace nst::openbmc
{
/** The client certificate files as found when the daemon applies. */
struct ClientIdentity
{
    bool configured = false; // client_cert_file or client_key_file is set
    bool present = false;    // the paths go to the library; false: no certificate file, server authentication only
    std::string fingerprint; // content hash of the certificate and key files; empty when not read
    std::string error;       // a file that exists but cannot be read: the paths go on and the start fails
};

/**
 * Look at the files client_cert_file and client_key_file name. No
 * certificate file (ENOENT) is no identity. Anything else is passed on
 * unchanged, so the library refuses what it cannot use as before: one key
 * set without the other, a key file missing next to a certificate, a file
 * that cannot be read. Runs on the caller's thread: two small files.
 */
ClientIdentity read_client_identity(const Config &config);

/**
 * Put the identity into a desired value: without a certificate file both
 * paths are cleared, so the gateway presents no client certificate; the
 * fingerprint goes into Desired::client_identity, so new content recreates
 * the instance and the same content keeps it.
 */
void apply_client_identity(Desired &desired, const ClientIdentity &identity);
}
