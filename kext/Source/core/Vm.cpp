#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>

#include "KernelDecls.hpp"
#include "Frontend.hpp"
#include "HvRuntimeControl.hpp"
#include "Asid.hpp"
#include "MsrMap.hpp"
#include "RunDeadline.hpp"
#include "SleepPolicy.hpp"
#include "TlbPolicy.hpp"
#include "X86.hpp"
#include "Log.hpp"
#include "SVM.hpp"
#include "Vm.hpp"
#include "ApicMmio.hpp"

#define super OSObject

OSDefineMetaClassAndStructors(com_amdhv_AMDHVVm, OSObject)

using namespace amdhv;
using namespace amdhv::vmcb;

/* SvmRun.S addresses these by hand. */
static_assert(offsetof(GuestGprs, rbx) == 0, "GuestGprs layout");
static_assert(offsetof(GuestGprs, rcx) == 8, "GuestGprs layout");
static_assert(offsetof(GuestGprs, rdx) == 16, "GuestGprs layout");
static_assert(offsetof(GuestGprs, rsi) == 24, "GuestGprs layout");
static_assert(offsetof(GuestGprs, rdi) == 32, "GuestGprs layout");
static_assert(offsetof(GuestGprs, rbp) == 40, "GuestGprs layout");
static_assert(offsetof(GuestGprs, r8) == 48, "GuestGprs layout");
static_assert(offsetof(GuestGprs, r15) == 104, "GuestGprs layout");
static_assert(sizeof(GuestGprs) == 112, "GuestGprs layout");


namespace {

const uint64_t kGuestPat = 0x0007040600070406ull;   /* power-on default PAT */


/**
 * @brief Set Seg.
 *
 * @param s State object to operate on.
 * @param selector Segment selector.
 * @param base Base address.
 * @param limit Segment limit.
 * @param attrib Segment attribute bits.
 */
void setSeg(Seg &s, uint16_t selector, uint64_t base, uint32_t limit, uint16_t attrib)
{
    s.selector = selector;
    s.base     = base;
    s.limit    = limit;
    s.attrib   = attrib;
}


/* The ASID pool is host-wide (an ASID belongs to the CPU, not to a VM), so it has one lock. */
amdhv::asid::Pool gAsidPool;
IOLock *gAsidLock = nullptr;
bool    gAsidReady = false;

/**
 * @brief Return the lazily created ASID pool lock.
 */
IOLock *asidLock()
{
    if (!gAsidLock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, &gAsidLock))
            IOLockFree(l);
    }
    return gAsidLock;
}

/**
 * @brief Reserve a free ASID from the host-wide pool.
 *
 * @return The uint32_t result.
 */
uint32_t asidAlloc()
{
    IOLock *l = asidLock();
    if (!l)
        return 0;
    IOLockLock(l);
    if (!gAsidReady) {
        const uint32_t asidCount = amdhv::svm::commonAsidCount();
        if (asidCount < 2) {
            IOLockUnlock(l);
            return 0;
        }
        gAsidPool.init(asidCount);
        gAsidReady = true;
    }
    const uint32_t id = gAsidPool.alloc();
    IOLockUnlock(l);
    return id;
}

/**
 * @brief Return an ASID to the host-wide pool.
 *
 * @param id Identifier.
 */
void asidFree(uint32_t id)
{
    if (!id)
        return;
    IOLock *l = asidLock();
    if (!l)
        return;
    IOLockLock(l);
    gAsidPool.free(id);
    IOLockUnlock(l);
}

amdhv::msr::SpecCtrlCaps hostSpecCtrlCaps(uint32_t svmFeatures)
{
    uint32_t r[4];
    amdhv_cpuid(0x80000000u, 0, r);
    if (r[0] < 0x80000008u)
        return amdhv::msr::specCtrlCaps(0, svmFeatures);
    amdhv_cpuid(0x80000008u, 0, r);
    return amdhv::msr::specCtrlCaps(r[1], svmFeatures);
}

} // namespace

/* ---- one vCPU ---- */

