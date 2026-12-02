// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#include "inputs/client_identity.hpp"
#include <cerrno>
#include <cstring>
#include "inputs/trust_bundle.hpp"

namespace nst::openbmc
{
static bool read_part(const char *key, const std::string &path, std::string &text, int &err, std::string &error)
{
    if(read_file(path, text))
        return true;
    err = errno;
    error = std::string(key) + " " + path + ": " + std::strerror(err);
    return false;
}


ClientIdentity read_client_identity(const Config &config)
{
    ClientIdentity identity;
    identity.configured = !config.client_cert_file.empty() || !config.client_key_file.empty();
    identity.present = identity.configured;
    if(!identity.configured)
        return identity;
    if(config.client_cert_file.empty() || config.client_key_file.empty())
    {
        identity.error = "client_cert_file and client_key_file are set together or not at all";
        return identity;
    }
    std::string certificate;
    int err = 0;
    if(!read_part("client_cert_file", config.client_cert_file, certificate, err, identity.error))
    {
        if(err == ENOENT)
        {
            identity.present = false;
            identity.error.clear();
        }
        return identity;
    }
    std::string key;
    if(config.client_key_file != config.client_cert_file && !read_part("client_key_file", config.client_key_file, key, err, identity.error))
        return identity;
    identity.fingerprint = content_hash(certificate + '\0' + key);
    return identity;
}


void apply_client_identity(Desired &desired, const ClientIdentity &identity)
{
    if(!identity.present)
    {
        desired.client_cert_file.clear();
        desired.client_key_file.clear();
    }
    desired.client_identity = identity.fingerprint;
}
}
