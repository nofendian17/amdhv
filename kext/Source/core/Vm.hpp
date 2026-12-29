/*
 * Vm.hpp - a virtual machine: one shared part and one object per vCPU.
 *
 * com_amdhv_AMDHVVmShared is what all vCPUs of a VM have in common: the nested page tables (guest physical ->
 * pinned memory, built by amdhv::npt::Table) and the list of the vCPUs. com_amdhv_AMDHVVm is one vCPU: it owns the
 * VMCB, the host VMCB, the I/O and MSR permission bitmaps and the guest's general purpose registers, and has its own
 * lock, so vCPUs run in parallel on different host threads.
 *
 * Guest memory is the calling process's own pages (hv_vm_map), pinned into 4 KiB NPT entries pointing into a Backing.
 *
 * A vCPU's own state is serialised by its lock: run() holds it while the guest runs, which is bounded by the time slice
 * (see Vm.cpp). The page tables have a reader/writer lock: a vCPU holds it for reading while it is inside the guest, and
 * map/unmap/protect take it for writing after kicking every vCPU out, so when they return no vCPU still runs with
 * the old mappings or permissions (each vCPU flushes its own ASID on its next entry; see run()).
 */
#ifndef AMDHV_VM_HPP
#define AMDHV_VM_HPP

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include "HvIonAbi.hpp"
#include <libkern/c++/OSObject.h>

#include "../../../include/AMDHVShared.h"
#include "FpuState.hpp"
#include "ApicState.hpp"
#include "Npt.hpp"
#include "SpacePool.hpp"
#include "VmcsState.hpp"
#include "TscOffset.hpp"
#include "PhysMem.hpp"
#include "VMCB.hpp"
#include "MsrMap.hpp"

namespace amdhv {

/* Guest GPRs that VMRUN does not keep in the VMCB (RAX and RSP are in the VMCB). Layout is used by SvmRun.S. */
struct GuestGprs {
    uint64_t rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
};

} // namespace amdhv


class com_amdhv_AMDHVVm;

class com_amdhv_AMDHVVmShared : public OSObject {
    OSDeclareDefaultStructors(com_amdhv_AMDHVVmShared)

public:
    /* `owner` is the task that created it (a vCPU may only join from the same task). */
    static com_amdhv_AMDHVVmShared *create(task_t owner, IOReturn *err);

    bool init() override;
    void free() override;

    uint64_t            id() const { return fId; }
    task_t              ownerTask() const { return fOwner; }   /* the task allowed to map/join */
    IORWLock           *rw() const { return fRw; }
    uint64_t             tlbGen() const { return fTlbGen; }
    /* PIO notifier group for this VM (hv_vm_add/remove_pio_notifier, and guest I/O exits). */
    hv_ion_grp_t       *ionGroup() const { return fIon; }

    /* hv_vm_map / unmap / protect, in `space` (0 is the default address space). See AMDHVShared.h. */
    IOReturn map(task_t task, uint32_t space, uint64_t uva, uint64_t gpa, uint64_t size, uint32_t flags);
    IOReturn unmap(uint32_t space, uint64_t gpa, uint64_t size);
    IOReturn protect(uint32_t space, uint64_t gpa, uint64_t size, uint32_t flags);
    /* Lazy fault-in for a guest GPA with no installed entry (VmRun NPF path): find the registered
     * range covering it, wire its chunk and install the chunk's pages. `skip` is the faulting vCPU
     * (not kicked). kIOReturnSuccess when the fault is handled and the guest should retry. */
    IOReturn faultInLazyGpa(com_amdhv_AMDHVVm *skip, uint32_t space, uint64_t gpa, uint32_t needPerm);
    /* True when a lazily registered range of `space` covers `gpa`. Caller holds rw() for
     * reading (VmRun's NptReadGuard). Lets the NPF path reject unregistered GPAs (e.g. the
     * LAPIC MMIO page) without faultInLazyGpa()'s kick-all and write lock. */
    bool     lazyCoversLocked(uint32_t space, uint64_t gpa);

    /* hv_vm_space_create / destroy. Extra address spaces are nested page table roots of their own. */
    IOReturn spaceCreate(uint32_t *id);
    IOReturn spaceDestroy(uint32_t id);
    /* Root of `space` (0 is the default table), for hv_vcpu_set_space. False when it does not exist. */
    bool     spaceRoot(uint32_t space, uint64_t *pa);
    bool     spaceRootLocked(uint32_t space, uint64_t *pa);   /* caller holds fRw */
    /* NPT rights of `gpa` in `space` (npt::PERM_*), 0 when unmapped or the space does not exist. */
    uint32_t spacePerm(uint32_t space, uint64_t gpa);
    /* True when a vCPU is currently bound to `space`. */
    bool     spaceInUse(uint32_t space);

