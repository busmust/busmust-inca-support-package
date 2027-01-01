#pragma once
#include "bmj2534.h"
#include <cstddef>

namespace bmj {
using U05=unsigned long;
#pragma pack(push,1)
struct Resources05 { U05 connector, count; U05* list; };
struct Message05 {
    U05 protocol, handle, status, flags, timestamp, length, extra;
    unsigned char* data;
    U05 capacity;
};
#pragma pack(pop)
static_assert(sizeof(Resources05)==8+sizeof(void*),"Resources ABI");
static_assert(offsetof(Message05,data)==28 && sizeof(Message05)==32+sizeof(void*),"Message ABI");
}
