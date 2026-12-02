// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#include "inputs/trust_bundle.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "contract.hpp"

namespace nst::openbmc
{
static constexpr char kBundlePrefix[] = "trust-";
static constexpr char kBundleSuffix[] = ".pem";
static constexpr size_t kHashDigits = 16;


static bool under(const std::string &path, const std::string &root)
{
    if(root == "/")
        return path.size() > 1 && path.front() == '/';
    return path.size() > root.size() && path.compare(0, root.size(), root) == 0 && path[root.size()] == '/';
}


// One interface's a{sv}: the contract property as a string, if present.
static int read_certificate_string(sd_bus_message *m, std::string &pem, bool &found)
{
    int r = sd_bus_message_enter_container(m, 'a', "{sv}");
    if(r < 0)
        return r;
    while((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0)
    {
        const char *name = nullptr;
        if((r = sd_bus_message_read_basic(m, 's', &name)) < 0)
            return r;
        const char *contents = nullptr;
        if((r = sd_bus_message_peek_type(m, nullptr, &contents)) < 0)
            return r;
        if(std::strcmp(name, contract::kTruststoreProperty) == 0 && std::strcmp(contents, "s") == 0)
        {
            const char *v = nullptr;
            if((r = sd_bus_message_read(m, "v", "s", &v)) < 0)
                return r;
            pem = v ? v : "";
            found = true;
        }
        else if((r = sd_bus_message_skip(m, "v")) < 0)
            return r;
        if((r = sd_bus_message_exit_container(m)) < 0) // e
            return r;
    }
    if(r < 0)
        return r;
    return sd_bus_message_exit_container(m); // a{sv}
}


bool parse_truststore_reply(sd_bus_message *reply, const Config &config, std::vector<TrustCertificate> &out, std::string &error)
{
    std::vector<TrustCertificate> found;
    int r = sd_bus_message_enter_container(reply, 'a', "{oa{sa{sv}}}");
    while(r >= 0)
    {
        r = sd_bus_message_enter_container(reply, 'e', "oa{sa{sv}}");
        if(r <= 0)
            break;
        const char *path = nullptr;
        if((r = sd_bus_message_read_basic(reply, 'o', &path)) < 0)
            break;
        if((r = sd_bus_message_enter_container(reply, 'a', "{sa{sv}}")) < 0)
            break;
        TrustCertificate cert;
        bool has_pem = false;
        while((r = sd_bus_message_enter_container(reply, 'e', "sa{sv}")) > 0)
        {
            const char *interface = nullptr;
            if((r = sd_bus_message_read_basic(reply, 's', &interface)) < 0)
                break;
            if(std::strcmp(interface, contract::kTruststoreInterface) == 0)
                r = read_certificate_string(reply, cert.pem, has_pem);
            else
                r = sd_bus_message_skip(reply, "a{sv}");
            if(r >= 0)
                r = sd_bus_message_exit_container(reply); // e
            if(r < 0)
                break;
        }
        if(r >= 0)
            r = sd_bus_message_exit_container(reply); // a{sa{sv}}
        if(r < 0)
            break;
        if((r = sd_bus_message_exit_container(reply)) < 0) // e
            break;
        if(has_pem && !cert.pem.empty() && under(path, config.truststore_path))
        {
            cert.path = path;
            found.push_back(std::move(cert));
        }
    }
    if(r >= 0)
        r = sd_bus_message_exit_container(reply);
    if(r < 0)
    {
        error = std::string("cannot parse GetManagedObjects reply: ") + std::strerror(-r);
        return false;
    }
    out = std::move(found);
    return true;
}


std::string content_hash(const std::string &text)
{
    uint64_t h = 1469598103934665603ULL;
    for(const unsigned char c : text)
    {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char hex[kHashDigits + 1];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(h));
    return hex;
}


// read(2) rather than a stream: a filebuf turns a read error into end of file, so a failed read would look like a
// short file. O_NONBLOCK: a FIFO planted under the bundle name must not block the event loop in open().
bool read_file(const std::string &path, std::string &text)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if(fd < 0)
        return false;
    struct stat st = {};
    const bool stated = ::fstat(fd, &st) == 0;
    if(!stated || !S_ISREG(st.st_mode))
    {
        const int err = stated ? EINVAL : errno;
        ::close(fd);
        errno = err;
        return false;
    }
    std::string all;
    std::array<char, 4096> buffer{};
    for(;;)
    {
        const ssize_t n = ::read(fd, buffer.data(), buffer.size());
        if(n > 0)
            all.append(buffer.data(), static_cast<size_t>(n));
        else if(n == 0)
            break;
        else if(errno != EINTR)
        {
            const int err = errno;
            ::close(fd);
            errno = err;
            return false;
        }
    }
    ::close(fd);
    text = std::move(all);
    return true;
}


static bool write_atomically(const std::string &dir, const std::string &path, const std::string &text, std::string &error)
{
    std::string tmp = dir + "/.trust-XXXXXX";
    const int fd = ::mkostemp(tmp.data(), O_CLOEXEC);
    if(fd < 0)
    {
        error = "bundle_dir " + dir + ": cannot create a file: " + std::strerror(errno);
        return false;
    }
    int err = ::fchmod(fd, 0644) == 0 ? 0 : errno;
    for(size_t done = 0; err == 0 && done < text.size();)
    {
        const ssize_t n = ::write(fd, text.data() + done, text.size() - done);
        if(n > 0)
            done += static_cast<size_t>(n);
        else if(n == 0)
            err = EIO;
        else if(errno != EINTR)
            err = errno;
    }
    if(::close(fd) != 0 && err == 0)
        err = errno;
    if(err == 0 && ::rename(tmp.c_str(), path.c_str()) != 0)
        err = errno;
    if(err != 0)
    {
        error = "bundle " + path + ": " + std::strerror(err);
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}


// A name only write_trust_bundle gives: the prefix, the hex digits of content_hash, the suffix.
static bool is_bundle_name(const std::string &name)
{
    const size_t p = sizeof kBundlePrefix - 1;
    const size_t s = sizeof kBundleSuffix - 1;
    if(name.size() != p + kHashDigits + s || name.compare(0, p, kBundlePrefix) != 0 || name.compare(p + kHashDigits, s, kBundleSuffix) != 0)
        return false;
    return std::all_of(name.begin() + p, name.begin() + p + kHashDigits, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}


// Remove earlier bundles except the current one and those the runner may still read. Only names the writer gives are
// touched: anything else in bundle_dir belongs to someone else.
static void remove_stale(const std::string &dir, const std::string &current, const std::vector<std::string> &keep)
{
    DIR *d = ::opendir(dir.c_str());
    if(!d)
        return;
    while(const dirent *e = ::readdir(d))
    {
        const std::string name = e->d_name;
        if(!is_bundle_name(name))
            continue;
        const std::string path = dir + "/" + name;
        if(path == current || std::find(keep.begin(), keep.end(), path) != keep.end())
            continue;
        ::unlink(path.c_str());
    }
    ::closedir(d);
}


TrustBundle write_trust_bundle(std::vector<TrustCertificate> certificates, const Config &config, const std::vector<std::string> &keep)
{
    TrustBundle out;
    out.certificates = certificates.size();
    if(certificates.empty())
    {
        remove_stale(config.bundle_dir, std::string(), keep); // a deleted CA's file does not outlive it
        return out;
    }
    std::sort(certificates.begin(), certificates.end(), [](const TrustCertificate &a, const TrustCertificate &b) { return a.path < b.path; });
    std::string text;
    for(const auto &c : certificates)
    {
        text += c.pem;
        if(text.back() != '\n')
            text += '\n';
    }
    if(::mkdir(config.bundle_dir.c_str(), 0755) != 0 && errno != EEXIST)
    {
        out.error = "bundle_dir " + config.bundle_dir + ": " + std::strerror(errno);
        return out;
    }
    const std::string path = config.bundle_dir + "/" + kBundlePrefix + content_hash(text) + kBundleSuffix;
    // The name is a 64-bit FNV hash, not collision resistant: an existing file is used only when its bytes match.
    if(std::string existing; !read_file(path, existing) || existing != text)
    {
        if(!write_atomically(config.bundle_dir, path, text, out.error))
            return out;
    }
    remove_stale(config.bundle_dir, path, keep);
    out.path = path;
    return out;
}


void prune_trust_bundles(const Config &config, const std::string &current)
{
    remove_stale(config.bundle_dir, current, {});
}


TrustDecision decide_trust(std::vector<TrustCertificate> certificates, const std::string &read_error, const Config &config, const std::string &bundle, std::vector<std::string> bundles_in_use,
    bool runner_idle)
{
    TrustDecision d;
    d.bundles_in_use = std::move(bundles_in_use);
    if(!read_error.empty() && !bundle.empty())
    {
        d.run = true;
        d.keep = true;
        d.bundle = bundle;
        return d;
    }
    // With every apply handled, the runner reads nothing but the current bundle; before that, any it was handed.
    if(runner_idle)
        d.bundles_in_use.assign(bundle.empty() ? 0 : 1, bundle);
    if(!read_error.empty())
    {
        d.reason = "Truststore " + config.truststore_busname + " " + config.truststore_path + " unavailable: " + read_error;
        return d;
    }
    // Without a certificate the current bundle is not used again: libnst reads it only when an instance starts, so
    // with the runner idle nothing reads it any more and its file goes now (an empty store is not read again).
    if(certificates.empty() && runner_idle)
        d.bundles_in_use.clear();
    TrustBundle b = write_trust_bundle(std::move(certificates), config, d.bundles_in_use);
    if(!b.error.empty())
    {
        d.reason = "trust bundle: " + b.error;
        return d;
    }
    if(b.path.empty())
    {
        d.wait_for_store = true;
        d.reason = config.truststore_busname.empty() || config.truststore_path.empty()
                     ? std::string("no certificate authority for the quic:// collector: no Truststore configured (truststore_busname and truststore_path are not set)")
                     : "no certificate authority for the quic:// collector: no certificate in the Truststore " + config.truststore_path;
        return d;
    }
    d.run = true;
    d.bundle = b.path;
    d.certificates = b.certificates;
    if(std::find(d.bundles_in_use.begin(), d.bundles_in_use.end(), d.bundle) == d.bundles_in_use.end())
        d.bundles_in_use.push_back(d.bundle);
    return d;
}
}
