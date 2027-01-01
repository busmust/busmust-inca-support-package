#pragma once
#include "bmj2534_v0500.h"

namespace bmj {
// The endpoint keeps its legacy ABI. This table contains the adapters that
// call the selected, independently loadable 05.00 provider.
FARPROC compatibility05Function(size_t index);
}
