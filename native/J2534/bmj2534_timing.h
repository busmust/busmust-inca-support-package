#pragma once
#include <cstdint>
#include <windows.h>
struct ProviderCanTimingV1 {
    uint32_t size,version,nominalBitrate,dataBitrate,nominalSample,dataSample;
};
static_assert(sizeof(ProviderCanTimingV1)==24,"Timing ABI size");
extern "C" int32_t WINAPI J2534ExtConfigureCanTimingV1(uint32_t channel,uint32_t phases,ProviderCanTimingV1* timing);
