// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "NvmlClient.h"
#include <nvml.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace nstoscope
{

bool NvmlError::IsNotSupported() const noexcept
{
    return mCode == NVML_ERROR_NOT_SUPPORTED;
}

namespace
{

[[noreturn]] void Throw(nvmlReturn_t rc, const std::string &context)
{
    std::ostringstream os;
    os << context << ": " << nvmlErrorString(rc) << " (" << static_cast<int>(rc) << ")";
    throw NvmlError(static_cast<int>(rc), os.str());
}

void Check(nvmlReturn_t rc, const std::string &context)
{
    if(rc != NVML_SUCCESS)
    {
        Throw(rc, context);
    }
}

const char *ArchitectureName(nvmlDeviceArchitecture_t arch)
{
    switch(arch)
    {
    case NVML_DEVICE_ARCH_KEPLER:
        return "Kepler";
    case NVML_DEVICE_ARCH_MAXWELL:
        return "Maxwell";
    case NVML_DEVICE_ARCH_PASCAL:
        return "Pascal";
    case NVML_DEVICE_ARCH_VOLTA:
        return "Volta";
    case NVML_DEVICE_ARCH_TURING:
        return "Turing";
    case NVML_DEVICE_ARCH_AMPERE:
        return "Ampere";
    case NVML_DEVICE_ARCH_ADA:
        return "Ada";
    case NVML_DEVICE_ARCH_HOPPER:
        return "Hopper";
    case NVML_DEVICE_ARCH_BLACKWELL:
        return "Blackwell";
    case NVML_DEVICE_ARCH_T23X:
        return "Orin";
    default:
        return "Unknown";
    }
}

} // namespace

struct NvmlClient::Impl
{
    bool initialized = false;
    std::vector<nvmlDevice_t> handles;

    ~Impl()
    {
        if(initialized)
        {
            // No exceptions out of dtor; ignore shutdown failures (best-effort).
            nvmlShutdown();
        }
    }

    nvmlDevice_t HandleFor(uint32_t index)
    {
        if(index >= handles.size())
        {
            throw std::out_of_range("NvmlClient: gpu index " + std::to_string(index) + " >= count " + std::to_string(handles.size()));
        }
        return handles[index];
    }
};

NvmlClient::NvmlClient()
{
    mImpl = std::make_unique<Impl>();
    Check(nvmlInit_v2(), "nvmlInit_v2");
    mImpl->initialized = true;

    uint32_t count = 0;
    Check(nvmlDeviceGetCount_v2(&count), "nvmlDeviceGetCount_v2");
    mImpl->handles.resize(count);
    for(uint32_t i = 0; i < count; ++i)
    {
        Check(nvmlDeviceGetHandleByIndex_v2(i, &mImpl->handles[i]), "nvmlDeviceGetHandleByIndex_v2(" + std::to_string(i) + ")");
    }
}

// NVML shutdown is handled by Impl's destructor (see above), which also covers
// the case where this object's constructor throws after nvmlInit_v2() succeeds.
NvmlClient::~NvmlClient() = default;

uint32_t NvmlClient::DeviceGetCount()
{
    return static_cast<uint32_t>(mImpl->handles.size());
}

GpuInfo NvmlClient::GetGpuInfo(uint32_t index)
{
    GpuInfo info;
    info.index = index;
    auto handle = mImpl->HandleFor(index);

    char uuidBuf[NVML_DEVICE_UUID_V2_BUFFER_SIZE]{};
    if(nvmlDeviceGetUUID(handle, uuidBuf, sizeof(uuidBuf)) == NVML_SUCCESS)
    {
        info.uuid = uuidBuf;
    }

    char nameBuf[NVML_DEVICE_NAME_V2_BUFFER_SIZE]{};
    if(nvmlDeviceGetName(handle, nameBuf, sizeof(nameBuf)) == NVML_SUCCESS)
    {
        info.name = nameBuf;
    }

    char vbiosBuf[NVML_DEVICE_VBIOS_VERSION_BUFFER_SIZE]{};
    if(nvmlDeviceGetVbiosVersion(handle, vbiosBuf, sizeof(vbiosBuf)) == NVML_SUCCESS)
    {
        info.serial = vbiosBuf;
    }

    nvmlDeviceArchitecture_t architecture;
    if(nvmlDeviceGetArchitecture(handle, &architecture) == NVML_SUCCESS)
    {
        info.modelVersion = ArchitectureName(architecture);
    }

    char inforomBuf[NVML_DEVICE_INFOROM_VERSION_BUFFER_SIZE]{};
    if(nvmlDeviceGetInforomImageVersion(handle, inforomBuf, sizeof(inforomBuf)) == NVML_SUCCESS)
    {
        info.hwRevision = inforomBuf;
    }

    return info;
}

uint32_t NvmlClient::DeviceGetUtilizationGpuPct(uint32_t index)
{
    nvmlUtilization_t util{};
    Check(nvmlDeviceGetUtilizationRates(mImpl->HandleFor(index), &util), "nvmlDeviceGetUtilizationRates(gpu=" + std::to_string(index) + ")");
    return util.gpu;
}

uint32_t NvmlClient::DeviceGetPowerUsageMilliwatts(uint32_t index)
{
    uint32_t mw = 0;
    Check(nvmlDeviceGetPowerUsage(mImpl->HandleFor(index), &mw), "nvmlDeviceGetPowerUsage(gpu=" + std::to_string(index) + ")");
    return mw;
}

uint32_t NvmlClient::DeviceGetTemperatureCelsius(uint32_t index)
{
    uint32_t c = 0;
    Check(nvmlDeviceGetTemperature(mImpl->HandleFor(index), NVML_TEMPERATURE_GPU, &c), "nvmlDeviceGetTemperature(gpu=" + std::to_string(index) + ")");
    return c;
}

std::vector<GpuInfo> NvmlClient::Enumerate()
{
    std::vector<GpuInfo> infos;
    infos.reserve(mImpl->handles.size());
    for(uint32_t i = 0; i < mImpl->handles.size(); ++i)
    {
        infos.push_back(GetGpuInfo(i));
    }
    return infos;
}

} // namespace nstoscope
