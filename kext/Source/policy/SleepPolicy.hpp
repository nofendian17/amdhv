/*
 * SleepPolicy.hpp - the state rules for an S3/S4 sleep with live VMs.
 *
 * Kept free of kernel headers so the ordering can be tested on any host
 * (tests/sleep_policy_test.cpp). The two rules that matter:
 *
 *  1. "suspended" must be set *before* the CPUs are taken out of SVM mode. A vCPU that is between its
 *     last check and VMRUN would otherwise re-enable EFER.SVME (ensureThisCpu) behind the suspend and
 *     enter the guest while the system is powering down.
 *  2. The processor's cached copy of a VMCB is lost when power is removed, so every clean bit is
 *     stale after a resume. An epoch that changes on suspend and resume lets each vCPU notice without
 *     walking a list of VMs from the power-management callback.
 */
#ifndef AMDHV_SLEEP_POLICY_HPP
#define AMDHV_SLEEP_POLICY_HPP

#include <stdint.h>

namespace amdhv {
namespace svm {

/** VmRun may enter the guest only when no sleep is in progress and every usable CPU has SVM on. */
static inline bool canEnterGuest(bool suspended, uint32_t activeCpus, uint32_t usableCpus)
{
    return !suspended && activeCpus > 0 && activeCpus == usableCpus;
}

/** A VMCB built before the sleep must be reloaded in full after it. */
static inline bool needsReload(uint64_t vcpuEpoch, uint64_t sleepEpoch)
{
    return vcpuEpoch != sleepEpoch;
}

/*
 * What a vCPU thread inside run() should do about a sleep in progress. Returning an error is
 * fatal to the client (the framework tears the VM down), so the thread waits inside
 * hv_vcpu_run for the resume instead. A kick still ends the wait so hv_vcpu_interrupt and
 * hv_vcpu_destroy stay responsive; a kick that lands while suspended is reported to the client
 * as a timeslice exit, exactly like a kick that arrives at any other point in the run loop.
 */
enum class SuspendWait { NotSuspended, Wait, KickedOut };

static inline SuspendWait suspendWait(bool suspended, bool kickRequested)
{
    if (!suspended)
        return SuspendWait::NotSuspended;
    return kickRequested ? SuspendWait::KickedOut : SuspendWait::Wait;
}

/** Atomically consume one pending vCPU kick when returning a timeslice. */
static inline bool consumeKick(volatile uint32_t &kick)
{
    return __atomic_exchange_n(&kick, 0, __ATOMIC_ACQ_REL) != 0;
}

/** First step of a suspend: refuse new guest entries, then tear the CPUs down. Idempotent, because the
 * power-management notification and the kernel's hv_suspend() callback both report the same event. */
static inline void beginSuspend(volatile bool &suspended, uint64_t &epoch)
{
    if (!__atomic_exchange_n(&suspended, true, __ATOMIC_ACQ_REL))
        __atomic_add_fetch(&epoch, 1, __ATOMIC_RELEASE);
}

/** The system is coming back but the CPUs are not re-enabled yet: only the epoch moves. */
static inline void noteWake(uint64_t &epoch)
{
    __atomic_add_fetch(&epoch, 1, __ATOMIC_RELEASE);
}

/** Last step of a resume, after every usable CPU has SVM on again (or the attempt has finished). */
static inline void endResume(volatile bool &suspended, uint64_t &epoch)
{
    if (__atomic_exchange_n(&suspended, false, __ATOMIC_ACQ_REL))
        __atomic_add_fetch(&epoch, 1, __ATOMIC_RELEASE);
}

} // namespace svm
} // namespace amdhv

#endif /* AMDHV_SLEEP_POLICY_HPP */
