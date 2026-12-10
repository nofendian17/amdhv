/* vm_target_policy_test.cpp - host tests for kext/Source/policy/VmTargetPolicy.hpp.
 *
 * xnu hands a task trap the raw `hv_task_target` pointer it stored when the trap was entered. That
 * pointer can be freed by tVmDestroy, or by task teardown on exit()/exec(), before the trap runs.
 * A trap must therefore re-resolve the task's *current* target and must never dereference the
 * captured one. Teardown, in turn, must wait for the traps that already hold the VM. These tests
 * pin both rules; the old code broke both (vmPin(vm) used the captured pointer, cbTaskDestroy
 * freed without waiting).
 */
#include <stdio.h>

#include "../kext/Source/policy/VmTargetPolicy.hpp"

using namespace amdhv::vmtarget;

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main()
{
    int a = 0, b = 0;
    void *live  = &a;
    void *stale = &b;   /* a pointer xnu captured before teardown */

    /* A healthy association: pin resolves to the current target. */
    CHECK(resolveTarget(live, nullptr) == live);
    CHECK(mayPin(resolveTarget(live, nullptr), false));

    /* The bug: after teardown the slot is empty, but the trap still holds the pointer xnu passed.
     * It must resolve to nothing -- not to the stale pointer, which may already be freed. */
    CHECK(resolveTarget(nullptr, stale) == nullptr);
    CHECK(!mayPin(resolveTarget(nullptr, stale), false));

    /* A target teardown has claimed is refused even while it is still current. */
    CHECK(!mayPin(resolveTarget(live, stale), true));

    /* tVmDestroy may claim only the current, idle association. */
    CHECK(mayClaimDestroy(live, false, false, 0));
    CHECK(!mayClaimDestroy(nullptr, false, false, 0));   /* already destroyed */
    CHECK(!mayClaimDestroy(live, true, false, 0));       /* already claimed */
    CHECK(!mayClaimDestroy(live, false, true, 0));       /* a vCPU is still bound */
    CHECK(!mayClaimDestroy(live, false, false, 1));      /* a trap is in flight */

    /* Task teardown claims the slot, then waits for every in-flight trap. */
    CHECK(!teardownCanFree(true, 1));
    CHECK(teardownCanFree(true, 0));
    CHECK(!teardownCanFree(false, 0));                   /* not claimed yet */

    /* Per-vCPU pin: a thread trap may pin only the vCPU still bound in its VM slot
     * and not claimed by destroy/teardown; teardown frees it only once the last
     * pinned trap has released (the thread-trap analogue of inFlight above). */
    CHECK(mayPinVcpu(true, false));
    CHECK(!mayPinVcpu(false, false));                    /* slot no longer holds this vCPU */
    CHECK(!mayPinVcpu(true, true));                      /* destroy/teardown claimed it */
    CHECK(!vcpuTeardownCanFree(true, 1));
    CHECK(vcpuTeardownCanFree(true, 0));
    CHECK(!vcpuTeardownCanFree(false, 0));               /* not claimed yet */

    if (fails) { printf("vm_target_policy_test: %d FAILED\n", fails); return 1; }
    printf("vm_target_policy_test: OK\n");
    return 0;
}
