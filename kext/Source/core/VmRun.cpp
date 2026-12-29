/*
 * VmRun.cpp - the vCPU run loop and the exit-code classification it needs.
 * Split verbatim out of Vm.cpp; no behaviour change.
 */
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>

#include "KernelDecls.hpp"
#include "Frontend.hpp"
#include "HvRuntimeControl.hpp"
#include "Asid.hpp"
#include "MsrMap.hpp"
#include "RipAdvance.hpp"
#include "RunDeadline.hpp"
#include "SleepPolicy.hpp"
#include "TlbPolicy.hpp"
#include "TscAuxPolicy.hpp"
#include "X86.hpp"
#include "Log.hpp"
#include "SVM.hpp"
#include "Vm.hpp"
#include "ApicMmio.hpp"
#include "ApicExitInfo.hpp"

using namespace amdhv;
using namespace amdhv::vmcb;


namespace {

const uint64_t kTimesliceNs = 10ull * 1000 * 1000;   /* return to userland at least every ~10 ms */
const unsigned kExcGeneralProtection = 13;

/* Zeroed 576-byte XSAVE header (XSTATE_BV = 0, XCOMP_BV = 0, MXCSR = 0x1F80) used to architecturally
 * reset extra guest XCR0 components (e.g. AVX-512 on lazy-AVX-512 macOS threads) before restoring a
 * narrower host XCR0. With XSTATE_BV = 0 and XCOMP_BV = 0, XRSTOR only reads the header (512..575)
 * for high components, and setting MXCSR = 0x1F80 keeps it safe even if AVX/SSE were ever masked. */
struct alignas(64) ZeroXsaveHeader {
    uint8_t bytes[amdhv::fpu::kHeaderEnd];
};
static_assert(alignof(ZeroXsaveHeader) == 64, "XRSTOR requires 64-byte alignment");
constexpr ZeroXsaveHeader makeZeroXsaveHeader()
{
    ZeroXsaveHeader h = {};
    h.bytes[amdhv::fpu::kMxcsrOffset]     = static_cast<uint8_t>(amdhv::fpu::kMxcsrDefault & 0xFFu);
    h.bytes[amdhv::fpu::kMxcsrOffset + 1] = static_cast<uint8_t>((amdhv::fpu::kMxcsrDefault >> 8) & 0xFFu);
    return h;
}
constexpr ZeroXsaveHeader kZeroXsave = makeZeroXsaveHeader();

uint64_t gLastVmOnCpu[AMDHV_MAX_CPUS];

void flushPredictorsOnVmSwitch(int cpu, uint64_t vmId)
{
    if (cpu >= 0 && cpu < AMDHV_MAX_CPUS) {
        if (gLastVmOnCpu[cpu] == vmId)
            return;
        gLastVmOnCpu[cpu] = vmId;
    }
    amdhv_wrmsr(amdhv::msr::MSR_PRED_CMD, amdhv::msr::PRED_CMD_IBPB);
}


/**
 * @brief Map an SVM exit code to the framework exit reason.
 *
 * @param code Instruction bytes.
 *
 * @return The uint32_t result.
 */
static uint32_t classify(uint64_t code)
{
    switch (code) {
    case EXIT_HLT:      return AMDHV_EXIT_HLT;
    case EXIT_IOIO:     return AMDHV_EXIT_IO;
    case EXIT_CPUID:    return AMDHV_EXIT_CPUID;
    case EXIT_MSR:      return AMDHV_EXIT_MSR;
    case EXIT_NPF:      return AMDHV_EXIT_NPF;
    case EXIT_SHUTDOWN: return AMDHV_EXIT_SHUTDOWN;
    case EXIT_VMMCALL:  return AMDHV_EXIT_VMMCALL;
    case EXIT_INVALID:  return AMDHV_EXIT_INVALID;
    default:            return AMDHV_EXIT_UNHANDLED;
    }
}

} // namespace

IOReturn com_amdhv_AMDHVVm::run(bool skipInstruction, AMDHVExit *out, uint64_t deadline)
{
    IOLockLock(fLock);
    IOReturn rc = runLocked(skipInstruction, out, deadline);
    IOLockUnlock(fLock);
    return rc;
}