    /* The vCPUs, for kicking them out of the guest. attach() fails with kIOReturnNoResources when the VM is full. */
    IOReturn attach(com_amdhv_AMDHVVm *vcpu, uint32_t *index);
    void     detach(com_amdhv_AMDHVVm *vcpu);
    void     kickAll();
    void     kickAllExcept(com_amdhv_AMDHVVm *skip);
    /* Bitmap of vCPUs whose LAPIC LDR/DFR match a logical destination byte (guest ICR INIT/SIPI). */
    uint64_t logicalDestBitmap(unsigned dest) const;

    void     syncTsc(uint64_t offset, uint64_t hostTscLoss);
    bool     readTscSync(amdhv::tsc::Sync *out) const { return fTscSync.readUnlessPublishing(out); }
    uint64_t tscSyncGeneration() const { return fTscSync.generation(); }

    /*
     * One pinned chunk of a lazily registered mapping (see LazyReg below). `live` counts the
     * installed NPT pages pointing into it plus one reference per LazyReg that names it; the last
     * drop completes (only when prepared) and frees it. `gpa`/`size` are the chunk's span.
     */
    struct Backing {
        IOMemoryDescriptor *md;
        uint64_t            live;
        IODirection         dir;      /* what prepare() was called with: complete() must use the same */
        bool                prepared; /* prepare() has wired md; complete() is only valid afterwards */
        uint64_t            gpa;      /* guest physical base of this chunk */
        uint64_t            size;     /* chunk length in bytes */

        /* kIODirectionIn means the descriptor accepts writes from the guest/device, which is what
         * faultInLazyGpa() falls back to kIODirectionOut without when a range can only be read. */
        bool wiredForWriting() const { return (dir & kIODirectionIn) != 0; }
    };

    /*
     * A lazily registered interval of one address space: [gpa, gpa+size) carries `perm` and is
     * backed by `chunk` (which may span more than this interval after splits for partial
     * protect/unmap). Registration wires nothing; the chunk is prepared and installed on the
     * first guest fault inside it, as AppleHV installs stage-2 entries on fault.
     */
    struct LazyReg {
        uint64_t  gpa;
        uint64_t  size;
        uint32_t  perm;
        Backing  *chunk;
        LazyReg  *next;
    };

    /* Copy `n` bytes at guest physical `gpa` in `space` into `dst`. The caller must hold
     * rw() for reading already (the VMRUN loop's NptReadGuard). */
    bool guestBytesLocked(uint32_t space, uint64_t gpa, void *dst, size_t n);

private:
    bool     setup(task_t owner);
    int      lazySlot(const amdhv::npt::Table *table) const;    /* 0 = fNpt, i+1 = fSpaces[i] */
    IOReturn registerLazyLocked(int slot, amdhv::npt::Table &table, task_t task, uint64_t uva,
                                uint64_t gpa, uint64_t size, uint32_t perm);    /* caller holds fRw */
    LazyReg *findLazyReg(int slot, uint64_t gpa) const;
    bool     splitLazyAt(int slot, uint64_t boundary);          /* no LazyReg crosses boundary */
    void     dropLazyRange(int slot, uint64_t first, uint64_t last);   /* caller holds fRw */
    void     freeLazySlot(int slot);                            /* tables already shut down */
    void     dropPage(Backing *b);
    static void releaseOwner(void *ctx, void *owner);
    amdhv::npt::Table *tableFor(uint32_t space);      /* caller holds fRw */

    uint64_t                  fId;
    task_t                    fOwner;
    IORWLock                 *fRw;
    IOLock                   *fRegLock;
    com_amdhv_AMDHVVm *fVcpus[AMDHV_MAX_VCPUS_PER_VM];
    amdhv::npt::Table           fNpt;
    amdhv::npt::Table           fSpaces[amdhv::space::kMax];
    amdhv::space::Pool          fSpaceIds;
    LazyReg                    *fLazy[1 + amdhv::space::kMax];   /* per-table lazy registrations */
    uint64_t                  fPagesMapped;
    uint32_t                  fLazyChunks;      /* live Backing chunks (quota in registerLazyLocked) */
    uint32_t                  fMaxLazyChunks;   /* fixed cap: 32768 chunks (64 GiB) */
    volatile uint64_t         fTlbGen;    /* bumped whenever the nested page tables change */
    hv_ion_grp_t             *fIon;       /* xnu's PIO notifier group, owned by this VM */
    amdhv::tsc::SyncCell      fTscSync;
};