com_amdhv_AMDHVVm *com_amdhv_AMDHVVm::create(const AMDHVInfo &info, task_t owner,
                                                             com_amdhv_AMDHVVmShared *shared, IOReturn *err)
{
    if (info.nCpusSvmActive == 0 || info.nCpusSvmActive != info.nCpusSvmUsable) {
        AMDHV_WARN("VmCreate: SVM is not active on all CPUs (%u of %u), boot with amdhv_enable_svm=1",
                 info.nCpusSvmActive, info.nCpusSvmUsable);
        *err = kIOReturnNotReady;
        return nullptr;
    }
    if (!(info.svmFeatures & AMDHV_SVM_FEAT_NP) || !(info.svmFeatures & AMDHV_SVM_FEAT_NRIPS)) {
        AMDHV_ERR("VmCreate: CPU needs NPT and NRIPS (features=0x%x)", info.svmFeatures);
        *err = kIOReturnUnsupported;
        return nullptr;
    }
    if (info.numAsids < 2) {
        /* ASID 0 is the host's; the guest uses 1. */
        AMDHV_ERR("VmCreate: CPU offers %u ASIDs, need at least 2", info.numAsids);
        *err = kIOReturnUnsupported;
        return nullptr;
    }
    /* APM 15.25.8: with host EFER.NXE clear, every NPT mapping is executable regardless of its NX
     * bit. Refuse the VM rather than silently ignoring the client's execute permissions. */
    if (!(amdhv_rdmsr(AMDHV_MSR_EFER) & AMDHV_EFER_NXE)) {
        AMDHV_ERR("VmCreate: host EFER.NXE is clear, NPT cannot enforce execute permission");
        *err = kIOReturnUnsupported;
        return nullptr;
    }

    /* A vCPU may join only its owner's VM (the fOwner invariant in Vm.hpp). */
    if (shared && shared->ownerTask() != owner) {
        *err = kIOReturnNotPermitted;
        return nullptr;
    }
    com_amdhv_AMDHVVmShared *sh = shared;
    if (sh)
        sh->retain();
    else
        sh = com_amdhv_AMDHVVmShared::create(owner, err);
    if (!sh)
        return nullptr;

    com_amdhv_AMDHVVm *vm = OSTypeAlloc(com_amdhv_AMDHVVm);
    if (!vm) {
        sh->release();
        *err = kIOReturnNoMemory;
        return nullptr;
    }
    vm->fShared = sh;                  /* the vCPU owns this reference from now on */
    if (!vm->init()) {
        vm->release();
        *err = kIOReturnNoMemory;
        return nullptr;
    }
    vm->fHasFlushByAsid = (info.svmFeatures & AMDHV_SVM_FEAT_FLUSH_BY_ASID) != 0;
    vm->fHasVmcbClean   = (info.svmFeatures & AMDHV_SVM_FEAT_VMCB_CLEAN) != 0;
    vm->fHasDecodeAssists = (info.svmFeatures & AMDHV_SVM_FEAT_DECODE_ASSISTS) != 0;
    vm->fHasPauseFilter = (info.svmFeatures & AMDHV_SVM_FEAT_PAUSE_FILTER) != 0;
    vm->fHasPauseThresh = (info.svmFeatures & AMDHV_SVM_FEAT_PAUSE_THRESH) != 0;
    vm->fSpecCaps       = hostSpecCtrlCaps(info.svmFeatures);
    IOReturn arc = sh->attach(vm, &vm->fIndex);
    if (arc != kIOReturnSuccess) {
        AMDHV_WARN("VmCreate: VM %llu has no room for another vCPU", (unsigned long long)sh->id());
        vm->release();
        *err = arc;
        return nullptr;
    }
    /*
     * One ASID per vCPU, like KVM: two vCPUs of the same VM can be in different address spaces
     * (different guest CR3) at the same time, and a shared ASID would let one vCPU's translations be
     * used by the other on a CPU where both have run. ASID 0 is the host's and VMRUN rejects it
     * (APM 15.5.1), so an empty pool fails the vCPU.
     */
    vm->fAsid = asidAlloc();
    if (!vm->fAsid) {
        AMDHV_ERR("VmCreate: no ASID left for vCPU %u of VM %llu", vm->fIndex, (unsigned long long)sh->id());
        vm->release();
        *err = kIOReturnNoResources;
        return nullptr;
    }
    if (!vm->setup()) {
        vm->release();
        *err = kIOReturnNoMemory;
        return nullptr;
    }

    AMDHV_STAT_INC(vmCreates);
    *err = kIOReturnSuccess;
    return vm;
}

bool com_amdhv_AMDHVVm::init()
{
    fAsid = 0;                     /* free() must not return a garbage ASID if super::init() fails */
    fSpace = 0;                    /* the default address space until hv_vcpu_set_space */
    if (!super::init())
        return false;

    /* free() must be safe after any partial failure in setup(), so do not rely on zeroed allocations. */
    com_amdhv_AMDHVVmShared *keep = fShared;       /* set by create() before init() */
    bzero(&fVmcb, sizeof(fVmcb));
    bzero(&fHostVmcb, sizeof(fHostVmcb));
    bzero(&fIopm, sizeof(fIopm));
    bzero(&fMsrpm, sizeof(fMsrpm));
    fShared      = keep;
    fIndex       = ~0u;
    bzero(&fGprs, sizeof(fGprs));
    bzero(&fHostFpu, sizeof(fHostFpu));
    bzero(&fGuestFpu, sizeof(fGuestFpu));
    bzero(&fScratchFpu, sizeof(fScratchFpu));
    fGuestXcr0     = amdhv::fpu::XCR0_X87;
    fXcr0Supported = 0;
    fXcr0Allowed   = 0;
    fHasXsave      = false;
    fMxcsrMask     = 0xFFBF;       /* default when FXSAVE image reports 0 */
    fFpuSize       = 0;
    __atomic_store_n(&fKick, 0, __ATOMIC_RELAXED);
    fHasTscAux     = false;
    fTscNative     = false;
    fApicAccel     = false;
    fApicLapic     = nullptr;
    fApicIoApic    = nullptr;
    fForceTlbFlush = 0;
    fTlbGenSeen    = 0;           /* 0 != fTlbGen (starts at 1): the first run flushes */
    fSleepEpoch    = svm::sleepEpoch();
    fTscSyncApplied = 0;
    fHasFlushByAsid = false;     /* create() fills this in from CPUID before setup() */
    fHasVmcbClean   = false;      /* same */
    fHasPauseFilter = false;      /* same */
    fHasPauseThresh = false;      /* same */
    fSpecCaps       = amdhv::msr::specCtrlCaps(0, 0);
    fSoftwareSwappedSpecCtrl = 0;
    fLastCpu      = -1;          /* no CPU has cached this ASID yet: the first run flushes */
    {
        uint32_t asidMode = 1;
        PE_parse_boot_argn("amdhv_asid", &asidMode, sizeof(asidMode));
        fAsidMode = asidMode != 0;
    }
    __atomic_store_n(&fRunCpu, -1, __ATOMIC_RELAXED);
    fFirstRun    = true;
    fHaveNextRip = false;
    fHaveHltShadowTs = false;
    fHltShadowTs = 0;
    fExecAbs     = 0;

    fLock = IOLockAlloc();
    fVmcs.setTprShadow(amdhv::hv::tprShadow());
    return fLock != nullptr;
}