/* Caller holds fLock; it may be dropped and reacquired around sleeps, rescans and lazy faults. */
IOReturn com_amdhv_AMDHVVm::runLocked(bool skipInstruction, AMDHVExit *out, uint64_t deadline)
{
    IOReturn rc = kIOReturnSuccess;
    Vmcb *v = (Vmcb *)fVmcb.va;

    AMDHV_STAT_INC(vmRuns);

    /* --- Phase 1: pre-run bookkeeping (skip instruction / first-run trace) --- */
    if (skipInstruction) {
        if (fHaveNextRip && v->control.nextRip)
            v->save.rip = v->control.nextRip;
        else
            AMDHV_WARN("VmRun: skip requested but the last exit has no next_rip, RIP unchanged");
    }
    fHaveNextRip = false;

    if (fFirstRun) {
        fFirstRun = false;
        /* A wrong VMCB here shows up as VMEXIT_INVALID, anything worse as a panic: leave a trail. */
        AMDHV_SYNC("vCPU %u: first VMRUN, rip=0x%llx cs.base=0x%llx efer=0x%llx cr0=0x%llx space=%u", fIndex,
                 (unsigned long long)v->save.rip, (unsigned long long)v->save.cs.base,
                 (unsigned long long)v->save.efer, (unsigned long long)v->save.cr0, fSpace);
    }

    /*
     * --- Phase 2: power/sleep epoch reload ---
     * Power was removed since this VMCB was last used: the processor's cached copy of every clean
     * group is gone, and so are its TLB entries. Reload the VMCB in full and flush the ASID. The
     * epoch is checked on every run() entry; a resume that happens while this call is already in
     * the loop stops the loop through activeOnAllUsable().
     */
    const uint64_t sleepEpoch = svm::sleepEpoch();
    if (amdhv::svm::needsReload(fSleepEpoch, sleepEpoch)) {
        fSleepEpoch = sleepEpoch;
        fVmcs.markAllDirty();
        fVmcs.compensateHostTscLoss(svm::hostTscLoss());
        __atomic_store_n(&fForceTlbFlush, 1, __ATOMIC_RELEASE);
    }

    /* --- Phase 3: apply VMCS controls/event injection before entering the run loop --- */
    fVmcs.applyControls();      /* controls and event injection the client set through the VMCS */

    uint64_t sliceAbs = 0;
    nanoseconds_to_absolutetime(kTimesliceNs, &sliceAbs);
    const uint64_t sliceDeadline = amdhv::run::stopTime(mach_absolute_time() + sliceAbs, deadline);
    /*
     * A client deadline (hv_vcpu_run_until) can only shorten the slice. When it is what ends the run, the
     * exit reason is the VMX preemption-timer reason, which is what an Intel client sees when the timer
     * fires; a slice that ends on its own is still reported as an external interrupt, as before.
     */
    const bool deadlineIsStop = deadline != 0 && sliceDeadline == deadline;
    uint64_t code = 0;
    bool timeslice = false;
    uint32_t syntheticReason = 0;       /* VMX exit reason to report instead of an external interrupt (TPR below threshold) */
    /*
     * An event waiting to go in (the client's injection, or one whose delivery a host interrupt cut short) when we
     * leave without having run the guest long enough to deliver it. It goes back to the client as IDT-vectoring
     * information; dropping it loses the interrupt (the client believes it was delivered).
     */
    uint32_t carryInfo = 0, carryErr = 0;
    auto takePendingEvent = [&]() {
        if (v->control.eventInj & (1u << 31)) {
            carryInfo = v->control.eventInj;
            carryErr  = v->control.eventInjErr;
            v->control.eventInj    = 0;
            v->control.eventInjErr = 0;
        }
    };
    auto reinjectInterruptedEvent = [&]() {
        if (v->control.exitIntInfo & (1u << 31)) {
            v->control.eventInj    = v->control.exitIntInfo;
            v->control.eventInjErr = v->control.exitIntInfoErr;
        }
    };
    auto stepOverMsrInstruction = [&]() {
        v->save.rip  = v->control.nextRip ? v->control.nextRip
                                  : amdhv::rip::advanceRip(v->save.rip, v->control.insnLen);
        fHaveNextRip = false;
    };
    auto injectGeneralProtection = [&]() {
        using namespace amdhv::vmx;
        bool software = false;
        v->control.eventInj    = eventInjFromVmx(INTR_VALID | (INTR_HW_EXC << 8) | INTR_ERRCODE | kExcGeneralProtection,
                                                 &software);
        v->control.eventInjErr = 0;
    };

    /*
     * An event the client injected must be delivered before the run is cut short, as on Intel: the entry delivers it,
     * and only then can an external-interrupt exit (hv_vcpu_interrupt, the time slice) happen. A client may not look at
     * IDT-vectoring information on such an exit (Parallels does not) and would take the event for delivered, so
     * handing it back is the last resort. `deferrals` bounds how often the exit is put off for it.
     */
    unsigned deferrals = 0;
    auto injectionWaiting = [&]() { return (v->control.eventInj & (1u << 31)) != 0 && deferrals < 16; };

    bool rescanned  = false;          /* CPUs that came online after the kext started: look for them once per run */
    bool needRescan = false;

    for (;;) {
        /*
         * A sleep is in progress. Returning an error here is fatal to the client: the framework
         * tears the VM down when hv_vcpu_run fails, so a guest that was running when the host
         * slept never came back. Wait for the resume instead -- that is the same stall the thread
         * already sees while the system is powered down, just visible as a long run. Drop fLock
         * so a teardown or the PM callback is not blocked on us, and still honour a kick so
         * hv_vcpu_interrupt/hv_vcpu_destroy can end the wait.
         */
        if (svm::suspendWait(svm::isSuspended(), __atomic_load_n(&fKick, __ATOMIC_ACQUIRE) != 0) !=
            svm::SuspendWait::NotSuspended) {
            IOLockUnlock(fLock);
            if (!svm::waitWhileSuspended(&fKick)) {
                /* Defensive fallback if the event lock could not be allocated at probe time. */
                while (svm::suspendWait(svm::isSuspended(), __atomic_load_n(&fKick, __ATOMIC_ACQUIRE) != 0) ==
                       svm::SuspendWait::Wait)
                    IOSleep(20);
            }
            IOLockLock(fLock);
            if (svm::suspendWait(svm::isSuspended(), __atomic_load_n(&fKick, __ATOMIC_ACQUIRE) != 0) ==
                svm::SuspendWait::KickedOut) {    /* still asleep, but the client kicked this vCPU */
                /* One kick is one exit: without this the still-set flag made the next run exit
                 * again immediately, so a kicked vCPU spun on timeslice exits until the resume. */
                svm::consumeKick(fKick);
                timeslice = true;
                takePendingEvent();
                break;
            }
            AMDHV_STAT_INC(vmInternalContinues);
            continue;                        /* the resume finished: re-check and run */
        }
        if (needRescan) {             /* outside the page-table lock and with interrupts on: it runs a rendezvous and may allocate */
            needRescan = false;
            /* Deadlock guard: rescan() takes gRescanLock and does mp_rendezvous_no_intrs, which needs every
             * CPU to be able to service interrupts. Another CPU spinning on fLock at raised IPL would wedge it.
             * Drop fLock around the rendezvous; the VMCB page itself doesn't move, so just re-acquire. */
            IOLockUnlock(fLock);
            svm::rescan();
            IOLockLock(fLock);
        }
        if (__atomic_load_n(&fKick, __ATOMIC_ACQUIRE)) {                  /* hv_vcpu_interrupt from another thread */
            if (injectionWaiting()) {
                deferrals++;          /* enter first; the flag stays set and ends the run right after the delivery */
            } else {
                __atomic_store_n(&fKick, 0, __ATOMIC_RELAXED);
                timeslice = true;
                takePendingEvent();
                break;
            }
        }
        /* A run_until deadline that has already passed: report it, do not enter the guest. */
        if (deadline != 0 && amdhv::run::expired(mach_absolute_time(), deadline) && !injectionWaiting()) {
            timeslice = true;
            syntheticReason = amdhv::vmx::VMX_PREEMPTION_TIMER;
            takePendingEvent();
            break;
        }
        /*
         * The page tables must not change while this vCPU is inside the guest: hold them for reading from here until the
         * exit has been looked at (a VmMap/VmUnmap/VmProtect on another thread waits for this, after kicking us out).
         */
        struct NptReadGuard {
            IORWLock *l;
            explicit NptReadGuard(IORWLock *x) : l(x) { IORWLockRead(l); }
            ~NptReadGuard()
            {
                if (l)
                    IORWLockUnlock(l);
            }
            void release()
            {
                if (l) {
                    IORWLockUnlock(l);
                    l = nullptr;
                }
            }
        } nptGuard(fShared->rw());
        if (__atomic_load_n(&fKick, __ATOMIC_ACQUIRE) && !injectionWaiting()) {     /* a kick that came in while we waited for the page tables */
            __atomic_store_n(&fKick, 0, __ATOMIC_RELAXED);
            timeslice = true;
            takePendingEvent();
            break;
        }

        v->control.exitCode = 0;
        /* clean bits are maintained by VmcsState: set after a successful VMRUN, cleared on every write */

        uint64_t hostCr2;
        __asm__ volatile("movq %%cr2, %0" : "=r"(hostCr2));   /* guest page faults can overwrite it */

        /* Interrupts off from here until the exit has been looked at. See activeOnAllUsable(). */
        int ints = ml_set_interrupts_enabled(0);
        __atomic_store_n(&fRunCpu, cpu_number(), __ATOMIC_RELEASE);               /* interrupts are off: the thread cannot move before VMRUN */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&fKick, __ATOMIC_ACQUIRE) && !injectionWaiting()) {   /* a kick that arrived before fRunCpu was visible */
            __atomic_store_n(&fRunCpu, -1, __ATOMIC_RELEASE);
            ml_set_interrupts_enabled(ints);
            AMDHV_STAT_INC(vmInternalContinues);
            continue;
        }
        if (!svm::activeOnAllUsable() && !rescanned) {
            __atomic_store_n(&fRunCpu, -1, __ATOMIC_RELEASE);
            ml_set_interrupts_enabled(ints);
            rescanned  = true;
            needRescan = true;
            AMDHV_STAT_INC(vmInternalContinues);
            continue;
        }
        if (!svm::activeOnAllUsable()) {
            __atomic_store_n(&fRunCpu, -1, __ATOMIC_RELEASE);
            ml_set_interrupts_enabled(ints);
            const svm::CpuWait wait = svm::cpuWait(svm::isSuspended(), svm::wantEnabled(), svm::stopping());
            if (wait == svm::CpuWait::Suspended) {
                AMDHV_STAT_INC(vmInternalContinues);
                continue;                     /* the top of the loop waits for the resume */
            }
            if (wait == svm::CpuWait::Rescan) {
                /*
                 * The resume has not put every usable CPU back yet, or a CPU appeared late.
                 * Returning an error here is fatal to the client (the framework tears the VM
                 * down), so park this vCPU and retry the rescan instead; a kick still ends
                 * the park so hv_vcpu_interrupt/hv_vcpu_destroy stay responsive.
                 */
                if (__atomic_load_n(&fKick, __ATOMIC_ACQUIRE)) {
                    __atomic_store_n(&fKick, 0, __ATOMIC_RELAXED);
                    timeslice = true;
                    takePendingEvent();
                    break;
                }
                rescanned  = false;
                needRescan = true;
                IOSleep(10);
                AMDHV_STAT_INC(vmInternalContinues);
                continue;
            }
            AMDHV_ERR("VmRun: SVM was turned off under us, not entering the guest");
            rc = kIOReturnNotReady;
            break;
        }

        /* activeOnAllUsable() counts what enableAll() did; this looks at THIS cpu's EFER, because CLGI without SVME is a #UD panic. */
        const int runCpu = __atomic_load_n(&fRunCpu, __ATOMIC_ACQUIRE);
        const int svmFix = svm::ensureThisCpu();
        if (svmFix == -2 && !rescanned) {     /* this CPU was not online when SVM was switched on */
            __atomic_store_n(&fRunCpu, -1, __ATOMIC_RELEASE);
            ml_set_interrupts_enabled(ints);
            rescanned  = true;
            needRescan = true;
            AMDHV_INFO("VmRun: cpu %d was not known to the SVM code, rescanning", runCpu);
            AMDHV_STAT_INC(vmInternalContinues);
            continue;
        }
        if (svmFix == -3) {                   /* a suspend started between the check and here */
            __atomic_store_n(&fRunCpu, -1, __ATOMIC_RELEASE);
            ml_set_interrupts_enabled(ints);
            AMDHV_STAT_INC(vmInternalContinues);
            continue;                         /* the top of the loop waits for the resume */
        }
        if (svmFix < 0) {
            __atomic_store_n(&fRunCpu, -1, __ATOMIC_RELEASE);
            ml_set_interrupts_enabled(ints);
            AMDHV_ERR("VmRun: SVM cannot be used on cpu %d (ensure returned %d), not entering the guest", runCpu, svmFix);
            rc = kIOReturnNotReady;
            break;
        }

        /* A full suspend+resume can complete while this thread is frozen, so the epoch checked at
         * run() entry is stale here. Re-read it with interrupts off: clean bits and TLB entries
         * cached before the power removal must not be trusted by the VMRUN below. */
        const uint64_t epochNow = svm::sleepEpoch();
        const uint64_t hostTscLoss = svm::hostTscLoss();
        if (epochNow != fSleepEpoch) {
            fSleepEpoch = epochNow;
            fVmcs.markAllDirty();
            fVmcs.compensateHostTscLoss(hostTscLoss);
            __atomic_store_n(&fForceTlbFlush, 1, __ATOMIC_RELEASE);
            fLastCpu = -1;
        }
        applyPendingTscSync(hostTscLoss);

        /*
         * VMRUN does not touch x87/SSE/AVX state or XCR0. Swap them by hand, still with interrupts off, so
         * the calling process gets its registers back exactly as it left them.
         */
        /*
         * XSAVE only manages the components XCR0 enables, and an OS that has not run XSETBV yet (XCR0 = 1) can
         * still use SSE. So while the guest runs, the hardware XCR0 always includes x87 and SSE; the value the
         * client sees (and a later XSETBV sets) is fGuestXcr0. The only visible difference is that XGETBV in
         * such a guest reads 3 instead of 1. Pre-XSAVE CPUs use legacy FXSAVE/FXRSTOR (no XCR0).
         */
        const uint64_t guestX = fGuestXcr0 | amdhv::fpu::XCR0_X87 | amdhv::fpu::XCR0_SSE;
        const bool wasTs = amdhv::fpu::clearTs();
        uint64_t hostX = 0;
        if (fHasXsave) {
            hostX = amdhv::fpu::xgetbv0();
            const uint64_t allowedX = amdhv::fpu::guestXcr0Allowed(fXcr0Supported, hostX) & fXcr0Allowed;
            if (guestX & ~allowedX) {
                __atomic_store_n(&fRunCpu, -1, __ATOMIC_RELEASE);
                amdhv::fpu::restoreTs(wasTs);
                ml_set_interrupts_enabled(ints);
                AMDHV_ERR("VmRun: guest XCR0 0x%llx exceeds allowed mask 0x%llx (host 0x%llx)",
                        (unsigned long long)guestX, (unsigned long long)allowedX, (unsigned long long)hostX);
                rc = kIOReturnUnsupported;
                break;
            }
            /* Clear XSTATE_BV before saving host state: XSAVE read-modify-writes XSTATE_BV, so stale high
             * bits left by a wider hostX run (e.g. 0xe7) would otherwise #GP XRSTOR on a narrower hostX.
             * Widening XCR0 for guestX runs with IF=0 and relies on XNU -mkernel NMI handlers not using
             * XSAVE/XRSTOR or context-switching threads. */
            amdhv::fpu::clearXstateBv(fHostFpu.va);
            amdhv::fpu::xsave(fHostFpu.va, hostX);
            if (guestX != hostX)
                amdhv::fpu::xsetbv0(guestX);
            amdhv::fpu::xrstor(fGuestFpu.va, guestX);
        } else {
            amdhv::fpu::fxsave(fHostFpu.va);
            amdhv::fpu::fxrstor(fGuestFpu.va);
        }

        /*
         * Debug registers: VMRUN swaps the guest's DR6/DR7 through the VMCB but neither DR0-DR3 nor the host's own
         * values (a debugger may have set breakpoints on the calling process). Swap them by hand: the client lets the
         * guest use them through the framework's register API.
         */
        uint64_t hostDr[6] = { 0, 0, 0, 0, 0, 0 };
        hostDr[0] = amdhv_read_dr(0); hostDr[1] = amdhv_read_dr(1); hostDr[2] = amdhv_read_dr(2);
        hostDr[3] = amdhv_read_dr(3); hostDr[4] = amdhv_read_dr(6); hostDr[5] = amdhv_read_dr(7);
        amdhv_write_dr(7, 0);                       /* no breakpoint can fire while the registers change */
        for (unsigned i = 0; i < 4; i++)
            amdhv_write_dr(i, fVmcs.dr(i));

        /* RDTSCP reads IA32_TSC_AUX, which VMRUN does not switch: put the guest's value in for the run.
         * Skip the WRMSR when the real MSR already holds it (macOS leaves TSC_AUX at 0). */
        uint32_t hostTscAux = 0;
        if (fHasTscAux) {
            hostTscAux = amdhv::tscaux::fromMsr(amdhv_rdmsr(amdhv::msr::MSR_TSC_AUX));
            const uint32_t guestTscAux = static_cast<uint32_t>(fVmcs.tscAux());
            if (amdhv::tscaux::needsSwap(hostTscAux, guestTscAux))
                amdhv_wrmsr(amdhv::msr::MSR_TSC_AUX, guestTscAux);
        }

        /*
         * TLB control. This vCPU's guest TLB entries are tagged with its own ASID, so they survive
         * VMRUN and collide with neither the host's (ASID 0) nor another vCPU's. With FlushByAsid the
         * CPU itself flushes only this ASID on guest CR3 writes and CR4.PGE toggles, so those need no
         * exit. Flush only when a translation could actually be stale:
         *   - the nested page tables changed (map/unmap/protect bump the shared fTlbGen),
         *   - the client asked (hv_vcpu_invalidate_tlb),
         *   - this vCPU moved to another CPU, whose TLB may still hold entries for this ASID from a
         *     previous owner (an ASID is reused after free, and a CPU's TLB outlives the vCPU),
         *   - there is no ASID, or amdhv_asid=0 was given: then flush the whole TLB every entry.
         * FLUSH_BY_ASID needs CPUID Fn8000_000A EDX bit 6; without it TLB_CONTROL 3 is not valid.
         * Everything runs with interrupts off here, so runCpu cannot change before VMRUN.
         */
        /* Clean bits are per logical CPU: a CPU that has not run this VMCB must reload every group. */
        if (fHasVmcbClean && fLastCpu != runCpu)
            fVmcs.markAllDirty();
        const uint64_t tlbGen = fShared->tlbGen();
        bool forced = false;
        if (__atomic_load_n(&fForceTlbFlush, __ATOMIC_ACQUIRE) != 0)
            forced = __atomic_exchange_n(&fForceTlbFlush, 0, __ATOMIC_ACQ_REL) != 0;
        const amdhv::vmcb::TlbState tlb = { fAsid != 0, fHasFlushByAsid, fAsidMode, fTlbGenSeen,
                                            tlbGen, forced, fLastCpu, runCpu };
        v->control.tlbCtl = amdhv::vmcb::tlbControl(tlb);
        if (v->control.tlbCtl != TLB_DO_NOTHING)
            fTlbGenSeen = tlbGen;
        fLastCpu = runCpu;

        if (fSpecCaps.predCmd)
            flushPredictorsOnVmSwitch(runCpu, fShared->id());
        const bool swapSpecCtrlInSoftware = fSpecCaps.specCtrl && !fSpecCaps.hostSwapsSpecCtrl;
        const uint64_t hostSpecCtrl = swapSpecCtrlInSoftware ? amdhv_rdmsr(amdhv::msr::MSR_SPEC_CTRL) : 0;
        const bool specCtrlDiffers = swapSpecCtrlInSoftware && hostSpecCtrl != fSoftwareSwappedSpecCtrl;
        if (specCtrlDiffers)
            amdhv_wrmsr(amdhv::msr::MSR_SPEC_CTRL, fSoftwareSwappedSpecCtrl);

        /*
         * Do not enter the guest with a stale STI/MOV-SS interrupt shadow. SVM intercepts (notably
         * HLT) can leave intState bit 0 latched across exits, and VZ may restore 0x4824=1 on every
         * run; that combination deadlocks as HLT never retires to consume the shadow. Dropping it is
         * a 1-instruction early-interrupt window but prevents a permanent post-S3 HLT storm.
         */
        const uint32_t intStateBeforeClear = v->control.intState;
        fVmcs.clearInterruptShadow();
        v->control.intState &= ~1u;
        if (v->control.eventInj & (1u << 31)) {
            const uint64_t cur = v->control.eventInj;
            const uint64_t prev = __atomic_load_n(&amdhv::gStats.vmEventInjLast, __ATOMIC_RELAXED);
            __atomic_store_n(&amdhv::gStats.vmEventInjLast, cur, __ATOMIC_RELAXED);
            if (((cur >> 8) & 7) == 0) {
                AMDHV_STAT_INC(vmEventInjExtIntLoads);
                if (cur != prev)
                    AMDHV_STAT_INC(vmEventInjExtIntNew);
            }
        }
        if (amdhv::log::level() >= AMDHV_LOG_DEBUG && (intStateBeforeClear & 1)) {
            static volatile SInt32 preRunLogged;
            SInt32 pn = OSIncrementAtomic(&preRunLogged) + 1;
            if (pn <= 20 || (pn % 10000) == 0)
                AMDHV_DBG("pre-VMRUN shadow #%d vcpu%u intStateBefore=%#x intStateAfter=%#x eventInj=%#x rip=%#llx rflags=%#llx",
                          (int)pn, fIndex, (unsigned)intStateBeforeClear, (unsigned)v->control.intState,
                          (unsigned)v->control.eventInj, (unsigned long long)v->save.rip, (unsigned long long)v->save.rflags);
        }

        const uint64_t execStart = mach_absolute_time();
        amdhv_svm_vmrun(&fGprs, fVmcb.pa, fHostVmcb.pa);
        fExecAbs += mach_absolute_time() - execStart;
        __atomic_store_n(&fRunCpu, -1, __ATOMIC_RELEASE);

        if (specCtrlDiffers)
            amdhv_wrmsr(amdhv::msr::MSR_SPEC_CTRL, hostSpecCtrl);

        if (fHasTscAux) {
            const uint32_t currentTscAux = amdhv::tscaux::fromMsr(amdhv_rdmsr(amdhv::msr::MSR_TSC_AUX));
            const amdhv::tscaux::RestorePlan plan =
                amdhv::tscaux::planRestore(currentTscAux, hostTscAux, static_cast<uint32_t>(fVmcs.tscAux()));
            if (plan.updateGuest)
                fVmcs.setTscAux(plan.guest);
            if (plan.restoreHost)
                amdhv_wrmsr(amdhv::msr::MSR_TSC_AUX, hostTscAux);
        }

        for (unsigned i = 0; i < 4; i++)
            fVmcs.setDr(i, amdhv_read_dr(i));
        amdhv_write_dr(7, 0);
        amdhv_write_dr(0, hostDr[0]); amdhv_write_dr(1, hostDr[1]); amdhv_write_dr(2, hostDr[2]);
        amdhv_write_dr(3, hostDr[3]); amdhv_write_dr(6, hostDr[4]); amdhv_write_dr(7, hostDr[5]);

        if (fHasXsave) {
            amdhv::fpu::xsave(fGuestFpu.va, guestX);
            if (guestX != hostX) {
                /* Reset any guest-only components (e.g. AVX-512 when hostX is 0x7) to hardware init state
                 * while XCR0 still enables them so no guest ZMM/opmask state leaks into XNU's lazy path. */
                if (const uint64_t extra = guestX & ~hostX)
                    amdhv::fpu::xrstor(kZeroXsave.bytes, extra);
                amdhv::fpu::xsetbv0(hostX);
            }
            amdhv::fpu::xrstor(fHostFpu.va, hostX);
        } else {
            amdhv::fpu::fxsave(fGuestFpu.va);
            amdhv::fpu::fxrstor(fHostFpu.va);
        }
        /*
         * Self-check: the host state must be bit for bit what it was (this code uses no SSE of its own).
         * This is a diagnostic, not part of the swap: it costs a second XSAVE and a 512-byte compare on
         * every exit. Keep it opt-in (amdhv_fpu_check=1); the state swap above runs either way.
         */
        if (amdhv::hv::fpuCheck()) {
            if (fHasXsave)
                amdhv::fpu::xsave(fScratchFpu.va, hostX);
            else
                amdhv::fpu::fxsave(fScratchFpu.va);
            if (!amdhv::fpu::legacyEqual((const uint8_t *)fHostFpu.va, (const uint8_t *)fScratchFpu.va))
                AMDHV_STAT_INC(vmFpuMismatches);
        }
        amdhv::fpu::restoreTs(wasTs);

        __asm__ volatile("movq %0, %%cr2" : : "r"(hostCr2));
        if (v->control.exitCode == EXIT_EXCP_MC)
            __asm__ volatile("int $0x12");
        ml_set_interrupts_enabled(ints);   /* a pending host interrupt is taken right here */

        if (svmFix > 0) {
            static volatile SInt32 healLogged;
            if (OSIncrementAtomic(&healLogged) < 20)
                AMDHV_WARN("VmRun: EFER.SVME or VM_HSAVE_PA was wrong on cpu %d and was restored before VMRUN (%u times so far)", runCpu,
                         svm::healedCount());
        }

        code = v->control.exitCode;
        /*
         * A successful VMRUN leaves the VMCB in sync with the state the CPU now holds, so every group
         * software did not change (and the processor does not write behind our back) is clean for the
         * next entry. VMEXIT_INVALID means the VMCB was rejected and nothing was loaded.
         */
        if (fHasVmcbClean) {
            if (code == EXIT_INVALID)
                fVmcs.markAllDirty();
            else
                fVmcs.markAllClean();
        }
        AMDHV_STAT_INC(vmExits);
        switch (code) {
        case EXIT_CPUID:   AMDHV_STAT_INC(vmExitCpuid); break;
        case EXIT_MSR:     AMDHV_STAT_INC(vmExitMsr); break;
        case EXIT_IOIO:    AMDHV_STAT_INC(vmExitIoio); break;
        case EXIT_HLT:     AMDHV_STAT_INC(vmExitHlt); break;
        case EXIT_INTR:
        case EXIT_NMI:     AMDHV_STAT_INC(vmExitIntr); break;
        case EXIT_VMMCALL: AMDHV_STAT_INC(vmExitVmcall); break;
        case 0x00: case 0x01: case 0x02: case 0x03:
        case 0x04: case 0x05: case 0x06: case 0x07:
        case 0x08: case 0x09: case 0x0a: case 0x0b:
        case 0x0c: case 0x0d: case 0x0e: case 0x0f:
        case 0x10: case 0x11: case 0x12: case 0x13:
        case 0x14: case 0x15: case 0x16: case 0x17:
        case 0x18: case 0x19: case 0x1a: case 0x1b:
        case 0x1c: case 0x1d: case 0x1e: case 0x1f:
            AMDHV_STAT_INC(vmExitCr); break; /* CR/DR/SEL access range */
        default:
            /* NPF and others counted as other; NPF already has vmNptFaults */
            if (code != EXIT_NPF)
                AMDHV_STAT_INC(vmExitOther);
            break;
        }
        /* PIO notifier: Apple suppresses the guest exit when a notifier matches and sends a Mach
         * message instead. Only OUT carries a value to report; an IN still goes to the client. */
        if (code == EXIT_IOIO && fShared->ionGroup() && !amdhv_ioio_is_in(v->control.exitInfo1)) {
            const uint64_t port = amdhv_ioio_port(v->control.exitInfo1);
            const size_t size = amdhv_ioio_size(v->control.exitInfo1);
            if (size) {
                const uint64_t value = v->save.rax & ((1ull << (size * 8)) - 1);
                if (hv_io_notifier_grp_fire(fShared->ionGroup(), port, size, value) == KERN_SUCCESS &&
                    v->control.nextRip) {
                    v->save.rip = v->control.nextRip;    /* step over the matched OUT */
                    AMDHV_STAT_INC(vmInternalContinues);
                    continue;
                }
            }
        }
        /* The injection was either delivered or is reported in exitIntInfo; do not let it fire a second time.
         * The lazy fault-in below restores it: a transparent NPF must not eat an event the front end
         * queued for this entry, or the interrupt would vanish with the fetch fault. */
        const uint32_t savedEventInj    = v->control.eventInj;
        const uint32_t savedEventInjErr = v->control.eventInjErr;
        v->control.eventInj    = 0;
        v->control.eventInjErr = 0;

        if (code == EXIT_EXCP_MC) {
            reinjectInterruptedEvent();
            AMDHV_STAT_INC(vmInternalContinues);
            continue;
        }
        if (code == EXIT_EXCP_DB || code == EXIT_EXCP_AC) {
            using namespace amdhv::vmx;
            const unsigned vector = code == EXIT_EXCP_DB ? EXC_DB : EXC_AC;
            const uint32_t interrupted = v->control.exitIntInfo;
            const bool interruptedSameException = ((interrupted >> 8) & 7) == INTR_HW_EXC && (interrupted & 0xFF) == vector;
            const bool interruptedOtherEvent = (interrupted & INTR_VALID) && !interruptedSameException;
            if (!fVmcs.clientInterceptsException(vector) && !interruptedOtherEvent) {
                const uint64_t dr7 = fVmcs.get(F_GUEST_DR7);
                if (vector == EXC_DB && (dr7 & DR7_GD))
                    fVmcs.write(F_GUEST_DR7, dr7 & ~DR7_GD);
                bool software = false;
                v->control.eventInj    = eventInjFromVmx(INTR_VALID | (INTR_HW_EXC << 8) | vector |
                                                         (vectorHasErrorCode(vector) ? INTR_ERRCODE : 0), &software);
                v->control.eventInjErr = 0;
                AMDHV_STAT_INC(vmInternalContinues);
                if (amdhv::run::expired(mach_absolute_time(), sliceDeadline)) {
                    timeslice = true;
                    if (deadlineIsStop)
                        syntheticReason = amdhv::vmx::VMX_PREEMPTION_TIMER;
                    takePendingEvent();
                    break;
                }
                continue;
            }
        }

        /*
         * In-kernel APIC: serve absolute MOV accesses to the LAPIC (0xFEE00000) and I/O APIC
         * (0xFEC00000) pages from the models when the page is not mapped. Only act when the decoded
         * address equals the faulting GPA; anything else still goes to the userspace VMM.
         */
        /* With DecodeAssists the VMCB carries the faulting instruction bytes, independent of guest
         * paging. Without it, guestBytesLocked() needs a guest PHYSICAL address while save.rip is guest
         * LINEAR; with paging on they differ, so leave decoding to the userspace VMM. KVM makes the
         * same choice in svm_handle_page_fault() (insn_bytes vs. decoding from guest memory). */
        const bool guestPaging = (v->save.cr0 & AMDHV_CR0_PG) != 0;
        if (code == EXIT_NPF && amdhv_npf_final_translation(v->control.exitInfo1)) {
            const uint64_t fault = v->control.exitInfo2;
            const uint32_t offL = amdhv::apic::mmioOffset(fault, 0xFEE00000ull);
            if (offL != 0xFFFFFFFFu) {
                AMDHV_STAT_INC(vmLapicMmioNpf);
                AMDHV_STAT_INC_LAPIC_BUCKET(offL);
                switch (offL) {
                case 0x0B0: AMDHV_STAT_INC(vmLapicMmioEoi);     break;
                case 0x300: AMDHV_STAT_INC(vmLapicMmioIcr);     break;
                case 0x320: AMDHV_STAT_INC(vmLapicMmioTmrLvt);  break;
                case 0x380: AMDHV_STAT_INC(vmLapicMmioTmrInit); break;
                case 0x3E0: AMDHV_STAT_INC(vmLapicMmioTmrDiv);  break;
                default: break;
                }
            }
        }
        if (fApicAccel && fApicLapic && code == EXIT_NPF && amdhv_npf_final_translation(v->control.exitInfo1)) {
            const uint64_t fault = v->control.exitInfo2;
            const uint32_t offL = amdhv::apic::mmioOffset(fault, 0xFEE00000ull);
            const uint32_t offI = fApicIoApic ? amdhv::apic::mmioOffset(fault, 0xFEC00000ull) : 0xFFFFFFFFu;
            const bool lapic = offL != 0xFFFFFFFFu;
            const bool ioapic = offI != 0xFFFFFFFFu;
            if (lapic || ioapic) {
                amdhv::apic::MmioOp op = { false, false, 0, 0, 0 };
                if (fHasDecodeAssists && v->control.insnLen) {
                    op = amdhv::apic::decodeMmioAssist(v->control.insnBytes, v->control.insnLen, fault);
                } else if (!guestPaging) {
                    uint8_t insn[8] = {0};   /* 66 + 67 + opcode + modrm + disp32 */
                    if (fShared->guestBytesLocked(fSpace, v->save.rip, insn, sizeof(insn))) {
                        op = amdhv::apic::decodeMmio(insn, sizeof(insn));
                        if (op.disp != fault)
                            op.valid = false;
                    }
                }
                if (op.valid) {
                    uint64_t rax = v->save.rax;   /* VMCB.Save is packed: never take its address */
                    uint64_t *reg = op.reg == 0 ? &rax : nullptr;
                    switch (op.reg) {
                    case 1: reg = &fGprs.rcx;  break;
                    case 2: reg = &fGprs.rdx;  break;
                    case 3: reg = &fGprs.rbx;  break;
                    case 5: reg = &fGprs.rbp;  break;
                    case 6: reg = &fGprs.rsi;  break;
                    case 7: reg = &fGprs.rdi;  break;
                    default: break;              /* RSP: never used for APIC registers */
                    }
                    AMDHVExitInfo xi = amdhv::apic::emptyExitInfo();
                    bool served = false;
                    if (reg) {
                        if (lapic) {
                            if (op.isWrite) {
                                const uint32_t val = (uint32_t)*reg;
                                amdhv::apic::IcrDelivery icr = { false, false, false, 0, 0 };
                                uint32_t eoiVector = 0;
                                if (offL == 0x300) {          /* ICR: INIT/SIPI are published to the client */
                                    const uint32_t icrHigh = fApicLapic->icr[1];
                                    icr = amdhv::apic::decodeIcrDelivery(val, icrHigh, (uint8_t)fApicLapic->apic_id);
                                    if (icr.isInitSipi && !icr.valid) {
                                        /* Logical-destination INIT/SIPI: resolve the target bitmap from
                                         * every LAPIC's LDR/DFR instead of leaving the write unserved. */
                                        icr.bitmap = fShared->logicalDestBitmap((icrHigh >> 24) & 0xFFu);
                                        icr.valid = true;
                                    }
                                } else if (offL == 0xB0) {    /* EOI: vector of the interrupt retired */
                                    eoiVector = amdhv::apic::highestIsrVector(*fApicLapic);
                                }
                                /* writeReg reports false for read-only/unknown offsets: that is the
                                 * illegal APIC access path (#GP), not every ordinary register write. */
                                const bool applied = amdhv::apic::writeReg(*fApicLapic, offL, val);
                                xi = amdhv::apic::lapicWriteExitInfo(offL, applied, icr, eoiVector);
                                served = true;
                            } else {
                                xi = amdhv::apic::apicAccessReadExitInfo(amdhv::apic::readReg(*fApicLapic, offL));
                                *reg = xi.value;
                                served = true;
                            }
                        } else if (offI == 0 || offI == 0x10) {
                            /* IOREGSEL at +0, IOWIN at +0x10. */
                            if (op.isWrite) {
                                const uint32_t sel = fApicIoApic->ioregsel;
                                if (offI == 0)
                                    fApicIoApic->ioregsel = (uint32_t)*reg & 0xFF;
                                else
                                    amdhv::apic::ioWrite(*fApicIoApic, sel, (uint32_t)*reg);
                                xi = amdhv::apic::ioapicWriteExitInfo(offI, sel, (uint32_t)*reg);
                            } else {
                                *reg = offI == 0 ? fApicIoApic->ioregsel
                                                 : amdhv::apic::ioRead(*fApicIoApic, fApicIoApic->ioregsel);
                                xi = amdhv::apic::ioapicReadExitInfo(offI, (uint32_t)*reg);
                            }
                            served = true;
                        }
                    }
                    if (served) {
                        /* Keep a genuine event pending until the front end publishes it at run
                         * exit; an ordinary APIC access must not erase an earlier event. */
                        if (xi.code != 0)
                            setApicExitInfo(xi);
                        if (op.reg == 0)
                            v->save.rax = rax;
                        v->save.rip = amdhv::rip::advanceRip(v->save.rip, op.length);
                        fHaveNextRip = false;
                        /* HV_APIC_CTRL_IOAPIC_EOI: hand this EOI to the client as a run exit
                         * (payload via hv_vcpu_exit_ioapic_eoi) instead of handling it silently. */
                        if (xi.code == AMDHV_EXITINFO_IOAPIC_EOI && (fApicLapic->apic_controls & 8u))
                            break;
                        /* Same preservation as the lazy fault-in path: a transparent MMIO serve
                         * must not eat an event queued for this entry. */
                        AMDHV_STAT_INC(vmInternalContinues);
                        if (!v->control.eventInj) {
                            if (savedEventInj) {
                                v->control.eventInj    = savedEventInj;
                                v->control.eventInjErr = savedEventInjErr;
                            } else {
                                reinjectInterruptedEvent();
                            }
                        }
                        continue;
                    }
                }
            }
        }

        if (code == EXIT_MSR) {
            using namespace amdhv::msr;
            const uint32_t msrNum = (uint32_t)fGprs.rcx;
            const Kind kind = info(msrNum).kind;
            if (hostHasSpeculationMsr(kind, fSpecCaps)) {
                const bool isWrite = (v->control.exitInfo1 & 1) != 0;
                const uint64_t written = ((uint64_t)(uint32_t)fGprs.rdx << 32) | (uint32_t)v->save.rax;
                bool accepted;
                if (kind == K_SPEC_CTRL && !isWrite) {
                    const uint64_t value = guestSpecCtrl();
                    v->save.rax = (uint32_t)value;
                    fGprs.rdx   = (uint32_t)(value >> 32);
                    accepted    = true;
                } else if (kind == K_SPEC_CTRL) {
                    accepted = writeGuestSpecCtrl(written);
                } else {
                    accepted = isWrite && writeGuestPredCmd(written);
                }
                if (accepted)
                    stepOverMsrInstruction();
                else
                    injectGeneralProtection();
                AMDHV_STAT_INC(vmInternalContinues);
                continue;
            }
        }

        /*
         * MSR_IA32_SPEC_CTRL (0x48) and MSR_IA32_PRED_CMD (0x49) on a host CPU that lacks them: a
         * native RDMSR/WRMSR would raise #GP in the guest. msrOp() refuses the client's
         * enable_native_msr call for them and the MSRPM intercept stays; handle the exit here as a
         * no-op instead. A Linux guest writes PRED_CMD on each secondary CPU while booting
         * (write_ibpb) and panics if that write ever reaches the hardware.
         */
        if (code == EXIT_MSR && (fGprs.rcx == amdhv::msr::MSR_SPEC_CTRL || fGprs.rcx == amdhv::msr::MSR_PRED_CMD)) {
            static volatile SInt32 logged;
            if (OSIncrementAtomic(&logged) <= 4)
                AMDHV_INFO("VmRun: emulated guest access to speculation MSR %#llx the host CPU lacks",
                           (unsigned long long)fGprs.rcx);
            if (!(v->control.exitInfo1 & 1)) {   /* RDMSR: EDX:EAX = 0 */
                v->save.rax = 0;
                fGprs.rdx   = 0;
            }
            stepOverMsrInstruction();
            AMDHV_STAT_INC(vmInternalContinues);
            continue;
        }

        /*
         * MSR_IA32_TSC (0x10): the client can ask for native access (the framework's slot 144 does), but
         * SVM applies TSC_OFFSET to reads only. A native WRMSR would write the *host* TSC, so msrOp()
         * keeps the intercept and the access is emulated here, exactly as msrOp() would: a read adds the
         * offset, a write moves it. The client never sees an exit it did not ask for.
         */
        if (code == EXIT_MSR && (uint32_t)fGprs.rcx == amdhv::msr::MSR_TSC && fTscNative) {
            fVmcs.compensateHostTscLoss(svm::hostTscLoss());
            uint32_t lo, hi;
            __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
            const uint64_t hostTsc = ((uint64_t)hi << 32) | lo;
            if (v->control.exitInfo1 & 1) {          /* WRMSR: EDX:EAX = the TSC the guest wants */
                const uint64_t value = ((uint64_t)(uint32_t)fGprs.rdx << 32) | (uint32_t)v->save.rax;
                fVmcs.writeMsr(amdhv::msr::MSR_TSC, hostTsc, value);
            } else {                                  /* RDMSR: EDX:EAX = guest TSC */
                uint64_t guestTsc = 0;
                fVmcs.readMsr(amdhv::msr::MSR_TSC, hostTsc, &guestTsc);
                v->save.rax = (uint32_t)guestTsc;
                fGprs.rdx   = (uint32_t)(guestTsc >> 32);
            }
            v->save.rip  = v->control.nextRip ? v->control.nextRip
                                  : amdhv::rip::advanceRip(v->save.rip, v->control.insnLen);
            fHaveNextRip = false;
            AMDHV_STAT_INC(vmInternalContinues);
            continue;
        }

        /*
         * The guest executed an SVM instruction (VMRUN, VMLOAD, VMSAVE, STGI, CLGI, SKINIT). A Hypervisor.framework
         * client's guest has no such instructions, so what it would see on Intel with VMX off is #UD: inject that
         * and let the guest handle it.
         */
        if (code == 0x80 || (code >= 0x82 && code <= 0x86)) {
            v->control.eventInj = (1u << 31) | (3u << 8) | 6;
            AMDHV_STAT_INC(vmInternalContinues);
            continue;
        }

        if (code == EXIT_INTR || code == EXIT_NMI) {
            /* An event that was being delivered when the host interrupt came in must be injected again. */
            reinjectInterruptedEvent();
            /* The host needed the CPU. It has it now; run on unless the slice is over. */
            AMDHV_STAT_INC(vmInternalContinues);
            if (amdhv::run::expired(mach_absolute_time(), sliceDeadline) && !injectionWaiting()) {
                timeslice = true;
                if (deadlineIsStop)
                    syntheticReason = amdhv::vmx::VMX_PREEMPTION_TIMER;
                takePendingEvent();
                break;
            }
            continue;
        }

        /*
         * TPR shadow, see VmcsState::applyControls: a MOV to CR8 is intercepted only while the client waits for the TPR
         * to drop below its threshold. Handle it here, without a trip to userland: set V_TPR, step over the instruction,
         * and report "TPR below threshold" only when the new value really is below the threshold.
         */
        if (code == 0x18 && fVmcs.tprShadowActive() && (v->control.exitInfo1 >> 63) && v->control.nextRip) {
            unsigned gpr = (unsigned)(v->control.exitInfo1 & 0xF);
            uint64_t val;
            switch (gpr) {
            case 0:  val = v->save.rax; break;
            case 1:  val = fGprs.rcx; break;
            case 2:  val = fGprs.rdx; break;
            case 3:  val = fGprs.rbx; break;
            case 4:  val = v->save.rsp; break;
            case 5:  val = fGprs.rbp; break;
            case 6:  val = fGprs.rsi; break;
            case 7:  val = fGprs.rdi; break;
            case 8:  val = fGprs.r8; break;
            case 9:  val = fGprs.r9; break;
            case 10: val = fGprs.r10; break;
            case 11: val = fGprs.r11; break;
            case 12: val = fGprs.r12; break;
            case 13: val = fGprs.r13; break;
            case 14: val = fGprs.r14; break;
            default: val = fGprs.r15; break;
            }
            if (val <= 0xF) {                               /* anything else is a #GP the client emulates */
                v->control.intCtl = (v->control.intCtl & ~0xFFu) | (uint32_t)val;
                v->save.rip       = v->control.nextRip;
                reinjectInterruptedEvent();                 /* an event that was being delivered goes in again */
                AMDHV_STAT_INC(vmInternalContinues);
                if (val < fVmcs.tprThreshold()) {
                    timeslice = true;
                    syntheticReason = amdhv::vmx::VMX_TPR_BELOW_THRESHOLD;
                    takePendingEvent();
                    break;
                }
                if (amdhv::run::expired(mach_absolute_time(), sliceDeadline) && !injectionWaiting()) {
                    timeslice = true;
                    if (deadlineIsStop)
                        syntheticReason = amdhv::vmx::VMX_PREEMPTION_TIMER;
                    takePendingEvent();
                    break;
                }
                continue;
            }
        }

        /*
         * Lazy fault-in (AppleHV parity): a not-present NPF inside a lazily registered range
         * wires and installs the chunk here, transparently, and the guest retries the access.
         * The read guard cannot be upgraded, so release it and let faultInLazyGpa take the write
         * lock (kicking the other vCPUs out first). Anything it does not handle — no registration,
         * access outside the registered rights, a present-page permission fault — falls through
         * to the client exit below, as an EPT violation does on AppleHV.
         */
        if (code == EXIT_NPF && !amdhv_npf_present(v->control.exitInfo1)) {
            const uint64_t fault = v->control.exitInfo2 & ~(uint64_t)0xFFF;
            const uint32_t need  = amdhv_npf_is_fetch(v->control.exitInfo1) ? amdhv::npt::PERM_X
                                   : amdhv_npf_is_write(v->control.exitInfo1) ? amdhv::npt::PERM_W
                                                                              : amdhv::npt::PERM_R;
            /*
             * Check the lazy registrations while still holding the NPT read lock: a GPA with
             * no registration (the LAPIC MMIO page on every APIC access, for instance) is an
             * ordinary NPF exit for the client. Releasing the guard and calling faultInLazyGpa()
             * there would kick every other vCPU and take the write lock just to find nothing.
             */
            if (fShared->lazyCoversLocked(fSpace, fault)) {
                AMDHV_STAT_INC(vmNptGuardDrops);
                nptGuard.release();
                if (fShared->faultInLazyGpa(this, fSpace, fault, need) == kIOReturnSuccess) {
                    AMDHV_STAT_INC(vmNptFaults);
                    /* Still owed to the guest on re-entry: either the VMCB still holds it, or the
                     * hardware moved it to exitIntInfo when delivery itself faulted (IDT read). */
                    if (savedEventInj) {
                        v->control.eventInj    = savedEventInj;
                        v->control.eventInjErr = savedEventInjErr;
                    } else {
                        reinjectInterruptedEvent();
                    }
                    AMDHV_STAT_INC(vmInternalContinues);
                    continue;    /* the faulting instruction did not advance: it re-executes installed */
                }
            }
        }

        /*
         * HLT (and the idle sequence STI;HLT) is intercepted before the instruction retires, so an
         * STI interrupt shadow can remain latched in VMCB.intState across the exit. VZ emulates HLT
         * completion in userspace but never clears VMCS interruptibility, which leaves a pending
         * interrupt permanently blocked and turns the vCPU into a tight HLT/VMRUN storm after S3.
         * Clear the shadow here; NMI blocking is unaffected.
         */
        if (code == EXIT_HLT) {
            const auto action = amdhv::svm::hltShadowAction(savedEventInj, v->control.intState, v->save.rflags);
            if (action == amdhv::svm::HltShadowAction::ReinjectExtInt) {
                /*
                 * Deadlock: VZ injected a valid external interrupt but SVM's latched STI shadow
                 * blocks EVENTINJ delivery on the intercepted HLT. Emulate HLT completion and
                 * requeue the event for the next VMRUN (no VZ exit), otherwise VZ spins forever.
                 */
                if (amdhv::log::level() >= AMDHV_LOG_INFO) {
                    static volatile SInt32 sHltReinject;
                    const SInt32 n = OSIncrementAtomic(&sHltReinject) + 1;
                    if (n <= 10 || (n % 5000) == 0)
                        AMDHV_INFO("HLT reinject break #%d vcpu%u rip=%#llx vec=%#x",
                                   (int)n, fIndex, (unsigned long long)v->save.rip,
                                   (unsigned)(savedEventInj & 0xff));
                }
                fVmcs.clearInterruptShadow();
                v->control.intState &= ~1u;
                v->save.rip = v->control.nextRip ? v->control.nextRip
                                      : amdhv::rip::advanceRip(v->save.rip, v->control.insnLen);
                fHaveNextRip = false;
                v->control.eventInj    = savedEventInj;
                v->control.eventInjErr = savedEventInjErr;
                AMDHV_STAT_INC(vmHltReinjectExtInt); /* handled inside AMDHV; no VZ exit */
                AMDHV_STAT_INC(vmInternalContinues);
                continue;
            }
            if (action == amdhv::svm::HltShadowAction::ReturnToClient) {
                /*
                 * Shadow latched with no deliverable pending event: clear it so the next VMRUN can
                 * make progress, but return the HLT exit to VZ (do not spin in-kernel). VZ may
                 * re-run HLT immediately after S3 if no timer/interrupt is pending (VZ-side storm),
                 * but returning to VZ is required so VZ can inject interrupts. Only a rapid
                 * same-vCPU repeat pays a 1ms backoff; normal idle exits return without sleeping.
                 */
                if (amdhv::log::level() >= AMDHV_LOG_DEBUG) {
                    static volatile SInt32 hltLogged;
                    const SInt32 hn = OSIncrementAtomic(&hltLogged) + 1;
                    if (hn <= 20 || (hn % 5000) == 0) {
                        const uint64_t vmcs4824 = fVmcs.get(0x4824);
                        AMDHV_DBG("HLT shadow exit #%d vcpu%u intState=%#x savedEventInj=%#x exitIntInfo=%#x vmcs4824=%#llx intCtl=%#x rip=%#llx rflags=%#llx",
                                  (int)hn, fIndex, (unsigned)v->control.intState, (unsigned)savedEventInj,
                                  (unsigned)v->control.exitIntInfo, (unsigned long long)vmcs4824,
                                  (unsigned)v->control.intCtl, (unsigned long long)v->save.rip,
                                  (unsigned long long)v->save.rflags);
                    }
                }
                fVmcs.clearInterruptShadow();
                v->control.intState &= ~1u;
                AMDHV_STAT_INC(vmHltShadowReturns);
                /* Normal idle STI;HLT returns are milliseconds apart and must return immediately;
                 * only a rapid same-vCPU storm after a wake pays the 1ms backoff. Timestamp after the
                 * sleep so consecutive storm exits keep backing off; before a wake there is no
                 * backoff at all, so skip the clock reads. */
                if (fSleepEpoch != 0) {
                    uint64_t hltNs = 0;
                    absolutetime_to_nanoseconds(mach_absolute_time(), &hltNs);
                    if (amdhv::svm::hltShadowBackoff(true, fHaveHltShadowTs, fHltShadowTs, hltNs) ==
                        amdhv::svm::HltShadowBackoff::Backoff) {
                        IOLockUnlock(fLock);
                        IOSleep(1);
                        IOLockLock(fLock);
                        absolutetime_to_nanoseconds(mach_absolute_time(), &hltNs);
                    }
                    fHaveHltShadowTs = true;
                    fHltShadowTs = hltNs;
                }
                break;
            }
            fVmcs.clearInterruptShadow();
        }
        break;
    }

    if (rc == kIOReturnSuccess) {
        bool vmxTranslated = false;
        bzero(out, sizeof(*out));
        if (timeslice) {
            out->reason = AMDHV_EXIT_TIMESLICE;
            fVmcs.recordSynthetic(syntheticReason ? syntheticReason : amdhv::vmx::VMX_EXT_INTR, carryInfo, carryErr);
        } else {
            out->reason   = classify(code);
            if (out->reason == AMDHV_EXIT_NPF)
                AMDHV_STAT_INC(vmNptFaults);
            out->exitCode = code;
            out->info1    = v->control.exitInfo1;
            out->info2    = v->control.exitInfo2;
            out->nextRip  = v->control.nextRip;
            fHaveNextRip  = v->control.nextRip != 0;
            vmxTranslated = true;
            uint32_t perm = 0;
            if (code == EXIT_NPF)
                perm = fShared->spacePerm(fSpace, v->control.exitInfo2 & ~(uint64_t)0xFFF);
            if (!fVmcs.recordExit(perm)) {
                vmxTranslated = false;
                out->reason = AMDHV_EXIT_UNHANDLED;
            }      /* e.g. the guest executed an SVM instruction */
            AMDHV_TRACE("VM exit: code=0x%llx info1=0x%llx info2=0x%llx rip=0x%llx",
                      (unsigned long long)code, (unsigned long long)out->info1,
                      (unsigned long long)out->info2, (unsigned long long)v->save.rip);
        }
        out->rip = v->save.rip;

        if (out->reason == AMDHV_EXIT_INVALID) {
            AMDHV_STAT_INC(vmInvalidExits);
            dumpVmcb("VMRUN rejected the VMCB (VMEXIT_INVALID)");
        } else if (out->reason == AMDHV_EXIT_UNHANDLED && !vmxTranslated) {      /* CR/DR accesses, interrupt windows... are fine in VMX mode */
            AMDHV_WARN("VM exit with unhandled code 0x%llx at rip 0x%llx", (unsigned long long)code,
                     (unsigned long long)v->save.rip);
        }
    }

    return rc;
}

