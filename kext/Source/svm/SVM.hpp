/*
 * SVM.hpp - AMD-V (SVM) capability probing and per-CPU enable/disable.
 */
#ifndef AMDHV_SVM_HPP
#define AMDHV_SVM_HPP

#include "../../../include/AMDHVShared.h"

namespace amdhv {
namespace svm {

/*
 * Reads CPUID, VM_CR and EFER on every logical CPU and fills `out`. Read-only.
 * The readMsrs=false variant skips the MSR reads (the BIOS-disabled/locked flags
 * then read as 0); it only exists to bisect a boot crash by passing false from a
 * modified caller.
 */
void probe(AMDHVInfo *out, bool readMsrs);

/*
 * Sets EFER.SVME and VM_HSAVE_PA on every CPU where SVM is supported and not
 * disabled by the BIOS. Returns the number of CPUs that were enabled.
 * Must be preceded by probe().
 */
uint32_t enableAll();

/* Undoes enableAll() and frees the host save areas. Safe to call when nothing is enabled. */
void disableAll();

/*
 * Sleep support. suspend() turns SVM off on all CPUs but keeps the host save
 * areas; resume() turns it back on. Both are no-ops when SVM was never enabled.
 *
 * suspend() marks the system suspended *before* the rendezvous, so no vCPU can
 * enter the guest (or re-enable EFER.SVME in ensureThisCpu()) while the CPUs are
 * being taken out of SVM mode.
 */
void     suspend();
uint32_t resume();

/*
 * True while a sleep is in progress: suspend() has turned SVM off and resume() (or
 * cancelSuspend()) has not finished. VmRun uses it to tell "the host is asleep, wait for
 * the resume" from "SVM failed to enable, report an error to the client".
 */
bool isSuspended();

/*
 * SVM was enabled (or a sleep started while it was enabled) and has not been stopped:
 * a vCPU that cannot enter the guest because the CPU set is incomplete should park and
 * retry a rescan instead of returning a fatal error to its client.
 */
bool wantEnabled();
/* disableAll() has published a teardown: no new guest entries, do not park. */
bool stopping();
/* Experimental: complete shadow-latched HLT exits (no pending event) instead of returning to VZ. */
bool wakeNudge();

/*
 * Park a vCPU thread on an XNU event instead of polling while SVM is suspended.
 * `kickRequested` is the vCPU's atomic kick flag. Returns false only when the wait
 * lock could not be allocated, so the caller can keep a timed-wait fallback.
 * wakeSuspendWaiters() is called by resume/cancel/disable and by a kick.
 */
bool waitWhileSuspended(volatile uint32_t *kickRequested);
void wakeSuspendWaiters();

/*
 * The sleep was cancelled after suspend() (the PM layer sends kIOMessageSystemWillNotSleep).
 * Turn SVM back on and end the suspended state so vCPUs waiting in run() continue. No-op
 * when no suspend is in progress.
 */
uint32_t cancelSuspend();

/*
 * The kernel's hv_suspend()/hv_resume() callbacks. hv_suspend() runs on the
 * boot CPU after the other CPUs are off and the APIC is shut down, so these
 * only move the sleep state: no rendezvous, no MSR writes, no logging. The
 * power-management notification (AMDHV.cpp) does the actual teardown while
 * every CPU is still up.
 */
void noteSuspend();
void noteResume();

/*
 * Wall-clock timeline across S3 (boot-arg amdhv_tsc_wall=1). captureWallClock()
 * brackets the calendar time at the PM suspend/wake notifications, where the RTC
 * is safe to read; applyWallSleep() adds the measured sleep to the TSC repair.
 * Both are no-ops without the boot-arg.
 */
void captureWallClock();
void applyWallSleep();

/*
 * Changes whenever the hardware state a VMCB described may be gone (suspend,
 * resume). A vCPU that sees a different value marks every clean bit dirty and
 * flushes its TLB before the next VMRUN.
 */
uint64_t sleepEpoch();
uint64_t hostTscLoss();

/*
 * Reads EFER and VM_HSAVE_PA back on every CPU and checks they hold what
 * enableAll() wrote. Mismatches are logged. Returns false when SVM is not
 * active. Fills *ok with the number of CPUs that match and *total with the
 * number of CPUs checked.
 */
bool verifyAll(uint32_t *ok, uint32_t *total);

uint32_t activeCpuCount();

/*
 * True while SVM is on in every CPU that supports it (not suspended, not
 * disabled). Cheap and lock-free: VmRun calls it with interrupts disabled,
 * right before VMRUN. Interrupts being off is what makes it race-free: the
 * suspend/disable rendezvous cannot complete without this CPU.
 */
bool activeOnAllUsable();

/*
 * For VmRun, on the CPU it is about to VMRUN on, with interrupts off. VMRUN's first instruction here is CLGI, which is #UD (a
 * kernel panic) when EFER.SVME is clear on this CPU; activeOnAllUsable() only counts what enableAll() did and cannot see a
 * CPU whose EFER changed afterwards. This reads EFER and VM_HSAVE_PA on this CPU and, if either is not what enableAll() set,
 * writes it back (the same writes as enableAll(), from the same save area).
 *   0: both were right    1: something was wrong and has been restored    -1: this CPU cannot run SVM, do not VMRUN
 *   -2: this CPU was not known to the SVM code yet: turn interrupts on, rescan() and try again
 *   -3: the system is suspending; do not touch the MSRs
 * No logging (interrupts are off); the caller logs a 1 after it has turned them on again.
 */
int ensureThisCpu();      /* also -2: this CPU was not known when SVM was enabled (rescan() and look again) */

/* How many times ensureThisCpu() had to restore something. */
uint32_t healedCount();

/*
 * The CPUs are counted once, when the kext starts. On macOS 26 the other cores are not online yet at that moment (a Ryzen 9 5900X showed "cpus=1"), so
 * SVM was turned on for CPU 0 only and a VM thread on any other CPU stopped with "SVM cannot be used on cpu N". rescan() asks every CPU that is online now,
 * probes the ones it has not seen and, if enableAll() turned SVM on before, gives them a host save area and turns it on there too.
 * Thread context only, no spinlock and no page-table lock held (it allocates and runs a rendezvous, every call). Do not call it on a hot path. Returns how many CPUs were newly enabled.
 */
uint32_t rescan();

/* The CPUs the SVM code knows about, and how many of them can use SVM (what rescan() keeps up to date). */
uint32_t cpuCount();
uint32_t usableCpuCount();
/* Minimum CPUID ASID count across CPUs allowed to execute guests; includes host ASID 0. */
uint32_t commonAsidCount();
/* Minimum CPUID-reported NPT guest-physical address width across usable CPUs; zero if unknown. */
uint32_t guestPhysAddrBits();

} // namespace svm
} // namespace amdhv

#endif /* AMDHV_SVM_HPP */