class com_amdhv_AMDHVVm : public OSObject {
    OSDeclareDefaultStructors(com_amdhv_AMDHVVm)

public:
    /*
     * Fails with kIOReturnNotReady if SVM is not active on all CPUs and with
     * kIOReturnUnsupported if the CPU lacks NPT or NRIPS. With `shared` null a new VM is made (this is its first vCPU),
     * otherwise the vCPU joins that VM (kIOReturnNoResources when it is full).
     */
    static com_amdhv_AMDHVVm *create(const AMDHVInfo &info, task_t owner,
                                             com_amdhv_AMDHVVmShared *shared, IOReturn *err);

    com_amdhv_AMDHVVmShared *shared() const { return fShared; }
    uint32_t                         index() const { return fIndex; }

    /* Exit-info the in-kernel APIC produced on the last run, published to the ro page by the front end. */
    void setApicExitInfo(const AMDHVExitInfo &x) { fExitInfo = x; }
    AMDHVExitInfo takeApicExitInfo() { AMDHVExitInfo x = fExitInfo; fExitInfo = {}; return x; }

    bool init() override;
    void free() override;

    /* hv_vcpu_set_space: bind this vCPU to another guest address space (0 = the default one). */
    IOReturn setSpace(uint32_t space);
    uint32_t spaceId() const { return fSpace; }

    IOReturn getRegs(AMDHVRegs *out);
    IOReturn setRegs(const AMDHVRegs *in);
    IOReturn getControlRegs(uint64_t *rsp, uint64_t *rip, uint64_t *rflags);
    IOReturn run(bool skipInstruction, AMDHVExit *out, uint64_t deadline = 0);
    IOReturn runEx(const AMDHVRunIn *in, AMDHVRunOut *out, uint64_t deadline = 0);            /* apply, run, report in one call */

    /* The Hypervisor.framework (VMX-shaped) view of the guest. */
    IOReturn vmcsRead(uint32_t field, uint64_t *value);
    IOReturn vmcsWrite(uint32_t field, uint64_t value);
    /* Apply a batch of VMCS writes under one lock. Every write is attempted; `failed` counts
     * the refused ones, `firstFailed` is the index of the first refusal and `firstRc` its IOReturn. */
    IOReturn vmcsWriteMany(const AMDHVVmcsWrite *writes, uint32_t n, uint32_t *failed,
                           uint32_t *firstFailed, IOReturn *firstRc);

    /* Guest x87/SSE/AVX/AVX-512 state and XCR0. */
    IOReturn msrOp(uint32_t op, uint32_t msr, uint64_t value, uint64_t *out);
    /*
     * hv_vcpu_interrupt: no lock, called while another thread sits in run(). Besides raising the flag it sends an IPI to
     * the CPU the guest runs on: the physical interrupt makes VMRUN exit at once, instead of when the host happens to
     * take its next interrupt (up to 10 ms later, too slow for a guest that expects a 250-1000 Hz timer).
     */
    void     kick();
    void     exitGuestMode();
    uint64_t tscSyncApplied() const { return __atomic_load_n(&fTscSyncApplied, __ATOMIC_ACQUIRE); }
    /* hv_vcpu_invalidate_tlb: flush this vCPU's guest TLB on its next entry. */
    void     forceTlbFlush() { __atomic_store_n(&fForceTlbFlush, 1, __ATOMIC_RELEASE); }

    /* A VM created with HV_VM_ACCEL_APIC gives us its per-vCPU LAPIC model for MMIO emulation. */
    void     setApicModel(bool accel, amdhv::apic::LapicState *lapic,
                          amdhv::apic::IoApicState *ioapic)
    {
        fApicAccel = accel;
        fApicLapic = lapic;
        fApicIoApic = ioapic;
    }
    const amdhv::apic::LapicState *lapicState() const { return fApicLapic; }
    /* HV_VCPU_ACCEL_RDPMC: clear/set the RDPMC-exit primary control in the VMCS shadow so the
     * next applyControls() intercepts (or not) guest RDPMC exactly as the create flag asked. */
    void     setRdpmcAccel(bool accel);

    IOReturn getFpu(AMDHVFpuState *out);
    IOReturn setFpu(const AMDHVFpuState *in);
    /* Copy just the FP area (up to `cap` bytes) into dst and report XCR0; no intermediate buffer. */
    IOReturn getFpuArea(void *dst, uint32_t cap, uint64_t *xcr0);

