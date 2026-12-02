// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#pragma once

// A fake libnst_gateway C API for the runner tests, substituted at link
// time: the test target compiles runner/gateway_runner.cpp against this
// implementation instead of nst_gateway. It records every call and returns
// scripted statuses, and lets a test end the "workers" so wait() returns.

#include <nst_gateway.h>
#include <string>
#include <string_view>
#include <vector>

namespace fake
{
/** Forget calls, scripts and instances. Call at the start of every test. */
void reset();
/** Make the named function (e.g. "start", "set_output_uri") return this status on its next call. */
void script(const std::string &function, nst_gateway_status_t status);
/** Make the named function sleep this long on its next call: a worker stuck inside the library. */
void block(const std::string &function, int milliseconds);
/** Text returned by get_last_error for the live instance. */
void set_last_error(std::string_view text);
/** Make wait() return with this status, as if the workers ended on their own. */
void end_workers(nst_gateway_status_t status);

/** Function names in call order, e.g. {"create","set_log_callback","set_output_uri",...}. */
std::vector<std::string> calls(); // a copy taken under the fake's lock
/** Number of live (created, not destroyed) instances. */
int live_instances();
/** Arguments of the last call of each setter, for assertions. */
std::string last_output_uri();
std::string last_tcp_input();
std::string last_udp_host();
uint16_t last_udp_port();
std::string last_ca_path();
std::string last_client_certificate_path();
int last_quic_mode();
}