void com_amdhv_AMDHVVm::free()
{
    if (fShared) {
        if (fIndex != ~0u)
            fShared->detach(this);
    }
    if (fAsid) {
        asidFree(fAsid);
        fAsid = 0;
    }
    physFree(&fScratchFpu);
    physFree(&fGuestFpu);
    physFree(&fHostFpu);
    physFree(&fMsrpm);
    physFree(&fIopm);
    physFree(&fHostVmcb);
    physFree(&fVmcb);
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    if (fShared) {                    /* last: the page tables go when the last vCPU is gone */
        fShared->release();
        fShared = nullptr;
    }
    super::free();
}

bool com_amdhv_AMDHVVm::setup()
{
    if (!physAlloc(&fVmcb, 4096) || !physAlloc(&fHostVmcb, 4096) || !physAlloc(&fIopm, 12288) ||
        !physAlloc(&fMsrpm, 8192))
        return false;

    {
        uint32_t r[4];
        amdhv_cpuid(0x80000001u, 0, r);
        fHasTscAux = (r[3] >> 27) & 1;           /* RDTSCP */
    }

    /* Extended state areas. Size for the guest XCR0 subset allowed on this host (including lazy
     * AVX-512 on Zen 4/5) without inflating for disabled features such as PKRU on Zen 3 or failing
     * on future CPUs whose full CPUID(0xD,0).ECX exceeds AMDHV_FPU_AREA_MAX. Pre-XSAVE CPUs
     * (e.g. K10/Fam12/Bobcat with SVM+NP+NRIPS) fall back to legacy FXSAVE/FXRSTOR (512 bytes). */
    {
        uint32_t r[4];
        amdhv_cpuid(1, 0, r);
        fHasXsave = ((r[2] & (1u << 26)) != 0) && ((r[2] & (1u << 27)) != 0); /* XSAVE && OSXSAVE */
        if (fHasXsave) {
            amdhv_cpuid(0xD, 0, r);
            fXcr0Supported = ((uint64_t)r[3] << 32) | r[0];
            fXcr0Allowed   = amdhv::fpu::guestXcr0Allowed(fXcr0Supported, amdhv::fpu::xgetbv0());
            fFpuSize       = amdhv::fpu::xsaveSizeForMask(r[1], fXcr0Allowed, [](uint32_t subleaf, uint32_t &sz, uint32_t &off) {
                uint32_t leaf[4];
                amdhv_cpuid(0xD, subleaf, leaf);
                if (leaf[2] & 1u)                      /* IA32_XSS supervisor component, not XCR0 */
                    return false;
                sz  = leaf[0];
                off = leaf[1];
                return true;
            });
            if (fFpuSize < amdhv::fpu::kHeaderEnd || fFpuSize > AMDHV_FPU_AREA_MAX) {
                AMDHV_ERR("VM: XSAVE area of %u bytes is not supported (limit %u)", fFpuSize, AMDHV_FPU_AREA_MAX);
                return false;
            }
        } else {
            fXcr0Supported = amdhv::fpu::XCR0_X87;    /* legacy x87 only; no XCR0 */
            fXcr0Allowed   = amdhv::fpu::XCR0_X87;
            fFpuSize       = static_cast<uint32_t>(amdhv::fpu::kFxSaveSize);
        }
        if (!physAlloc(&fHostFpu, 4096) || !physAlloc(&fGuestFpu, 4096) || !physAlloc(&fScratchFpu, 4096))
            return false;
        if (fHasXsave) {
            amdhv::fpu::initArea((uint8_t *)fGuestFpu.va, 4096);
        } else {
            /* FXSAVE has no XSTATE_BV init semantics; FCW/MXCSR must be initialized explicitly. */
            amdhv::fpu::initFxSaveArea((uint8_t *)fGuestFpu.va, 4096);
        }
        /* Capture host MXCSR_MASK (FXSAVE bytes 28..31). Zero means default 0xFFBF (Intel SDM). */
        {
            const bool wasTs = amdhv::fpu::clearTs();
            if (fHasXsave)
                amdhv::fpu::xsave(fScratchFpu.va, amdhv::fpu::xgetbv0());
            else
                amdhv::fpu::fxsave(fScratchFpu.va);
            memcpy(&fMxcsrMask, (uint8_t *)fScratchFpu.va + 28, sizeof(fMxcsrMask));
            if (fMxcsrMask == 0)
                fMxcsrMask = 0xFFBF;
            /* Restore host state (identity save/restore). */
            if (fHasXsave)
                amdhv::fpu::xrstor(fScratchFpu.va, amdhv::fpu::xgetbv0());
            else
                amdhv::fpu::fxrstor(fScratchFpu.va);
            amdhv::fpu::restoreTs(wasTs);
        }
        fGuestXcr0 = amdhv::fpu::XCR0_X87;
    }

    fVmcs.attach((amdhv::vmcb::Vmcb *)fVmcb.va);
    fVmcs.setPauseFilter(fHasPauseFilter, fHasPauseThresh);

    /* Intercept every I/O port and every MSR: userland decides what the guest may touch. */
    memset(fIopm.va, 0xFF, fIopm.size);
    memset(fMsrpm.va, 0xFF, fMsrpm.size);

    fFirstRun = true;
    fSpace = 0;
    resetLocked(0, 0);
    applyPendingTscSync(svm::hostTscLoss());
    AMDHV_INFO("vCPU %u of VM %llu created", fIndex, (unsigned long long)fShared->id());
    return true;
}