    /*
     * hv_vcpu_get_exec_time reads two words straight out of the read-only shared page (offset 0 and
     * 8) and never traps. The front end copies exec time into offset 0 after every run and the
     * accumulated HLT idle time into offset 8.
     */
    uint64_t execTimeNs();

private:
    bool     setup();
    void     resetLocked(uint16_t cs, uint16_t ip);
    void     applyPendingTscSync(uint64_t hostTscLoss);
    void     dumpVmcb(const char *why);
    IOReturn speculationMsrOp(uint32_t op, uint32_t msr, uint64_t value, uint64_t *out);
    uint64_t guestSpecCtrl() const;
    bool     writeGuestSpecCtrl(uint64_t value);
    bool     writeGuestPredCmd(uint64_t value);
    IOReturn getRegsLocked(AMDHVRegs *out);
    IOReturn setRegsLocked(const AMDHVRegs *in);
    IOReturn vmcsWriteLocked(uint32_t field, uint64_t value);
    IOReturn runLocked(bool skipInstruction, AMDHVExit *out, uint64_t deadline);

    IOLock                   *fLock;
    com_amdhv_AMDHVVmShared *fShared;
    uint32_t                  fIndex;
    amdhv::PhysMem              fVmcb;
    amdhv::PhysMem              fHostVmcb;
    amdhv::PhysMem              fIopm;     /* 12 KiB, all ones: intercept every port */
    amdhv::PhysMem              fMsrpm;    /*  8 KiB, all ones: intercept every MSR  */
    amdhv::vmx::VmcsState       fVmcs;
    amdhv::PhysMem              fHostFpu, fGuestFpu, fScratchFpu;   /* XSAVE/FXSAVE areas, 4 KiB aligned */
    uint64_t                  fGuestXcr0;
    uint64_t                  fXcr0Supported;    /* CPUID.0xD.0 EDX:EAX */
    uint64_t                  fXcr0Allowed;      /* guest XCR0 cap covered by fFpuSize */
    bool                      fHasXsave;         /* CPU+OS support XSAVE/XRSTOR/XGETBV/XSETBV */
    uint32_t                  fMxcsrMask;        /* MXCSR bits supported by host FPU (0xFFBF default) */
    bool                      fHasTscAux;        /* the CPU has RDTSCP, so IA32_TSC_AUX */
    bool                      fTscNative;        /* the client asked for native MSR 0x10: run() emulates it in-kernel */
    bool                      fApicAccel;        /* HV_VM_ACCEL_APIC: emulate APIC MMIO exits in-kernel */
    amdhv::apic::LapicState  *fApicLapic;        /* owned by the front end's HvVcpu */
    amdhv::apic::IoApicState *fApicIoApic;       /* owned by the front end's HvVm */
    AMDHVExitInfo             fExitInfo;         /* pending HV_VM_EXITINFO_* payload for this vCPU */
    uint32_t                  fFpuSize;
    uint32_t                  fKick;             /* written by kick() on another thread: atomic builtins only */
    volatile uint32_t         fForceTlbFlush;    /* hv_vcpu_invalidate_tlb asked for a flush */
    uint64_t                  fTlbGenSeen;       /* the tlbGen this vCPU last flushed for */
    uint64_t                  fSleepEpoch;       /* svm::sleepEpoch() this VMCB was last valid for */
    uint64_t                  fTscSyncApplied;
    uint32_t                  fAsid;             /* this vCPU's SVM ASID (0 = none, share the host's) */
    volatile uint32_t         fSpace;            /* hv_vm_space_t this vCPU runs in (0 = default) */
    bool                      fHasFlushByAsid;   /* CPUID Fn8000_000A EDX bit 6: TLB_CONTROL 3 is valid */
    bool                      fHasVmcbClean;     /* CPUID Fn8000_000A EDX bit 5: VMCB clean bits are valid */
    bool                      fHasDecodeAssists; /* CPUID Fn8000_000A EDX bit 7: VMCB 0x0D1 holds the faulting instruction */
    bool                      fHasPauseFilter;   /* CPUID Fn8000_000A EDX bit 10: pause filter count */
    bool                      fHasPauseThresh;   /* CPUID Fn8000_000A EDX bit 12: advanced pause filter */
    bool                      fAsidMode;         /* amdhv_asid=0: flush on every entry, as before */
    int                       fLastCpu;          /* CPU this vCPU last entered the guest on, -1 = none */
    int                       fRunCpu;           /* CPU inside VMRUN, -1 when none; atomic: kick() reads it from another thread */
    amdhv::msr::SpecCtrlCaps    fSpecCaps;
    uint64_t                  fSoftwareSwappedSpecCtrl;
    amdhv::GuestGprs            fGprs;
    bool                      fFirstRun;
    bool                      fHaveNextRip;
    bool                      fHaveHltShadowTs;  /* a shadowed HLT return has been observed */
    uint64_t                  fHltShadowTs;      /* its time in ns, for storm-only backoff */
    uint64_t                  fExecAbs;          /* total time inside VMRUN, mach absolute units */
};

#endif /* AMDHV_VM_HPP */
