// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <catch2/catch_test_macros.hpp>
#include <nvml.h>
#include <string>
#include "NvmlClient.h"
#include "NvmlInterface.h"

using nstoscope::NvmlClient;
using nstoscope::NvmlError;

TEST_CASE("NvmlError carries code and what(), and IsNotSupported only fires on 3", "[nvml]")
{
    NvmlError generic(NVML_ERROR_TIMEOUT, "timeout while reading");
    CHECK(generic.Code() == NVML_ERROR_TIMEOUT);
    CHECK(std::string(generic.what()).find("timeout") != std::string::npos);
    CHECK_FALSE(generic.IsNotSupported());

    NvmlError ns(NVML_ERROR_NOT_SUPPORTED, "feature unsupported");
    CHECK(ns.Code() == NVML_ERROR_NOT_SUPPORTED);
    CHECK(ns.IsNotSupported());

    NvmlError driver(NVML_ERROR_DRIVER_NOT_LOADED, "driver missing");
    CHECK_FALSE(driver.IsNotSupported());
}

TEST_CASE("NvmlClient construction either succeeds or surfaces a typed NvmlError", "[nvml]")
{
    // The unit test environment is the build container with the NVML stub
    // library and no real driver. Construction is expected to fail with
    // NVML_ERROR_DRIVER_NOT_LOADED. If a future test runner happens to have
    // a real driver, succeeding is also fine -- the goal is to walk the
    // Check()/Throw() path either way.
    try
    {
        NvmlClient client;
        SUCCEED("NvmlClient constructed (driver present)");
        CHECK_NOTHROW(client.DeviceGetCount());
    }
    catch(const NvmlError &e)
    {
        // Expected on driver-less CI runners.
        CHECK(e.Code() != NVML_SUCCESS);
        const std::string what = e.what();
        CHECK_FALSE(what.empty());
        // Message should include the symbolic NVML error name.
        CHECK(what.find("(") != std::string::npos);
    }
}