IOReturn com_amdhv_AMDHVVm::setSpace(uint32_t space)
{
    IOLockLock(fLock);
    /*
     * Hold fRw for the whole lookup+bind. spaceDestroy() takes fRw write and checks
     * spaceInUse(); without this, it could free the NPT root between spaceRoot() and the
     * fSpace/nestedCr3 update, leaving this vCPU running with a dangling N_CR3.
     * Lock order fLock -> fRw matches run()/spacePerm().
     */
    IORWLockRead(fShared->rw());
    uint64_t root = 0;
    IOReturn rc = kIOReturnSuccess;
    if (!fShared->spaceRootLocked(space, &root)) {
        rc = kIOReturnBadArgument;
    } else if (space != fSpace) {
        fSpace = space;
        ((Vmcb *)fVmcb.va)->control.nestedCr3 = root;
        fVmcs.markDirty(CLEAN_NP);      /* N_CR3 lives in the nested-paging clean group */
        fForceTlbFlush = 1;             /* translations of the old space must not survive */
    }
    IORWLockUnlock(fShared->rw());
    IOLockUnlock(fLock);
    return rc;
}

/* Real-mode reset state. Caller holds the lock (or is still constructing). */
void com_amdhv_AMDHVVm::resetLocked(uint16_t cs, uint16_t ip)
{
    Vmcb *v = (Vmcb *)fVmcb.va;
    bzero(v, sizeof(*v));
    bzero(&fGprs, sizeof(fGprs));

    Control &c = v->control;
    c.clean         = 0;             /* every group is dirty on a fresh VMCB */
    c.interceptDr   = 0xFFFFFFFFu;   /* DR0-3 are not swapped by VMRUN, never let the guest touch them */
    c.interceptVec3 = V3_INTR | V3_NMI | V3_SMI | V3_INIT | V3_CPUID | V3_INVD | V3_HLT | V3_IOIO |
                      V3_MSR | V3_SHUTDOWN;
    c.interceptVec4 = V4_VMRUN | V4_VMMCALL | V4_VMLOAD | V4_VMSAVE | V4_STGI | V4_CLGI |
                      V4_SKINIT | V4_WBINVD | V4_MONITOR | V4_MWAIT;
    c.iopmBasePa    = fIopm.pa;
    c.msrpmBasePa   = fMsrpm.pa;
    c.asid          = fAsid;                   /* per vCPU, never the host's 0 */
    c.tlbCtl        = (fAsid && fHasFlushByAsid) ? TLB_FLUSH_BY_ASID : TLB_FLUSH_ALL;
    fTlbGenSeen     = 0;
    fForceTlbFlush  = 1;                       /* a reset VMCB must not reuse an old translation */
    fLastCpu        = -1;
    c.intCtl        = INT_CTL_V_INTR_MASKING;  /* guest EFLAGS.IF does not gate host interrupts */
    c.nestedCtl     = NESTED_CTL_NP_ENABLE;
    uint64_t nestedRoot = 0;
    if (!fShared->spaceRoot(fSpace, &nestedRoot)) {
        fSpace = 0;
        fShared->spaceRoot(0, &nestedRoot);
    }
    c.nestedCr3     = nestedRoot;

    Save &s = v->save;
    setSeg(s.es, 0, 0, 0xFFFF, ATTR_REAL_DATA);
    setSeg(s.ss, 0, 0, 0xFFFF, ATTR_REAL_DATA);
    setSeg(s.ds, 0, 0, 0xFFFF, ATTR_REAL_DATA);
    setSeg(s.fs, 0, 0, 0xFFFF, ATTR_REAL_DATA);
    setSeg(s.gs, 0, 0, 0xFFFF, ATTR_REAL_DATA);
    setSeg(s.cs, cs, (uint64_t)cs << 4, 0xFFFF, ATTR_REAL_CODE);
    setSeg(s.gdtr, 0, 0, 0xFFFF, 0);
    setSeg(s.idtr, 0, 0, 0xFFFF, 0);
    setSeg(s.ldtr, 0, 0, 0xFFFF, ATTR_LDT);
    setSeg(s.tr, 0, 0, 0xFFFF, ATTR_TSS_BUSY);

    s.cpl    = 0;
    s.efer   = EFER_SVME;      /* mandatory */
    s.cr0    = 0x10;           /* ET, real mode, caches on */
    s.cr3    = 0;
    s.cr4    = 0;
    s.dr6    = 0xFFFF0FF0ull;
    s.dr7    = 0x400;
    s.rflags = 0x2;
    s.rip    = ip;
    s.rsp    = 0;
    s.rax    = 0;
    s.gPat   = kGuestPat;
    s.specCtrl = 0;
    fSoftwareSwappedSpecCtrl = 0;

    fHaveNextRip = false;
    fVmcs.reset();
    fVmcs.adoptHostTscLoss(svm::hostTscLoss());
    if (fGuestFpu.va) {
        amdhv::fpu::initArea((uint8_t *)fGuestFpu.va, 4096);
        fGuestXcr0 = amdhv::fpu::XCR0_X87;
    }
}

