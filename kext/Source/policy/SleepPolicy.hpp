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

/*
 * HLT intercept with a latched STI shadow (SVM VMCB intState bit 0). The instruction did not
 * retire, so the shadow can persist across exits. If a valid external interrupt is pending and
 * IF is enabled, AMDHV can safely complete HLT and requeue the event; otherwise return the HLT
 * exit to userspace (never spin in-kernel).
 */
enum class HltShadowAction : uint8_t { None, ReinjectExtInt, ReturnToClient };

static inline HltShadowAction hltShadowAction(uint32_t savedEventInj, uint32_t intState, uint64_t rflags)
{
    if ((intState & 1u) == 0)
        return HltShadowAction::None;
    const bool extIntPending = (savedEventInj & (1u << 31)) && (((savedEventInj >> 8) & 7) == 0);
    const bool ifEnabled = (rflags & 0x200ull) != 0;
    if (extIntPending && ifEnabled)
        return HltShadowAction::ReinjectExtInt;
    return HltShadowAction::ReturnToClient;
}

/*
 * Host-side backoff for repeated shadowed HLT returns from one vCPU. The S3 wake storm this
 * guards against only exists after a suspend/resume cycle (the sleep epoch has moved); on a
 * fresh boot returning HLT to userspace must stay lock- and sleep-free like v0.7.2. After a
 * wake, a normal idle guest still exits HLT at the timer rate (milliseconds apart), so only a
 * rapid same-vCPU return pays the 1ms backoff.
 */
enum class HltShadowBackoff : uint8_t { None, Backoff };

static constexpr uint64_t kHltShadowBackoffNs = 1000000ull; /* 1 ms */

static inline HltShadowBackoff hltShadowBackoff(bool postWake, bool havePrevious,
                                                uint64_t previousNs, uint64_t nowNs)
{
    if (!postWake || !havePrevious || nowNs < previousNs)
        return HltShadowBackoff::None;
    return (nowNs - previousNs) < kHltShadowBackoffNs
        ? HltShadowBackoff::Backoff : HltShadowBackoff::None;
}

/*
 * What a vCPU that cannot enter the guest should do. The error return is fatal to the
 * client, so only a real teardown (SVM stopped or never enabled) may produce None:
 * a sleep in progress means wait, and a resume that has not reached every usable CPU
 * yet means park and retry the rescan, never fail the guest.
 */
enum class CpuWait { None, Suspended, Rescan };

static inline CpuWait cpuWait(bool suspended, bool wantEnabled, bool stopping)
{
    if (suspended)
        return CpuWait::Suspended;
    if (wantEnabled && !stopping)
        return CpuWait::Rescan;
    return CpuWait::None;
}

/*
 * The root-domain messages a priority client can receive, in Apple's order
 * (IOPMrootDomain.cpp: tellChangeDown, tellChangeUp, tellNoChangeDown).
 */
enum class PmEvent : uint8_t {
    CanSleep,
    WillSleep,
    WillNotSleep,
    WillPowerOn,
    HasPoweredOn,
    WillPowerOff,
    WillRestart,
    PagingOff,
    Other,
};

enum class PmAction : uint8_t { None, Suspend, Cancel, NoteWake, Resume };

/**
 * Map an Apple PM message to the one action the SVM layer takes. `suspended` is the
 * state after the earlier messages of this cycle.
 *
 * The sequences this encodes:
 *  - WillSleep can arrive twice for one sleep (IOServicePM) -> the second is a no-op;
 *  - WillNotSleep is only sent on a vetoed idle sleep, when nothing was torn down;
 *  - WillPowerOn precedes HasPoweredOn on a wake and on a post-WillSleep idle cancel;
 *  - HasPoweredOn also balances a cancelled sleep, so it resumes only when a suspend
 *    is outstanding;
 *  - shutdown/restart/paging do not touch the sleep state machine: the provider's
 *    stop() owns that teardown.
 */
static inline PmAction pmAction(PmEvent event, bool suspended)
{
    switch (event) {
    case PmEvent::WillSleep:    return suspended ? PmAction::None : PmAction::Suspend;
    case PmEvent::WillNotSleep: return suspended ? PmAction::Cancel : PmAction::None;
    case PmEvent::WillPowerOn:  return suspended ? PmAction::NoteWake : PmAction::None;
    case PmEvent::HasPoweredOn: return suspended ? PmAction::Resume : PmAction::None;
    case PmEvent::CanSleep:
    case PmEvent::WillPowerOff:
    case PmEvent::WillRestart:
    case PmEvent::PagingOff:
    case PmEvent::Other:
    default:                    return PmAction::None;
    }
}

/** First step of a suspend: refuse new guest entries, then tear the CPUs down. Idempotent, because the
 * power-management notification and the kernel's hv_suspend() callback both report the same event.
 * Returns true only on the first transition (caller should snapshot pre-sleep state once). */
static inline bool beginSuspend(volatile bool &suspended, uint64_t &epoch)
{
    if (__atomic_exchange_n(&suspended, true, __ATOMIC_ACQ_REL))
        return false;
    __atomic_add_fetch(&epoch, 1, __ATOMIC_RELEASE);
    return true;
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
