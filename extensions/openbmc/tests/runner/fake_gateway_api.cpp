// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#include "fake_gateway_api.hpp"
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>

struct nst_gateway_context
{
    bool started = false;
};


struct FakeState
{
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::string> calls;
    std::map<std::string, nst_gateway_status_t, std::less<>> script;
    std::map<std::string, int, std::less<>> block_ms; // the named function sleeps this long on its next call (a stuck worker)
    std::string last_error;
    int live = 0;
    bool workers_ended = false;
    bool stop_requested = false;
    nst_gateway_status_t wait_status = NST_GATEWAY_STATUS_OK;
    std::string output_uri;
    std::string tcp_input;
    std::string udp_host;
    std::string ca_path;
    std::string client_certificate_path;
    uint16_t udp_port = 0;
    int quic_mode = -1;
};


static FakeState &state()
{
    static FakeState value;
    return value;
}


static nst_gateway_status_t take(const char *fn)
{
    int block = 0;
    nst_gateway_status_t status = NST_GATEWAY_STATUS_OK;
    {
        std::scoped_lock lock(state().mutex);
        state().calls.emplace_back(fn);
        const auto b = state().block_ms.find(fn);
        if(b != state().block_ms.end())
        {
            block = b->second;
            state().block_ms.erase(b);
        }
        const auto it = state().script.find(fn);
        if(it != state().script.end())
        {
            status = it->second;
            state().script.erase(it);
        }
    }
    if(block > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(block)); // outside the lock: the test keeps observing
    return status;
}


namespace fake
{
void reset()
{
    std::scoped_lock lock(state().mutex);
    state().calls.clear();
    state().script.clear();
    state().block_ms.clear();
    state().last_error.clear();
    state().live = 0;
    state().workers_ended = false;
    state().stop_requested = false;
    state().wait_status = NST_GATEWAY_STATUS_OK;
    state().output_uri.clear();
    state().tcp_input.clear();
    state().udp_host.clear();
    state().ca_path.clear();
    state().client_certificate_path.clear();
    state().udp_port = 0;
    state().quic_mode = -1;
}
void script(const std::string &function, nst_gateway_status_t status)
{
    std::scoped_lock lock(state().mutex);
    state().script[function] = status;
}
void block(const std::string &function, int milliseconds)
{
    std::scoped_lock lock(state().mutex);
    state().block_ms[function] = milliseconds;
}
void set_last_error(std::string_view text)
{
    std::scoped_lock lock(state().mutex);
    state().last_error = text;
}
void end_workers(nst_gateway_status_t status)
{
    {
        std::scoped_lock lock(state().mutex);
        state().workers_ended = true;
        state().wait_status = status;
    }
    state().cv.notify_all();
}
std::vector<std::string> calls()
{
    std::scoped_lock lock(state().mutex); // the wait thread appends while a test reads: copy under the lock
    return state().calls;
}
int live_instances()
{
    std::scoped_lock lock(state().mutex);
    return state().live;
}
std::string last_output_uri()
{
    std::scoped_lock lock(state().mutex);
    return state().output_uri;
}
std::string last_tcp_input()
{
    std::scoped_lock lock(state().mutex);
    return state().tcp_input;
}
std::string last_udp_host()
{
    std::scoped_lock lock(state().mutex);
    return state().udp_host;
}
uint16_t last_udp_port()
{
    std::scoped_lock lock(state().mutex);
    return state().udp_port;
}
std::string last_ca_path()
{
    std::scoped_lock lock(state().mutex);
    return state().ca_path;
}
std::string last_client_certificate_path()
{
    std::scoped_lock lock(state().mutex);
    return state().client_certificate_path;
}
int last_quic_mode()
{
    std::scoped_lock lock(state().mutex);
    return state().quic_mode;
}
}


