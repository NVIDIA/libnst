// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>
#include <utility>
#include <vector>
#include "nst_api.h"

struct nst_device
{
    explicit nst_device(nst::Device *device)
        : impl(device)
    {
    }

    nst::Device *impl;
};

struct nst_context
{
    explicit nst_context(nst::NstPtr nst)
        : impl(std::move(nst))
    {
    }

    nst::NstPtr impl;
    std::vector<std::unique_ptr<nst_device>> devices;
};

struct nst_reading
{
    explicit nst_reading(nst::Reading *reading)
        : impl(reading)
    {
    }

    nst::Reading *impl;
};

struct nst_snapshot
{
    explicit nst_snapshot(nst::Snapshot *snapshot)
        : impl(snapshot)
    {
    }

    nst::Snapshot *impl;
};

struct nst_schema_database
{
    explicit nst_schema_database(std::shared_ptr<const nst::SchemaDatabase> database)
        : impl(std::move(database))
    {
    }

    std::shared_ptr<const nst::SchemaDatabase> impl;
};
