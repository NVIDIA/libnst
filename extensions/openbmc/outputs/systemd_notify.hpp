// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>

namespace nst::openbmc
{
void notify_ready();
void notify_status(const std::string &text);
void notify_stopping();
/** Microseconds between WATCHDOG=1 pings when systemd asks for them, else 0. */
unsigned long long watchdog_interval_usec();
void notify_watchdog();
}