static inline IOReturn vmcsResultIo(amdhv::vmx::Result r)
{
    switch (r) {
    case amdhv::vmx::R_OK:        return kIOReturnSuccess;
    case amdhv::vmx::R_READ_ONLY: return kIOReturnNotWritable;
    default:                      return kIOReturnBadArgument;
    }
}

IOReturn com_amdhv_AMDHVVm::getRegsLocked(AMDHVRegs *out)
{
    const Vmcb *v = (const Vmcb *)fVmcb.va;
    out->rax = v->save.rax;
    out->rbx = fGprs.rbx;
    out->rcx = fGprs.rcx;
    out->rdx = fGprs.rdx;
    out->rsi = fGprs.rsi;
    out->rdi = fGprs.rdi;
    out->rbp = fGprs.rbp;
    out->rsp = v->save.rsp;
    out->r8  = fGprs.r8;
    out->r9  = fGprs.r9;
    out->r10 = fGprs.r10;
    out->r11 = fGprs.r11;
    out->r12 = fGprs.r12;
    out->r13 = fGprs.r13;
    out->r14 = fGprs.r14;
    out->r15 = fGprs.r15;
    out->rip    = v->save.rip;
    out->rflags = v->save.rflags;
    return kIOReturnSuccess;
}

IOReturn com_amdhv_AMDHVVm::getRegs(AMDHVRegs *out)
{
    IOLockLock(fLock);
    IOReturn rc = getRegsLocked(out);
    IOLockUnlock(fLock);
    return rc;
}

