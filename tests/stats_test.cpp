/* stats_test.cpp - host tests for kext/Source/diag/Stats.hpp per-CPU aggregation. */
#include <stdio.h>
#include <string.h>

#include "../kext/Source/diag/Stats.hpp"

using namespace amdhv::stats;

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main()
{
    static_assert(sizeof(CpuCounters) % 64 == 0, "per-CPU stats stay cacheline aligned");
    static_assert(kNumBlocks == 257, "one overflow block");

    CHECK(fieldIndexOf(offsetof(AMDHVStats, vmRuns)) == 16);
    CHECK(fieldIndexOf(offsetof(AMDHVStats, vmExits)) == 17);
    CHECK(fieldIndexOf(offsetof(AMDHVStats, vmLapicMmioTmrDiv)) == 36);
    CHECK(fieldIndexOf(offsetof(AMDHVStats, vmInternalContinues)) == 37);
    CHECK(fieldIndexOf(offsetof(AMDHVStats, vmNptGuardDrops)) == 38);
    CHECK(fieldIndexOf(offsetof(AMDHVStats, logLevel)) == 14);

    CpuCounters blocks[kNumBlocks] = {};
    AMDHVStats base = {};
    base.logLevel = 3;
    base.logBytesTotal = 123;
    base.vmEventInjLast = 0x800000ecull;

    addAt(&blocks[0], fieldIndexOf(offsetof(AMDHVStats, vmRuns)), 5);
    addAt(&blocks[0], fieldIndexOf(offsetof(AMDHVStats, vmExits)), 12);
    addAt(&blocks[3], fieldIndexOf(offsetof(AMDHVStats, vmRuns)), 2);
    addAt(&blocks[3], fieldIndexOf(offsetof(AMDHVStats, vmLapicMmioNpf)), 7);
    addAt(&blocks[kMaxCpus], fieldIndexOf(offsetof(AMDHVStats, vmNptFaults)), 4);
    /* A negative write to a monotonic page counter wraps through two's complement and sums back. */
    addAt(&blocks[2], fieldIndexOf(offsetof(AMDHVStats, vmPagesMapped)), 10);
    addAt(&blocks[2], fieldIndexOf(offsetof(AMDHVStats, vmPagesMapped)), -3);

    AMDHVStats out;
    aggregate(base, blocks, kNumBlocks, &out);
    CHECK(out.logLevel == 3);
    CHECK(out.logBytesTotal == 123);
    CHECK(out.vmEventInjLast == 0x800000ecull);
    CHECK(out.vmRuns == 7);
    CHECK(out.vmExits == 12);
    CHECK(out.vmNptFaults == 4);
    CHECK(out.vmLapicMmioNpf == 7);
    CHECK(out.vmPagesMapped == 7);
    CHECK(out.vmFpuMismatches == 0);
    CHECK(sizeof(AMDHVStats) == 111 * sizeof(uint64_t));

    if (fails) { printf("stats_test: %d FAILED\n", fails); return 1; }
    printf("stats_test: OK\n");
    return 0;
}