extern "C"
{
    char const *nst_gateway_status_string(nst_gateway_status_t status)
    {
        switch(status)
        {
        case NST_GATEWAY_STATUS_OK:
            return "ok";
        case NST_GATEWAY_STATUS_INVALID_ARGUMENT:
            return "invalid argument";
        case NST_GATEWAY_STATUS_INVALID_STATE:
            return "invalid state";
        case NST_GATEWAY_STATUS_BUFFER_TOO_SMALL:
            return "buffer too small";
        case NST_GATEWAY_STATUS_OUT_OF_MEMORY:
            return "out of memory";
        case NST_GATEWAY_STATUS_RUNTIME_ERROR:
            return "runtime error";
        default:
            return "unknown error";
        }
    }

    nst_gateway_status_t nst_gateway_create(nst_gateway_t **out)
    {
        if(const auto st = take("create"); st != NST_GATEWAY_STATUS_OK)
        {
            *out = nullptr;
            return st;
        }
        *out = std::make_unique<nst_gateway_context>().release();
        std::scoped_lock lock(state().mutex);
        ++state().live;
        state().workers_ended = false;
        state().stop_requested = false;
        return NST_GATEWAY_STATUS_OK;
    }

    void nst_gateway_destroy(nst_gateway_t *g)
    {
        take("destroy");
        if(g)
        {
            const std::unique_ptr<nst_gateway_context> owner(g);
            std::scoped_lock lock(state().mutex);
            --state().live;
        }
    }

    nst_gateway_status_t nst_gateway_set_output_uri(nst_gateway_t *, char const *uri)
    {
        {
            std::scoped_lock lock(state().mutex);
            state().output_uri = uri ? uri : "";
        }
        return take("set_output_uri");
    }
    nst_gateway_status_t nst_gateway_set_quic_mode(nst_gateway_t *, nst_gateway_quic_mode_t mode)
    {
        {
            std::scoped_lock lock(state().mutex);
            state().quic_mode = mode;
        }
        return take("set_quic_mode");
    }
    nst_gateway_status_t nst_gateway_set_system_uuid(nst_gateway_t *, uint8_t const *)
    {
        return take("set_system_uuid");
    }
    nst_gateway_status_t nst_gateway_set_quic_tls(nst_gateway_t *, char const *ca, char const *client_certificate, char const *, char const *)
    {
        {
            std::scoped_lock lock(state().mutex);
            state().ca_path = ca ? ca : "";
            state().client_certificate_path = client_certificate ? client_certificate : "";
        }
        return take("set_quic_tls");
    }
    nst_gateway_status_t nst_gateway_add_input(nst_gateway_t *, char const *host, uint16_t port)
    {
        {
            std::scoped_lock lock(state().mutex);
            state().udp_host = host ? host : "";
            state().udp_port = port;
        }
        return take("add_input");
    }
    nst_gateway_status_t nst_gateway_set_udp_receive_buffer_size(nst_gateway_t *, uint32_t)
    {
        return take("set_udp_receive_buffer_size");
    }
    nst_gateway_status_t nst_gateway_add_tcp_input(nst_gateway_t *, char const *uri)
    {
        {
            std::scoped_lock lock(state().mutex);
            state().tcp_input = uri ? uri : "";
        }
        return take("add_tcp_input");
    }
    nst_gateway_status_t nst_gateway_set_log_callback(nst_gateway_t *, nst_gateway_log_callback_t cb, void *user) // NOSONAR cpp:S5205: implements the public C API callback signature
    {
        const auto st = take("set_log_callback");
        if(cb)
            cb(user, "fake library says hello");
        return st;
    }
    nst_gateway_status_t nst_gateway_start(nst_gateway_t *g)
    {
        const auto st = take("start");
        if(st == NST_GATEWAY_STATUS_OK && g)
            g->started = true;
        return st;
    }
    nst_gateway_status_t nst_gateway_stop(nst_gateway_t *)
    {
        const auto st = take("stop");
        {
            std::scoped_lock lock(state().mutex);
            state().stop_requested = true;
        }
        state().cv.notify_all();
        return st;
    }
    nst_gateway_status_t nst_gateway_wait(nst_gateway_t *)
    {
        if(const auto scripted = take("wait"); scripted != NST_GATEWAY_STATUS_OK)
            return scripted; // a scripted immediate wait failure, for tests of the instance-ended path
        std::unique_lock lock(state().mutex);
        state().cv.wait(lock, [] { return state().stop_requested || state().workers_ended; });
        return state().workers_ended ? state().wait_status : NST_GATEWAY_STATUS_OK;
    }
    nst_gateway_status_t nst_gateway_dispatch_cached_manifest(nst_gateway_t *)
    {
        return take("dispatch_cached_manifest");
    }
    nst_gateway_status_t nst_gateway_get_last_error(nst_gateway_t const *, char *buffer, size_t size, size_t *required)
    {
        std::scoped_lock lock(state().mutex);
        const size_t need = state().last_error.size() + 1;
        if(required)
            *required = need;
        if(state().last_error.empty())
            return NST_GATEWAY_STATUS_OK; // no detail: runner falls back to the status string
        if(!buffer || size < need)
            return NST_GATEWAY_STATUS_BUFFER_TOO_SMALL;
        std::memcpy(buffer, state().last_error.c_str(), need);
        return NST_GATEWAY_STATUS_OK;
    }
#ifdef NST_ENABLE_STATISTICS
    nst_gateway_status_t nst_gateway_get_statistics_counter(nst_gateway_t const *, StatisticsCounter, uint64_t *v)
    {
        if(v)
            *v = 0;
        return take("get_statistics_counter");
    }
    nst_gateway_status_t nst_gateway_reset_statistics_counter(nst_gateway_t *, StatisticsCounter)
    {
        return take("reset_statistics_counter");
    }
    nst_gateway_status_t nst_gateway_reset_statistics(nst_gateway_t *)
    {
        return take("reset_statistics");
    }
#endif
}
