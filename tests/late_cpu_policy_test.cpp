/* late_cpu_policy_test.cpp - host tests for kext/Source/policy/LateCpuPolicy.hpp. */
#include <stdio.h>

#include "../kext/Source/policy/LateCpuPolicy.hpp"

using namespace amdhv::svm;

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main()
{
    /* Only a CPU_ACTIVE event for an in-range CPU is handled. */
    CHECK(lateCpuEventIsTarget(true, 0, 64));
    CHECK(lateCpuEventIsTarget(true, 63, 64));
    CHECK(!lateCpuEventIsTarget(false, 3, 64));      /* CPU_BOOT_REQUESTED, CPU_BOOTED, ... */
    CHECK(!lateCpuEventIsTarget(true, 64, 64));

    /* Allocate for a usable late CPU when SVM was enabled, but not after teardown. */
    CHECK(lateCpuShouldAllocate(true, false, false));
    CHECK(!lateCpuShouldAllocate(true, false, true));
    CHECK(!lateCpuShouldAllocate(true, true, false));
    CHECK(!lateCpuShouldAllocate(false, false, false));

    /* Enable only when SVM is wanted and neither sleep nor teardown is active. A late CPU
     * that comes online while suspended is probed and allocated but left disabled for wake. */
    CHECK(lateCpuShouldEnable(true, false, false));
    CHECK(!lateCpuShouldEnable(false, false, false));  /* probe-only or disableAll() */
    CHECK(!lateCpuShouldEnable(true, true, false));    /* suspended */
    CHECK(!lateCpuShouldEnable(true, false, true));    /* disableAll() */
    CHECK(!lateCpuShouldEnable(true, true, true));

    if (fails) { printf("late_cpu_policy_test: %d FAILED\n", fails); return 1; }
    printf("late_cpu_policy_test: OK\n");
    return 0;
}
