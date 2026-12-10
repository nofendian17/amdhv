/*
 * VmTargetPolicy.hpp - the rules for a task trap's VM association.
 *
 * xnu hands every task trap the raw `hv_task_target` pointer it stored when the trap was entered.
 * That pointer can be freed by tVmDestroy, or by task teardown on exit()/exec(), before the trap
 * runs. The only safe association is the one the task holds *now*, read under the target lock
 * (hv_get_task_target()). `captured` is accepted so each call site is explicit about what it must
 * not use. Teardown sets `dying` and then waits for the traps that already hold the VM.
 *
 * Kept free of kernel headers so the ordering can be tested on any host
 * (tests/vm_target_policy_test.cpp).
 */
#ifndef AMDHV_VM_TARGET_POLICY_HPP
#define AMDHV_VM_TARGET_POLICY_HPP

namespace amdhv {
namespace vmtarget {

/* The target a trap must use: the current one, never the pointer xnu captured for the trap. */
static inline void *resolveTarget(void *current, void *captured)
{
    (void)captured;                 /* deliberately ignored: it may already be freed */
    return current;
}

/* A trap may hold the VM only while it is the current target and no teardown has claimed it. */
static inline bool mayPin(const void *current, bool dying)
{
    return current != nullptr && !dying;
}

/* tVmDestroy claims the association only when it is current, unclaimed, idle and has no vCPU. */
static inline bool mayClaimDestroy(const void *current, bool dying, bool vcpusLeft, int inFlight)
{
    return current != nullptr && !dying && !vcpusLeft && inFlight == 0;
}

/* cbTaskDestroy sets `dying`, then waits until every in-flight trap has unpinned. */
static inline bool teardownCanFree(bool dying, int inFlight)
{
    return dying && inFlight == 0;
}

/* A thread trap may pin its vCPU only while the VM slot still holds that exact
 * vCPU and destroy/teardown has not claimed it. The pin itself is taken under
 * the VM lock in the front end; this is the predicate it applies there. */
static inline bool mayPinVcpu(bool isCurrentSlot, bool dying)
{
    return isCurrentSlot && !dying;
}

/* vCPU teardown (tVcpuDestroy, task destroy) sets `dying`, kicks any run, then
 * waits until every trap that pinned the vCPU has released it before freeing. */
static inline bool vcpuTeardownCanFree(bool dying, int refs)
{
    return dying && refs <= 0;
}

} // namespace vmtarget
} // namespace amdhv

#endif /* AMDHV_VM_TARGET_POLICY_HPP */
