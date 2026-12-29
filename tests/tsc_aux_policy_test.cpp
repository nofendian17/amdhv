/* tsc_aux_policy_test.cpp - host tests for kext/Source/policy/TscAuxPolicy.hpp. */
#include <stdio.h>

#include "TscAuxPolicy.hpp"

using namespace amdhv::tscaux;

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main()
{
    CHECK(fromMsr(0) == 0);
    CHECK(fromMsr(0xFFFFFFFF12345678ull) == 0x12345678u);   /* IA32_TSC_AUX is 32 bits */
    CHECK(fromMsr(0x100000000ull) == 0);

    /* macOS leaves TSC_AUX at 0 and the guest starts at 0: no WRMSR on entry. */
    CHECK(!needsSwap(0, 0));
    CHECK(!needsSwap(7, 7));
    CHECK(needsSwap(0, 1));
    CHECK(needsSwap(0xdeadbeefu, 0));

    /* Common case: unchanged 0 through the run: nothing to update or restore. */
    {
        RestorePlan p = planRestore(0, 0, 0);
        CHECK(p.guest == 0 && !p.updateGuest && !p.restoreHost);
    }
    /* Guest changed TSC_AUX natively from 0 to 5, host is 0: shadow holds 5, host restored. */
    {
        RestorePlan p = planRestore(5, 0, 0);
        CHECK(p.guest == 5 && p.updateGuest && p.restoreHost);
    }
    /* Host value was 9, guest before 9, guest changed it to 0: update shadow, restore host. */
    {
        RestorePlan p = planRestore(0, 9, 9);
        CHECK(p.guest == 0 && p.updateGuest && p.restoreHost);
    }
    /* Host 9, guest 0 was swapped in, guest wrote 9 itself: shadow updates to 9, host already right. */
    {
        RestorePlan p = planRestore(9, 9, 0);
        CHECK(p.guest == 9 && p.updateGuest && !p.restoreHost);
    }
    /* Host 9, guest 3 swapped in, guest did not touch it: no shadow update, host restored. */
    {
        RestorePlan p = planRestore(3, 9, 3);
        CHECK(p.guest == 3 && !p.updateGuest && p.restoreHost);
    }
    /* Host 9, guest 9: no swap needed, guest unchanged: nothing to do. */
    {
        RestorePlan p = planRestore(9, 9, 9);
        CHECK(p.guest == 9 && !p.updateGuest && !p.restoreHost);
    }

    if (fails) { printf("tsc_aux_policy_test: %d FAILED\n", fails); return 1; }
    printf("tsc_aux_policy_test: OK\n");
    return 0;
}
