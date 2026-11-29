// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include "nst_api.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if(size == 0)
        return 0;

    std::string url(reinterpret_cast<const char *>(data), size);

    auto nst = nst::Nst::Create();
    if(!nst)
        return 0;

    try
    {
        nst->SetConfig(nst::ConfigKey::ENDPOINT_URL, url);
    }
    catch(const std::exception &)
    {
    }

    return 0;
}