IOReturn com_amdhv_AMDHVVm::getControlRegs(uint64_t *rsp, uint64_t *rip, uint64_t *rflags)
{
    IOLockLock(fLock);
    const Vmcb *v = (const Vmcb *)fVmcb.va;
    *rsp = v->save.rsp;
    *rip = v->save.rip;
    *rflags = v->save.rflags;
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn com_amdhv_AMDHVVm::setRegsLocked(const AMDHVRegs *in)
{
    Vmcb *v = (Vmcb *)fVmcb.va;
    v->save.rax = in->rax;
    fGprs.rbx = in->rbx;
    fGprs.rcx = in->rcx;
    fGprs.rdx = in->rdx;
    fGprs.rsi = in->rsi;
    fGprs.rdi = in->rdi;
    fGprs.rbp = in->rbp;
    v->save.rsp = in->rsp;
    fGprs.r8  = in->r8;
    fGprs.r9  = in->r9;
    fGprs.r10 = in->r10;
    fGprs.r11 = in->r11;
    fGprs.r12 = in->r12;
    fGprs.r13 = in->r13;
    fGprs.r14 = in->r14;
    fGprs.r15 = in->r15;
    /*
     * Writing back the registers you just read (the usual "answer CPUID" dance)
     * must not cancel a pending skip. Only a changed RIP means userland moved
     * the guest itself.
     */
    if (v->save.rip != in->rip)
        fHaveNextRip = false;
    v->save.rip    = in->rip;
    fVmcs.write(amdhv::vmx::F_GUEST_RFLAGS, in->rflags | 0x2);   /* bit 1 is always set */
    return kIOReturnSuccess;
}

IOReturn com_amdhv_AMDHVVm::setRegs(const AMDHVRegs *in)
{
    IOLockLock(fLock);
    IOReturn rc = setRegsLocked(in);
    IOLockUnlock(fLock);
    return rc;
}

/*
 * At most one kick IPI per CPU is in flight: mp_cpus_call draws from a small pool in the kernel, and the handler may run
 * after the VM that asked for it is gone, so it only touches this array, never the VM.
 */
static volatile uint8_t gKickInFlight[64];

/**
 * @brief Clear the in-flight kick flag on the target CPU.
 */
static void kickAction(void *)
{
    int cpu = cpu_number();
    if (cpu >= 0 && cpu < 64)
        gKickInFlight[cpu] = 0;
}

void com_amdhv_AMDHVVm::kick()
{
    __atomic_store_n(&fKick, 1, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    /* A vCPU parked across host sleep waits on an event; a kick must end that wait. */
    if (amdhv::svm::isSuspended())
        amdhv::svm::wakeSuspendWaiters();
    exitGuestMode();
}

void com_amdhv_AMDHVVm::exitGuestMode()
{
    int cpu = __atomic_load_n(&fRunCpu, __ATOMIC_ACQUIRE);
    if (cpu >= 0 && cpu < 64 && __sync_bool_compare_and_swap(&gKickInFlight[cpu], 0, 1))
        mp_cpus_call(1ull << cpu, 2 /* NOSYNC */, kickAction, nullptr);
}

void com_amdhv_AMDHVVm::applyPendingTscSync(uint64_t hostTscLoss)
{
    amdhv::tsc::Sync sync;
    if (!fShared->readTscSync(&sync) || sync.generation == fTscSyncApplied)
        return;
    fVmcs.loadTscOffset(amdhv::tsc::syncedOffset(sync, hostTscLoss), hostTscLoss);
    __atomic_store_n(&fTscSyncApplied, sync.generation, __ATOMIC_RELEASE);
}

uint64_t com_amdhv_AMDHVVm::execTimeNs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(fExecAbs, &ns);
    return ns;
}

void com_amdhv_AMDHVVm::setRdpmcAccel(bool accel)
{
    uint64_t cpu = fVmcs.get(amdhv::vmx::F_CPU_BASED);
    cpu          = accel ? (cpu & ~(uint64_t)amdhv::vmx::CPU_RDPMC_EXIT) : (cpu | amdhv::vmx::CPU_RDPMC_EXIT);
    fVmcs.write(amdhv::vmx::F_CPU_BASED, cpu);
}

IOReturn com_amdhv_AMDHVVm::msrOp(uint32_t op, uint32_t msrNum, uint64_t value, uint64_t *out)
{
    using namespace amdhv::msr;
    Info mi = info(msrNum);
    if (mi.kind == K_UNKNOWN)
        return kIOReturnBadArgument;
    if (mi.kind == K_SPEC_CTRL || mi.kind == K_PRED_CMD)
        return speculationMsrOp(op, msrNum, value, out);

    IOReturn rc = kIOReturnSuccess;
    IOLockLock(fLock);
    fVmcs.compensateHostTscLoss(svm::hostTscLoss());
    switch (op) {
    case AMDHV_MSR_READ: {
        uint64_t tsc = 0;
        if (mi.kind == K_TSC) {
            uint32_t lo, hi;
            __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
            tsc = ((uint64_t)hi << 32) | lo;
        }
        *out = 0;
        if (fVmcs.readMsr(msrNum, tsc, out) != amdhv::vmx::R_OK)
            rc = kIOReturnBadArgument;
        break;
    }
    case AMDHV_MSR_WRITE: {
        uint64_t tsc = 0;
        if (mi.kind == K_TSC) {
            uint32_t lo, hi;
            __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
            tsc = ((uint64_t)hi << 32) | lo;
        }
        if (fVmcs.writeMsr(msrNum, tsc, value) != amdhv::vmx::R_OK)
            rc = kIOReturnBadArgument;
        else if (mi.kind == K_EFER)
            __atomic_store_n(&fForceTlbFlush, 1, __ATOMIC_RELEASE);   /* paging mode changed */
        break;
    }
    case AMDHV_MSR_NATIVE_ENABLE:
    case AMDHV_MSR_NATIVE_DISABLE: {
        const bool enable = op == AMDHV_MSR_NATIVE_ENABLE;
        if (mi.kind == K_TSC)
            fTscNative = enable;   /* run() must emulate RDMSR/WRMSR 10h while the client thinks it is native */
        /* The guest EFER must keep SVME set, so it can never be written without an exit. */
        if (mi.kind == K_EFER)
            rc = kIOReturnBadArgument;
        else if (enable && amdhv::msr::mustIntercept(msrNum, fSpecCaps)) {
            /* Answer success so the client believes the MSR is native, but leave the MSRPM intercept
             * set: run() emulates the access. TSC is the one that would corrupt the host: SVM applies
             * TSC_OFFSET to reads only, so a native WRMSR 10h writes the physical TSC. */
        } else if (!setNative((uint8_t *)fMsrpm.va, msrNum, enable))
            rc = kIOReturnBadArgument;
        break;
    }
    default:
        rc = kIOReturnBadArgument;
    }
    IOLockUnlock(fLock);
    return rc;
}

IOReturn com_amdhv_AMDHVVm::speculationMsrOp(uint32_t op, uint32_t msrNum, uint64_t value, uint64_t *out)
{
    using namespace amdhv::msr;
    const Kind kind = info(msrNum).kind;
    if (!hostHasSpeculationMsr(kind, fSpecCaps))
        return kIOReturnBadArgument;

    IOReturn rc = kIOReturnSuccess;
    IOLockLock(fLock);
    switch (op) {
    case AMDHV_MSR_READ:
        if (kind == K_SPEC_CTRL)
            *out = guestSpecCtrl();
        else
            rc = kIOReturnBadArgument;
        break;
    case AMDHV_MSR_WRITE: {
        const bool accepted = kind == K_SPEC_CTRL ? writeGuestSpecCtrl(value) : writeGuestPredCmd(value);
        if (!accepted)
            rc = kIOReturnBadArgument;
        break;
    }
    case AMDHV_MSR_NATIVE_ENABLE:
    case AMDHV_MSR_NATIVE_DISABLE: {
        const bool enable = op == AMDHV_MSR_NATIVE_ENABLE;
        const bool keepIntercept = enable && mustIntercept(msrNum, fSpecCaps);
        if (!keepIntercept && !setNative((uint8_t *)fMsrpm.va, msrNum, enable))
            rc = kIOReturnBadArgument;
        break;
    }
    default:
        rc = kIOReturnBadArgument;
    }
    IOLockUnlock(fLock);
    return rc;
}

uint64_t com_amdhv_AMDHVVm::guestSpecCtrl() const
{
    if (fSpecCaps.hostSwapsSpecCtrl)
        return ((const Vmcb *)fVmcb.va)->save.specCtrl;
    return fSoftwareSwappedSpecCtrl;
}

bool com_amdhv_AMDHVVm::writeGuestSpecCtrl(uint64_t value)
{
    if (!amdhv::msr::specCtrlValueValid(value, fSpecCaps))
        return false;
    if (fSpecCaps.hostSwapsSpecCtrl)
        ((Vmcb *)fVmcb.va)->save.specCtrl = value;
    else
        fSoftwareSwappedSpecCtrl = value;
    return true;
}

bool com_amdhv_AMDHVVm::writeGuestPredCmd(uint64_t value)
{
    if (!amdhv::msr::predCmdValueValid(value, fSpecCaps))
        return false;
    if (value & amdhv::msr::PRED_CMD_IBPB)
        amdhv_wrmsr(amdhv::msr::MSR_PRED_CMD, amdhv::msr::PRED_CMD_IBPB);
    return true;
}

IOReturn com_amdhv_AMDHVVm::getFpu(AMDHVFpuState *out)
{
    IOLockLock(fLock);
    out->xcr0 = fGuestXcr0;
    out->size = fFpuSize;
    out->reserved = 0;
    bcopy(fGuestFpu.va, out->area, fFpuSize);
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn com_amdhv_AMDHVVm::getFpuArea(void *dst, uint32_t cap, uint64_t *xcr0)
{
    IOLockLock(fLock);
    const uint32_t n = fFpuSize < cap ? fFpuSize : cap;
    bcopy(fGuestFpu.va, dst, n);
    *xcr0 = fGuestXcr0;
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn com_amdhv_AMDHVVm::setFpu(const AMDHVFpuState *in)
{
    /* Everything XRSTOR/FXRSTOR or XSETBV would fault on is refused here: a fault in the kernel is a panic. */
    if (in->size != fFpuSize)
        return kIOReturnBadArgument;
    if (!fHasXsave) {
        if (in->xcr0 != amdhv::fpu::XCR0_X87)
            return kIOReturnBadArgument;
        uint32_t mxcsr;
        memcpy(&mxcsr, in->area + amdhv::fpu::kMxcsrOffset, sizeof(mxcsr));
        const uint32_t mxcsrMask = (fMxcsrMask == 0) ? 0xFFBFu : fMxcsrMask;
        if ((mxcsr & ~0xFFFFu) || (mxcsr & ~mxcsrMask))
            return kIOReturnBadArgument;
        IOLockLock(fLock);
        fGuestXcr0 = amdhv::fpu::XCR0_X87;
        bcopy(in->area, fGuestFpu.va, fFpuSize);
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }
    const uint64_t hostX = amdhv::fpu::xgetbv0();
    const uint64_t allowedX = amdhv::fpu::guestXcr0Allowed(fXcr0Supported, hostX) & fXcr0Allowed;
    if (!amdhv::fpu::validXcr0(in->xcr0, fXcr0Supported) || (in->xcr0 & ~allowedX) ||
        !amdhv::fpu::validArea(in->area, fFpuSize, in->xcr0 | amdhv::fpu::XCR0_X87 | amdhv::fpu::XCR0_SSE, fMxcsrMask))
        return kIOReturnBadArgument;
    IOLockLock(fLock);
    fGuestXcr0 = in->xcr0;
    bcopy(in->area, fGuestFpu.va, fFpuSize);
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn com_amdhv_AMDHVVm::vmcsRead(uint32_t field, uint64_t *value)
{
    IOLockLock(fLock);
    fVmcs.compensateHostTscLoss(svm::hostTscLoss());
    amdhv::vmx::Result r = fVmcs.read(field, value);
    IOLockUnlock(fLock);
    return r == amdhv::vmx::R_OK ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn com_amdhv_AMDHVVm::runEx(const AMDHVRunIn *in, AMDHVRunOut *out, uint64_t deadline)
{
    if (in->nWrites > AMDHV_RUN_MAX_WRITES) {
        bzero(out, sizeof(*out));
        return kIOReturnBadArgument;
    }

    out->failedWrite = 0;
    out->reserved = 0;

    IOLockLock(fLock);
    fVmcs.compensateHostTscLoss(svm::hostTscLoss());
    if (in->flags & AMDHV_RUN_REGS) {
        IOReturn rc = setRegsLocked(&in->regs);
        if (rc != kIOReturnSuccess) {
            IOLockUnlock(fLock);
            bzero(out, sizeof(*out));
            return rc;
        }
    }
    for (uint32_t i = 0; i < in->nWrites; i++) {
        IOReturn rc = vmcsWriteLocked(in->writes[i].field, in->writes[i].value);
        if (rc != kIOReturnSuccess) {
            IOLockUnlock(fLock);
            const uint32_t failed = i;
            bzero(out, sizeof(*out));
            out->failedWrite = failed;
            return rc;
        }
    }
    if (!(in->flags & AMDHV_RUN_NO_RUN)) {
        IOReturn rc = runLocked((in->flags & AMDHV_RUN_SKIP) != 0, &out->exit, deadline);
        if (rc != kIOReturnSuccess) {
            IOLockUnlock(fLock);
            bzero(out, sizeof(*out));
            return rc;
        }
    } else {
        bzero(&out->exit, sizeof(out->exit));
    }

    getRegsLocked(&out->regs);
    fVmcs.readRunFields(out->fields);
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn com_amdhv_AMDHVVm::vmcsWriteLocked(uint32_t field, uint64_t value)
{
    /* MOV to DR0-DR3 faults on a non-canonical address, and the kext loads these in kernel mode. */
    if (field >= amdhv::vmx::X_DR0 && field <= amdhv::vmx::X_DR3 && (uint64_t)(((int64_t)(value << 16)) >> 16) != value)
        return kIOReturnBadArgument;
    amdhv::vmx::Result r = fVmcs.write(field, value);
    if (r == amdhv::vmx::R_OK && field == amdhv::vmx::F_GUEST_RIP)
        fHaveNextRip = false;           /* the client moved RIP itself */
    /*
     * Paging state written through the API: the TLB may still hold translations for the old CR3/paging
     * mode, and VMRUN does not flush (that is what ASIDs are for). The client normally calls
     * hv_vcpu_invalidate_tlb for this; do it here as well so a client that forgets cannot run on stale
     * translations. It costs one flush on the next entry, and these writes are rare.
     */
    if (r == amdhv::vmx::R_OK && (field == amdhv::vmx::F_GUEST_CR3 || field == amdhv::vmx::F_GUEST_CR0 ||
                                  field == amdhv::vmx::F_GUEST_CR4 || field == amdhv::vmx::F_GUEST_EFER))
        __atomic_store_n(&fForceTlbFlush, 1, __ATOMIC_RELEASE);
    return vmcsResultIo(r);
}

IOReturn com_amdhv_AMDHVVm::vmcsWrite(uint32_t field, uint64_t value)
{
    IOLockLock(fLock);
    fVmcs.compensateHostTscLoss(svm::hostTscLoss());
    IOReturn rc = vmcsWriteLocked(field, value);
    IOLockUnlock(fLock);
    return rc;
}

IOReturn com_amdhv_AMDHVVm::vmcsWriteMany(const AMDHVVmcsWrite *writes, uint32_t n, uint32_t *failed,
                                          uint32_t *firstFailed, IOReturn *firstRc)
{
    uint32_t failedCount = 0, firstIdx = 0;
    IOReturn first = kIOReturnSuccess;
    IOLockLock(fLock);
    fVmcs.compensateHostTscLoss(svm::hostTscLoss());
    for (uint32_t i = 0; i < n; i++) {
        IOReturn rc = vmcsWriteLocked(writes[i].field, writes[i].value);
        if (rc != kIOReturnSuccess) {
            if (failedCount == 0) {
                firstIdx = i;
                first = rc;
            }
            failedCount++;
        }
    }
    IOLockUnlock(fLock);
    if (failed)
        *failed = failedCount;
    if (firstFailed)
        *firstFailed = firstIdx;
    if (firstRc)
        *firstRc = first;
    return failedCount ? first : kIOReturnSuccess;
}

void com_amdhv_AMDHVVm::dumpVmcb(const char *why)
{
    const Vmcb *v = (const Vmcb *)fVmcb.va;
    AMDHV_ERR("VMCB dump: %s", why);
    AMDHV_ERR("  efer=0x%llx cr0=0x%llx cr3=0x%llx cr4=0x%llx rflags=0x%llx rip=0x%llx",
            (unsigned long long)v->save.efer, (unsigned long long)v->save.cr0,
            (unsigned long long)v->save.cr3, (unsigned long long)v->save.cr4,
            (unsigned long long)v->save.rflags, (unsigned long long)v->save.rip);
    AMDHV_ERR("  cs sel=0x%x base=0x%llx lim=0x%x attr=0x%x  dr6=0x%llx dr7=0x%llx",
            v->save.cs.selector, (unsigned long long)v->save.cs.base, v->save.cs.limit,
            v->save.cs.attrib, (unsigned long long)v->save.dr6, (unsigned long long)v->save.dr7);
    AMDHV_ERR("  asid=%u nested_ctl=0x%llx n_cr3 %s v3=0x%x v4=0x%x int_ctl=0x%x",
            v->control.asid, (unsigned long long)v->control.nestedCtl,
            v->control.nestedCr3 ? "set" : "unset", v->control.interceptVec3,
            v->control.interceptVec4, v->control.intCtl);
    AMDHV_ERR("  iopm %s msrpm %s exit=0x%llx info1=0x%llx info2=0x%llx",
            v->control.iopmBasePa ? "set" : "unset", v->control.msrpmBasePa ? "set" : "unset",
            (unsigned long long)v->control.exitCode, (unsigned long long)v->control.exitInfo1,
            (unsigned long long)v->control.exitInfo2);
}
