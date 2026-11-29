// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#include "outputs/systemd_notify.hpp"
#include <systemd/sd-daemon.h>

namespace nst::openbmc
{
void notify_ready()
{
    sd_notify(0, "READY=1");
}
void notify_status(const std::string &text)
{
    sd_notify(0, ("STATUS=" + text).c_str());
}
void notify_stopping()
{
    sd_notify(0, "STOPPING=1");
}
unsigned long long watchdog_interval_usec()
{
    if(uint64_t usec = 0; sd_watchdog_enabled(0, &usec) > 0 && usec > 0)
        return usec / 2;
    return 0;
}
void notify_watchdog()
{
    sd_notify(0, "WATCHDOG=1");
}
}
