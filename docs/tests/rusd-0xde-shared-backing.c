// Measures the facts the 0xde test asserts against, from the release's own headers.
// Run: gcc -I tmp/ogkm-620.85.02/src/common/sdk/nvidia/inc rusd-0xde-shared-backing.c -o tmp/rusd_size_check && ./tmp/rusd_size_check
#include <stdio.h>
#include <stddef.h>
#include "nvtypes.h"
#include "class/cl00de.h"
#include "ctrl/ctrl2080/ctrl2080internal.h"

int main(void) {
    printf("NV00DE_SHARED_DATA %zu\n", sizeof(NV00DE_SHARED_DATA));
    printf("POLL_CLOCK %d PERF %d MEMORY %d POWER %d THERMAL %d PCI %d FAN %d PROC_UTIL %d\n",
           NV00DE_RUSD_POLL_CLOCK, NV00DE_RUSD_POLL_PERF, NV00DE_RUSD_POLL_MEMORY,
           NV00DE_RUSD_POLL_POWER, NV00DE_RUSD_POLL_THERMAL, NV00DE_RUSD_POLL_PCI,
           NV00DE_RUSD_POLL_FAN, NV00DE_RUSD_POLL_PROC_UTIL);
    printf("INIT_PARAMS %zu POLL_PARAMS %zu\n",
           sizeof(NV2080_CTRL_INTERNAL_INIT_USER_SHARED_DATA_PARAMS),
           sizeof(NV2080_CTRL_INTERNAL_USER_SHARED_DATA_SET_DATA_POLL_PARAMS));
    printf("offset avgPowerUsage %zu instPowerUsage %zu temperatures %zu clkThrottle %zu pstate %zu\n",
           offsetof(NV00DE_SHARED_DATA, avgPowerUsage),
           offsetof(NV00DE_SHARED_DATA, instPowerUsage),
           offsetof(NV00DE_SHARED_DATA, temperatures),
           offsetof(NV00DE_SHARED_DATA, clkThrottleInfo),
           offsetof(NV00DE_SHARED_DATA, perfCurrentPstate));
    return 0;
}
