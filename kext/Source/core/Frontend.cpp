#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <string.h>
#include <mach/kern_return.h>
#include <pexpert/pexpert.h>
#include <libkern/OSAtomic.h>

#include "Frontend.hpp"
#include "HvRuntimeControl.hpp"
#include "SVM.hpp"
#include "HvSupportDecode.hpp"
#include "HvMsrs.hpp"
#include "HvSlots.hpp"
#include "HypervisorApi.hpp"
#include "HvKextAbi.hpp"
#include "AMDHV.hpp"
#include "KernelDecls.hpp"
#include "Vm.hpp"
#include "FpuState.hpp"
#include "CpuidPolicy.hpp"
#include "VmcsCaps.hpp"
#include "VmTargetPolicy.hpp"
#include "TscOffset.hpp"
#include "ApicState.hpp"
#include "Log.hpp"
#include "HvReturnCodes.hpp"
#include "SharedPageLayout.hpp"
#include "HvVmObjects.hpp"
#include "RunFieldLayout.hpp"

/*
 * Native mode: the kext registers itself with xnu as the hypervisor provider, in the place of Apple's AppleHV, so that
 * the unmodified Hypervisor.framework talks to this kext. This is native mode only: no userspace
 * shim and no client patches, unlike the RyzenHV project this was ported from.
 *
 * The kernel side of the interface below is a private XNU provider interface (osfmk/kern/hv_support_kext.h), not a stable third-party KEXT ABI; declarations are repeated
 * here so that the build does not depend on which private headers the SDK ships.
 *
 * How to read this file (high level):
 *   1. xnu hv_support bindings      - the kernel trap/callback interface we register with.
 *   2. VM / vCPU lifecycle           - create, destroy, refcount/pin helpers.
 *   3. Shared-page sync              - copy guest state between VMCB/VMCS and framework pages.
 *   4. Trap handlers (task/thread)   - hv_vm_*, hv_vcpu_* entry points called by xnu.
 *   5. Registration                  - install/uninstall traps and callbacks on load/unload.
 *
 * The shared-page layout constants and the HvVm/HvVcpu data model live in
 * SharedPageLayout.hpp / HvVmObjects.hpp (return codes in HvReturnCodes.hpp).
 */
extern "C" {
typedef kern_return_t (*hv_trap_t)(void *target, uint64_t arg);

/* hv_callbacks_t is declared in HvKextAbi.hpp; its layout is part of the xnu ABI. */

extern int hv_get_support(void);                          /* returns hv_support_available: used to read the result back, and its code names the address */
extern "C" int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);   /* reads kern.hv_support through its OID */
extern kern_return_t hv_set_traps(hv_trap_type_t trap_type, const hv_trap_t *traps, unsigned trap_count);
extern void hv_release_traps(hv_trap_type_t trap_type);
extern kern_return_t hv_set_callbacks(hv_callbacks_t callbacks);
extern void hv_release_callbacks(void);
extern void hv_set_task_target(void *target);
extern void hv_set_thread_target(void *target);
extern void *hv_get_task_target(void);
extern void *hv_get_thread_target(void);
}

namespace {

using namespace amdhv::hv::detail;  /* codes/layout/objects from HvReturnCodes/SharedPageLayout/HvVmObjects */

constexpr unsigned kTraps = 16;                       /* the framework uses indices 0..13 */

bool gRegistered = false;
uint32_t gMode = 1;          /* 1: answer HV_UNSUPPORTED, 2: answer success so the client goes on and more traps show up */
volatile SInt32 gCount[2][kTraps];

const char *const kTaskNames[kTraps] = {
    "vm_create", "vm_destroy", "space_create", "space_destroy", "vm_map", "vm_unmap", "vm_protect", "vm_sync_tsc",
    "add_pio_notifier", "rem_pio_notifier", "intctl(atpic/ioapic/lapic)", "lapic_msi", "vcpu_create", "vcpu_interrupt", "?14", "?15"};
const char *const kThreadNames[kTraps] = {
    "vcpu_run", "vcpu_run_until", "invalidate_tlb", "enable_managed_msr", "disable_managed_msr", "vcpu_attach/destroy",
    "set_space", "read_vmcs(slot)", "set_shadow_access", "set_apic_address", "set_msr_access", "sync_special_regs", "get_cap_write_vmcs",
    "apic(sub-op)", "?14", "?15"};

/**
 * @brief Log a framework trap call with its argument.
 *
 * @param type Type selector.
 * @param index Array index.
 * @param arg Trap argument supplied by the framework.
 * @param n Call sequence number for the log.
 */
void logTrap(unsigned type, unsigned index, uint64_t arg, SInt32 n)
{
    if (amdhv::log::level() < AMDHV_LOG_DEBUG)
        return;

    const char *name = (type == HV_TASK_TRAP ? kTaskNames : kThreadNames)[index];
    uint64_t w[8] = {0};
    unsigned words = 0;
    if (arg >= 0x1000 && arg < 0x00007fffffffffffULL && (arg & 7) == 0) {
        static const unsigned sizes[] = {64, 40, 16, 8};
        for (unsigned i = 0; i < 4 && !words; i++)
            if (copyin((user_addr_t)arg, w, sizes[i]) == 0)
                words = sizes[i] / 8;
    }
    if (words >= 5)
        AMDHV_DBG("trap %s %u %s #%d pid %d arg=%#llx [%#llx %#llx %#llx %#llx %#llx%s]", type == HV_TASK_TRAP ? "task" : "thread", index,
                 name, (int)n, proc_selfpid(), arg, w[0], w[1], w[2], w[3], w[4], words > 5 ? " ..." : "");
    else if (words >= 2)
        AMDHV_DBG("trap %s %u %s #%d pid %d arg=%#llx [%#llx %#llx]", type == HV_TASK_TRAP ? "task" : "thread", index, name, (int)n,
                 proc_selfpid(), arg, w[0], w[1]);
    else if (words == 1)
        AMDHV_DBG("trap %s %u %s #%d pid %d arg=%#llx [%#llx]", type == HV_TASK_TRAP ? "task" : "thread", index, name, (int)n,
                 proc_selfpid(), arg, w[0]);
    else
        AMDHV_DBG("trap %s %u %s #%d pid %d arg=%#llx", type == HV_TASK_TRAP ? "task" : "thread", index, name, (int)n, proc_selfpid(),
                 arg);
}

/* ------------------------------------------------------------------------------------------------------------------------
 * The VM and vCPU objects and the shared pages (layout: the framework's own, mirrored here). The register/VMCS cache
 * protocol of the framework lives in these pages: the client writes what it changed before a run into the rw slice,
 * the kext applies it, runs the guest on the SVM core and writes the exit state back.
 * ---------------------------------------------------------------------------------------------------------------------- */

/* VMX capability words offered to the client, indexed by HV_VMX_CAP_*: low 32 bits are the "must be 1" settings,
 * high 32 bits the "may be 1" settings, the same numbers hv_vmx_read_capability returns. */
/* The VMX capability words come from VmcsCaps.hpp, derived from the controls this kext implements. A word is built per VM
 * so that the TPR-shadow switch is reflected in the VMs created after it changes. */

/* VMs that exist. The kernel calls the callbacks WITHOUT a NULL check for every thread and task that has a target, so while this is above 0 the
 * callbacks must stay registered: unregistering is refused. */
volatile SInt32 gLiveVms = 0;

/* Guards each task's target -> VM association and every VM's inFlight/dying. xnu hands a trap the
 * raw target pointer it stored when the trap was entered, so a trap must re-resolve the current
 * target under this lock instead of using that pointer. Allocated by start(), before any trap is
 * registered. */
IOLock *gTargetLock = nullptr;

/* Serializes the multi-step provider lifecycle controls (registration, mode,
 * kern.hv_support, stop). Trap and callback handlers never take this lock, so
 * gTargetLock remains the only lock in the dispatch path. Allocated once by
 * start(); never freed because an administrative request can still race stop. */
IOLock *gLifecycleLock = nullptr;

/* Last pid that was refused hv_vm_create() for lacking the hypervisor entitlement, so the warning is
 * logged once per process instead of on every call. */
volatile SInt32 gLastDeniedPid = -1;

/* The TPR shadow (VMX control bit 21) is offered to every VM: it lets Windows change its CR8 without a VM exit, which is most of the exits of
 * a Windows boot. On by default; the boot-arg amdhv_tpr_shadow=0 or `amdhv-info hv tpr 0` turns it off for the VMs created from then on. */
volatile int gTprShadow = 1;
volatile int gApicAccel = 0;                           /* amdhv_apic=1: let clients ask for hv_vm_create(HV_VM_ACCEL_APIC) */
/* amdhv_fpu_check=1: keep the extra XSAVE + legacy-state compare after every VMRUN. Diagnostic only;
 * the state swap itself is unchanged, so the check is off by default to keep the exit path cheap. */
volatile int gFpuCheck = 0;

volatile int *gSupportPtr = nullptr;                 /* the kernel's hv_support_available once located and written */
int gSupportSaved = 0;
bool gSupportSet = false;

com_amdhv_AMDHV *gSvc = nullptr;     /* for the CPU info a vCPU object needs; set by start(), lives as long as the kext */

/* VM/vCPU data model (HvVm/HvVcpu) and shared-page layout constants are defined in
 * HvVmObjects.hpp / SharedPageLayout.hpp, separate from trap behavior. */

/** ---- VM/vCPU lifetime and shared-page setup ---- */
inline uint32_t roundPage(uint32_t v) { return (v + 0xfffu) & ~0xfffu; }

/**
 * @brief Return the maximum XSAVE/FXSAVE area size for shared-page FPU state.
 *
 * Uses CPUID(0xD,0).ECX when XSAVE+OSXSAVE are available. Falls back to the 512-byte
 * legacy FXSAVE image for pre-XSAVE CPUs (e.g. K10/Fam12/Bobcat SVM-capable cores).
 *
 * @return The uint32_t result.
 */
uint32_t xsaveBytes()
{
    uint32_t a = 1, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    const bool hasXsave = ((c & (1u << 26)) != 0) && ((c & (1u << 27)) != 0); /* XSAVE && OSXSAVE */
    if (!hasXsave)
        return 512;                                 /* FXSAVE/FXRSTOR legacy image */
    a = 0xd; b = 0; c = 0; d = 0;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if (c < 0x240 || c > 0x4000)
        c = 0x340;                                  /* a size every AVX-capable CPU fits in; the framework only reads it */
    return c;
}

/**
 * @brief Pin the calling task's current VM before a trap touches it.
 *
 * @param captured The target xnu passed to the trap. It may already be freed, so it is only used
 *                 to make the call site explicit; the current target is re-resolved under the lock.
 *
 * @return The VM to use, or nullptr when the task has none or it is being torn down.
 */
inline HvVm *vmPin(HvVm *captured)
{
    IOLockLock(gTargetLock);
    HvVm *vm = static_cast<HvVm *>(amdhv::vmtarget::resolveTarget(hv_get_task_target(), captured));
    if (!amdhv::vmtarget::mayPin(vm, vm ? vm->dying : false)) {
        IOLockUnlock(gTargetLock);
        return nullptr;
    }
    vm->inFlight++;
    IOLockUnlock(gTargetLock);
    return vm;
}

/**
 * @brief Release a per-VM reference taken by a trap, waking a waiting task teardown at zero.
 *
 * @param vm Virtual machine object.
 */
inline void vmUnpin(HvVm *vm)
{
    if (!vm)
        return;
    IOLockLock(gTargetLock);
    if (vm->inFlight > 0)
        vm->inFlight--;
    if (amdhv::vmtarget::teardownCanFree(vm->dying, vm->inFlight))
        IOLockWakeup(gTargetLock, (void *)&vm->inFlight, false);
    IOLockUnlock(gTargetLock);
}

/** Drop one in-flight reference without touching the vCPU it was taken for
 * (tVcpuDestroy has already freed the vCPU when it releases its own). */
inline void inFlightDec(HvVm *vm)
{
    IOLockLock(gTargetLock);
    if (vm->inFlight > 0)
        vm->inFlight--;
    if (amdhv::vmtarget::teardownCanFree(vm->dying, vm->inFlight))
        IOLockWakeup(gTargetLock, (void *)&vm->inFlight, false);
    IOLockUnlock(gTargetLock);
}

/* ---- per-vCPU pinning for thread traps ----
 *
 * Thread traps arrive with the vCPU the framework bound to this thread. That
 * object can be freed while the trap runs: tVcpuDestroy on another thread, or
 * task teardown when the task exits with a thread inside hv_vcpu_run. Task
 * traps are protected by vmPin() above; thread traps now take the vCPU
 * analogue: under gTargetLock -> vm->lock (the order tVmDestroy uses) the trap
 * verifies the VM slot still holds this exact vCPU and neither it nor the VM
 * is dying, then counts itself in both v->refs and vm->inFlight. Teardown
 * therefore cannot free either object until the trap releases. The thread target
 * pointer is validated against the gTargetLock-protected live registry before
 * any dereference (no bootstrap read of v->vm/v->id); the slot/refs checks then
 * run under gTargetLock + vm->lock. Access patterns that only read vm->vcpu[id]
 * under vm->lock (tIntCtl, tLapicMsi, tVcpuInterrupt, tVmSyncTsc) stay safe
 * without a pin: slot removal and the dying flag both happen under that lock,
 * and freeing waits for refs to drain. */
/* Live vCPU registry protects bootstrap reads (v->vm/v->id) before pin/claim.
 * gTargetLock guards registration and lookup; a registered pointer is not freed. */
static HvVcpu *gLiveVcpus[16 * 64];
static unsigned gLiveVcpuCount = 0;
inline bool vcpuLiveLocked(HvVcpu *v)
{
    for (unsigned i = 0; i < gLiveVcpuCount; i++)
        if (gLiveVcpus[i] == v)
            return true;
    return false;
}
inline bool vcpuRegisterLocked(HvVcpu *v)
{
    if (gLiveVcpuCount >= (16 * 64))
        return false;
    gLiveVcpus[gLiveVcpuCount++] = v;
    return true;
}
inline void vcpuUnregisterLocked(HvVcpu *v)
{
    for (unsigned i = 0; i < gLiveVcpuCount; i++) {
        if (gLiveVcpus[i] == v) {
            gLiveVcpus[i] = gLiveVcpus[--gLiveVcpuCount];
            return;
        }
    }
}
void foldHostTscLossIntoClockLocked(HvVm *vm);   /* defined with the TSC traps below */

/* Fast path for every trap: the VM-wide tscLock is only needed when the host TSC loss actually
 * changed (a sleep/wake), not on the ordinary run path where it would serialise all vCPUs. */
inline void foldHostTscLossIfChanged(HvVm *vm)
{
    const uint64_t hostTscLoss = amdhv::svm::hostTscLoss();
    if (!amdhv::tsc::clockFoldPending(hostTscLoss,
            __atomic_load_n(&vm->clockHostTscLoss, __ATOMIC_ACQUIRE)))
        return;
    IOLockLock(vm->tscLock);
    foldHostTscLossIntoClockLocked(vm);
    IOLockUnlock(vm->tscLock);
}

/* Live VMs, for the wake-time repair of every hv_tsc_clock() commpage copy. gTargetLock is the
 * outermost lock of the VM lifetime; tscLock is only taken after it has been released elsewhere,
 * so holding both here (target first) cannot invert with a vCPU or a sync trap. */
HvVm *gClockVms;

inline void clockRegisterLocked(HvVm *vm)
{
    vm->clockNext = gClockVms;
    gClockVms     = vm;
}

inline void clockUnregisterLocked(HvVm *vm)
{
    for (HvVm **p = &gClockVms; *p; p = &(*p)->clockNext) {
        if (*p == vm) {
            *p = vm->clockNext;
            vm->clockNext = nullptr;
            return;
        }
    }
}

inline bool vcpuPin(HvVcpu *v)
{
    if (!v)
        return false;
    IOLockLock(gTargetLock);
    if (!vcpuLiveLocked(v)) {
        IOLockUnlock(gTargetLock);
        return false;
    }
    HvVm *vm = v->vm;
    if (!vm) {
        IOLockUnlock(gTargetLock);
        return false;
    }
    IOLockLock(vm->lock);
    const bool ok = !vm->dying && amdhv::vmtarget::mayPinVcpu(vm->vcpu[v->id] == v, v->dying);
    if (ok) {
        v->refs++;
        vm->inFlight++;
    }
    IOLockUnlock(vm->lock);
    IOLockUnlock(gTargetLock);
    if (ok) {
        /*
         * hv_tsc_clock() is the VM's commpage copy of rdtsc + adjust - base and the
         * client reads it without a trap. The host TSC restarts near zero at S3
         * wake, so a copy that has not been folded yet steps backwards by the time
         * since the previous wake; a client that turns that into a timer deadline
         * can lose the timer entirely. Fold before the caller uses the vCPU, not
         * only in the first hv_vcpu_run after the wake; unchanged loss skips the lock.
         */
        foldHostTscLossIfChanged(vm);
    }
    return ok;
}

inline void vcpuUnpin(HvVcpu *v)
{
    if (!v)
        return;
    IOLockLock(gTargetLock);
    if (!vcpuLiveLocked(v)) {
        IOLockUnlock(gTargetLock);
        return;
    }
    HvVm *vm = v->vm;
    if (!vm) {
        IOLockUnlock(gTargetLock);
        return;
    }
    IOLockLock(vm->lock);
    if (v->refs > 0)
        v->refs--;
    if (vm->inFlight > 0)
        vm->inFlight--;
    const bool vcpuDrained = amdhv::vmtarget::vcpuTeardownCanFree(v->dying, v->refs);
    const bool vmDrained   = amdhv::vmtarget::teardownCanFree(vm->dying, vm->inFlight);
    IOLockUnlock(vm->lock);
    if (vcpuDrained)
        IOLockWakeup(vm->lock, (void *)&v->refs, false);
    IOLockUnlock(gTargetLock);
    if (vmDrained)
        IOLockWakeup(gTargetLock, (void *)&vm->inFlight, false);
}

/** RAII vCPU pin: every return path of a thread trap releases the pin. */
struct VcpuPin {
    HvVcpu *v;
    explicit VcpuPin(HvVcpu *x) : v((x && vcpuPin(x)) ? x : nullptr) {}
    ~VcpuPin() { if (v) vcpuUnpin(v); }
    explicit operator bool() const { return v != nullptr; }
    VcpuPin(const VcpuPin &) = delete;
    VcpuPin &operator=(const VcpuPin &) = delete;
};

/** Sleep until every pin on a dying vCPU is released. Caller holds no lock. */
inline void vcpuWaitDrained(HvVm *vm, HvVcpu *v)
{
    IOLockLock(vm->lock);
    while (!amdhv::vmtarget::vcpuTeardownCanFree(v->dying, v->refs))
        IOLockSleep(vm->lock, (void *)&v->refs, THREAD_UNINT);
    IOLockUnlock(vm->lock);
}

/**
 * @brief Free a VM and its per-vCPU state.
 *
 * @param vm Virtual machine object.
 */
void vmFree(HvVm *vm)
{
    if (!vm)
        return;
    IOLockLock(gTargetLock);
    clockUnregisterLocked(vm);
    IOLockUnlock(gTargetLock);
    if (vm->shared)
        vm->shared->release();                       /* unpins everything that is still mapped */
    for (unsigned i = 0; i < kMaxVcpus; i++) {
        HvVcpu *v = vm->vcpu[i];
        if (v) {
            IOLockLock(gTargetLock);
            vcpuUnregisterLocked(v);
            IOLockUnlock(gTargetLock);
            if (v->cpu)
                v->cpu->release();
            IOFree(v, sizeof(HvVcpu));
        }
    }
    for (int i = 2; i >= 0; i--) {
        if (vm->map[i])
            vm->map[i]->release();
        if (vm->md[i])
            vm->md[i]->release();
    }
    if (vm->tscLock)
        IOLockFree(vm->tscLock);
    if (vm->lock)
        IOLockFree(vm->lock);
    IOFree(vm, sizeof(HvVm));
    OSDecrementAtomic(&gLiveVms);
}

/** Allocates the three areas, maps them into the calling task, fills the interface block. */
HvVm *vmCreate(uint64_t *info, IOReturn *err)
{
    *err = kIOReturnNoMemory;
    HvVm *vm = (HvVm *)IOMallocZero(sizeof(HvVm));
    if (!vm)
        return nullptr;
    amdhv::apic::reset(vm->ioapic);
    amdhv::apic::reset(vm->atpic[0]);
    amdhv::apic::reset(vm->atpic[1]);
    OSIncrementAtomic(&gLiveVms);                    /* balanced by vmFree, which every failure path below also reaches */
    vm->lock = IOLockAlloc();
    if (!vm->lock) {
        vmFree(vm);
        return nullptr;
    }
    vm->tscLock = IOLockAlloc();
    if (!vm->tscLock) {
        vmFree(vm);
        return nullptr;
    }
    __atomic_store_n(&vm->clockHostTscLoss, amdhv::svm::hostTscLoss(), __ATOMIC_RELEASE);

    uint32_t fpStride = (xsaveBytes() + 63u) & ~63u;
    uint32_t roOffArr = roundPage(kRoFpOff + kMaxVcpus * fpStride);
    uint32_t sizes[3] = {roundPage(kRwFpOff + kMaxVcpus * fpStride), roOffArr + kMaxVcpus * 0x1000u, 0x1000u};

    task_t task = current_task();
    for (int i = 0; i < 3; i++) {
        vm->md[i] = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
                                                               kIODirectionInOut | kIOMemoryKernelUserShared |
                                                                   kIOMemoryMapperNone,
                                                               sizes[i], 4096);
        if (!vm->md[i]) {
            vmFree(vm);
            return nullptr;
        }
        vm->kva[i] = (uint8_t *)vm->md[i]->getBytesNoCopy();
        bzero(vm->kva[i], sizes[i]);
        if (i == 2) {
            /* hv_vmx_tsc_clock (Hypervisor.framework) is a seqlock over this page: it spins until the 32-bit sequence at +0x10 is non-zero,
             * then returns rdtsc + [+8] - [+0]. Zero in both is the host TSC itself. */
            *(volatile uint32_t *)(vm->kva[2] + 0x10) = 1;
        }
        /* The ro area and the commpage are read-only for the client. */
        vm->map[i] = vm->md[i]->createMappingInTask(task, 0, kIOMapAnywhere | (i == 0 ? 0 : kIOMapReadOnly));
        if (!vm->map[i]) {
            *err = kIOReturnVMError;
            vmFree(vm);
            return nullptr;
        }
    }

    vm->fpStride = fpStride;
    vm->roArrOff = roOffArr;
    IOReturn sharedErr = kIOReturnSuccess;
    vm->shared = com_amdhv_AMDHVVmShared::create(task, &sharedErr);
    if (!vm->shared) {
        AMDHV_WARN("hv front end: cannot create the shared VM (0x%x)", sharedErr);
        *err = sharedErr;
        vmFree(vm);
        return nullptr;
    }

    bzero(info, kInfoBytes);
    info[0x00 / 8] = kRwFpOff;
    info[0x08 / 8] = kRoFpOff;
    info[0x10 / 8] = fpStride;
    info[0x18 / 8] = roOffArr;
    info[0x20 / 8] = 0x1000;
    uint64_t caps[amdhv::vmx::CAP_COUNT];
    for (unsigned c = 0; c < amdhv::vmx::CAP_COUNT; c++)
        caps[c] = amdhv::vmx::capability(c, __atomic_load_n(&gTprShadow, __ATOMIC_ACQUIRE) != 0);
    for (unsigned c = 0; c < amdhv::vmx::CAP_COUNT; c++) {
        info[(0x28 + 8 * c) / 8] = caps[c];
        vm->caps[c] = caps[c];
    }
    /* Slot 17 is the SDK index 32 (preemption timer frequency); see VmcsCaps.hpp. */
    info[(0x28 + 8 * 17) / 8] = amdhv::vmx::capability(amdhv::vmx::CAP_PREEMPTION_TIMER, false);
    info[0x100 / 8] = vm->map[0]->getAddress();
    info[0x108 / 8] = vm->map[1]->getAddress();
    info[0x110 / 8] = vm->map[2]->getAddress();
    IOLockLock(gTargetLock);
    clockRegisterLocked(vm);
    IOLockUnlock(gTargetLock);
    return vm;
}

volatile SInt32 gTraceCount[2][16];

/**
 * @brief Record state.
 *
 * @param type Type selector.
 * @param index Array index.
 * @param arg Trap argument supplied by the framework.
 */
void note(unsigned type, unsigned index, uint64_t arg)
{
    /* Statistics only feed the DEBUG trap trace; keep the hot path atomic-free otherwise. */
    if (amdhv::log::level() < AMDHV_LOG_DEBUG)
        return;
    SInt32 n = OSIncrementAtomic((volatile SInt32 *)&gTraceCount[type][index]) + 1;
    if (n <= 24 || (n % 1000) == 0)
        logTrap(type, index, arg, n);
}

kern_return_t hvFromIo(IOReturn r);

/**
 * @brief Check that the calling process carries a hypervisor entitlement, as AppleHV requires.
 *
 * @return The bool result.
 */
bool callerIsEntitled()
{
    if (IOCurrentTaskHasEntitlement(kHypervisorEntitlement) || IOCurrentTaskHasEntitlement(kLegacyHypervisorEntitlement))
        return true;
    const int pid = proc_selfpid();
    if (__atomic_exchange_n(&gLastDeniedPid, pid, __ATOMIC_ACQ_REL) != pid)
        AMDHV_WARN("hv front end: pid %d has no hypervisor entitlement, vm_create refused", pid);
    return false;
}

/** ---- task traps: VM and vCPU creation/destruction ---- */
kern_return_t tVmCreate(void *target, uint64_t arg)
{
    note(HV_TASK_TRAP, 0, arg);
    if (!callerIsEntitled())
        return kHvDenied;
    if (target)
        return kHvBusy;                              /* this task has a VM already */
    struct { uint64_t flags, info; } a = {0, 0};
    if (copyin((user_addr_t)arg, &a, sizeof(a)))
        return kHvError;
    switch (amdhv::hv::vmCreateFlagError(a.flags, gApicAccel != 0)) {
    case amdhv::hv::VmCreateFlagError::UnsupportedMitigations:
        AMDHV_WARN("hv front end: vm_create flags %#llx ask for a speculation mitigation AMD SVM cannot enable",
                   (unsigned long long)a.flags);
        return kHvUnsupported;
    case amdhv::hv::VmCreateFlagError::UnsupportedApic:
        return kHvUnsupported;              /* the in-kernel APIC variant is opt-in while its handlers are built */
    case amdhv::hv::VmCreateFlagError::None:
        break;
    }
    uint64_t info[kInfoBytes / 8];
    IOReturn err = kIOReturnSuccess;
    HvVm *vm = vmCreate(info, &err);
    if (!vm)
        return hvFromIo(err);
    vm->apicAccel = (a.flags & amdhv::hv::kVmAccelApic) != 0;
    if (vm->apicAccel)
        AMDHV_INFO("hv front end: VM created with the in-kernel APIC requested");
    if (copyout(info, (user_addr_t)a.info, kInfoBytes)) {
        vmFree(vm);
        return kHvError;
    }
    /* Publish the VM as this task's target under the same lock vmPin() uses. A second thread of the
     * task may have created one while this one was building its VM; only one may win. */
    IOLockLock(gTargetLock);
    const bool another = hv_get_task_target() != nullptr;
    if (!another)
        hv_set_task_target(vm);
    IOLockUnlock(gTargetLock);
    if (another) {
        vmFree(vm);
        return kHvBusy;
    }
    return kHvOk;
}

/**
 * @brief Destroy the current task's VM (hv_vm_destroy trap).
 *
 * Releases the VM object bound to the calling task. Fails if the task has no VM
 * or if vCPUs are still attached.
 */
kern_return_t tVmDestroy(void *, uint64_t arg)
{
    note(HV_TASK_TRAP, 1, arg);
    /* Claim the task's current target under the same lock vmPin() uses. The `target` xnu passed
     * may already be freed, so it is not used. A second destroy on this task must not free the VM
     * twice, and a trap that already pinned it must not lose its lock. */
    IOLockLock(gTargetLock);
    HvVm *vm = static_cast<HvVm *>(hv_get_task_target());
    if (!vm) {
        IOLockUnlock(gTargetLock);
        return kHvNoDev;
    }
    IOLockLock(vm->lock);
    const bool vcpusLeft = vm->nVcpus != 0;
    IOLockUnlock(vm->lock);
    if (!amdhv::vmtarget::mayClaimDestroy(vm, vm->dying, vcpusLeft, vm->inFlight)) {
        IOLockUnlock(gTargetLock);
        return kHvBusy;
    }
    vm->dying = true;
    hv_set_task_target(nullptr);
    IOLockUnlock(gTargetLock);
    vmFree(vm);
    {                                   /* this shows that the teardown came back (a hung exit has no such line) */
        static volatile SInt32 doneLogged;
        if (OSIncrementAtomic(&doneLogged) < 40)
            AMDHV_INFO("hv front end: vm_destroy done (pid %d)", proc_selfpid());
    }
    return kHvOk;
}

void fpuToPage(HvVcpu *v);

/**
 * @brief Vcpu Create.
 *
 * @param target Trap target supplied by the framework.
 * @param arg Trap argument supplied by the framework.
 *
 * @return The kern_return_t result.
 */
kern_return_t tVcpuCreate(void *target, uint64_t arg)
{
    note(HV_TASK_TRAP, 12, arg);
    HvVm *vm = vmPin(static_cast<HvVm *>(target));
    if (!vm)
        return kHvNoDev;
    struct { uint64_t idPtr, flags; } a = {0, 0};
    if (copyin((user_addr_t)arg, &a, sizeof(a))) {
        vmUnpin(vm);
        return kHvError;
    }
    if (a.flags > 3) {
        vmUnpin(vm);
        return kHvBadArg;
    }
    if (hv_get_thread_target()) {
        vmUnpin(vm);
        return kHvBusy;                              /* this thread owns a vCPU already */
    }
    if (!gSvc) {
        vmUnpin(vm);
        return kHvNoDev;
    }
    HvVcpu *v = (HvVcpu *)IOMallocZero(sizeof(HvVcpu));
    if (!v) {
        vmUnpin(vm);
        return kHvNoRes;
    }
    amdhv::apic::reset(v->lapic);
    {
        amdhv::svm::rescan();       /* CPUs that came online after the kext started */
        AMDHVInfo info;
        gSvc->getInfo(&info);
        IOReturn err = kIOReturnSuccess;
        v->cpu = com_amdhv_AMDHVVm::create(info, current_task(), vm->shared, &err);
        if (!v->cpu) {
            AMDHV_WARN("hv front end: cannot create the vCPU object (0x%x)", err);
            IOFree(v, sizeof(HvVcpu));
            vmUnpin(vm);
            return hvFromIo(err);
        }
        v->cpu->setApicModel(vm->apicAccel, &v->lapic, &vm->ioapic);
        /* HV_VCPU_ACCEL_RDPMC (hv_vcpu_options_t bit 0): default is RDPMC exiting on. */
        v->cpu->setRdpmcAccel((a.flags & 1) != 0);
        uint64_t procCtls = 0;
        if (v->cpu->vmcsRead(0x4002, &procCtls) == kIOReturnSuccess)
            v->procCtls = procCtls;
    }
    IOLockLock(gTargetLock);
    IOLockLock(vm->lock);
    unsigned id = 0;
    while (id < kMaxVcpus && vm->vcpu[id])
        id++;                                      /* the next free slot */
    if (id == kMaxVcpus) {
        IOLockUnlock(vm->lock);
        IOLockUnlock(gTargetLock);
        v->cpu->release();
        IOFree(v, sizeof(HvVcpu));
        vmUnpin(vm);
        return kHvNoDev;
    }
    v->vm = vm;
    v->id = id;
    v->lapic.apic_id = id;    /* Apple's APIC ID numbering: the IOAPIC destination is a vCPU id */
    v->rw = vm->kva[0] + id * kRwSlice;
    v->ro = vm->kva[1] + id * kRoSlice;
    bzero(v->rw, kRwSlice);
    bzero(v->ro, kRoSlice);
    memset(v->ro + kRoMsrPos, 0xff, amdhv::hv::kMsrCacheMax + 1);               /* no MSR is managed yet */
    v->msrPage = vm->kva[1] + vm->roArrOff + id * 0x1000u;
    bzero(v->msrPage, 0x1000);
    if (!vcpuRegisterLocked(v)) {
        IOLockUnlock(vm->lock);
        IOLockUnlock(gTargetLock);
        v->cpu->release();
        IOFree(v, sizeof(HvVcpu));
        vmUnpin(vm);
        return kHvNoRes;
    }
    vm->vcpu[id] = v;
    vm->nVcpus++;
    IOLockUnlock(vm->lock);
    IOLockUnlock(gTargetLock);
    uint32_t outId = id;
    if (copyout(&outId, (user_addr_t)a.idPtr, sizeof(outId))) {
        IOLockLock(gTargetLock);
        IOLockLock(vm->lock);
        if (vm->vcpu[id] == v) {
            vm->vcpu[id] = nullptr;
            vm->nVcpus--;
        }
        vcpuUnregisterLocked(v);
        IOLockUnlock(vm->lock);
        IOLockUnlock(gTargetLock);
        v->cpu->release();
        IOFree(v, sizeof(HvVcpu));
        vmUnpin(vm);
        return kHvError;
    }
    fpuToPage(v);                                    /* initial FP state and XCR0 into the page */
    hv_set_thread_target(v);
    vmUnpin(vm);
    return kHvOk;
}

/**
 * @brief Destroy a vCPU owned by the current task's VM (hv_vcpu_destroy trap).
 *
 * Unbinds the vCPU from the framework, tears down its SVM state, and frees it.
 */
kern_return_t tVcpuDestroy(void *target, uint64_t arg)
{
    note(HV_THREAD_TRAP, 5, arg);
    HvVcpu *v = static_cast<HvVcpu *>(target);
    if (!v)
        return kHvNoDev;
    hv_set_thread_target(nullptr);
    /* Claim the vCPU under the same locks vcpuPin() uses, holding an in-flight
     * reference across the teardown so neither object can be freed underneath
     * us. Only the exact slot holder may destroy, and only once: a second
     * destroy (or one racing task teardown, which claims vCPUs itself) fails.
     * The vCPU pointer is validated via the live registry before any dereference. */
    IOLockLock(gTargetLock);
    if (!vcpuLiveLocked(v)) {
        IOLockUnlock(gTargetLock);
        return kHvNoDev;
    }
    HvVm *vm = v->vm;
    const unsigned id = v->id;
    if (!vm) {
        IOLockUnlock(gTargetLock);
        return kHvNoDev;
    }
    IOLockLock(vm->lock);
    if (vm->vcpu[id] != v || v->dying || vm->dying) {
        IOLockUnlock(vm->lock);
        IOLockUnlock(gTargetLock);
        return kHvNoDev;
    }
    v->dying      = true;
    vm->vcpu[id]  = nullptr;
    vm->nVcpus--;
    vm->inFlight++;
    IOLockUnlock(vm->lock);
    IOLockUnlock(gTargetLock);
    if (v->cpu)
        v->cpu->kick();              /* a run in progress leaves the guest, then unpins */
    vcpuWaitDrained(vm, v);
    if (v->cpu)
        v->cpu->release();
    IOLockLock(gTargetLock);
    vcpuUnregisterLocked(v);
    IOLockUnlock(gTargetLock);
    IOFree(v, sizeof(HvVcpu));
    inFlightDec(vm);
    {
        static volatile SInt32 doneLogged;
        if (OSIncrementAtomic(&doneLogged) < 60)
            AMDHV_INFO("hv front end: vcpu%u destroy done (pid %d)", id, proc_selfpid());
    }
    return kHvOk;
}

/* The cache words of a vCPU's rw slice. */
/** ---- register / MSR cache helpers over the framework rw slice ---- */
inline uint64_t *slotWord(HvVcpu *v, unsigned slot) { return reinterpret_cast<uint64_t *>(v->rw + 8 + slot * 8); }
/**
 * @brief Return the register-valid bitmap word for an index.
 *
 * @param v vCPU object.
 * @param w Bitmap word index.
 */
inline uint64_t *validWord(HvVcpu *v, unsigned w) { return reinterpret_cast<uint64_t *>(v->rw + kRwValid + w * 8); }
/**
 * @brief Return the register-dirty bitmap word for an index.
 *
 * @param v vCPU object.
 * @param w Bitmap word index.
 */
inline uint64_t *dirtyWord(HvVcpu *v, unsigned w) { return reinterpret_cast<uint64_t *>(v->rw + kRwDirty + w * 8); }
/**
 * @brief Return a pointer into the shared-page guest register array.
 *
 * @param v vCPU object.
 * @param reg Register index.
 */
inline uint64_t *gprWord(HvVcpu *v, unsigned reg) { return reinterpret_cast<uint64_t *>(v->rw + kRwRegs + reg * 8); }
/**
 * @brief Mark a register slot as valid in the shared page.
 *
 * @param v vCPU object.
 * @param slot Register or cache slot.
 */
inline void markValid(HvVcpu *v, unsigned slot) { *validWord(v, slot >> 6) |= 1ull << (slot & 63); }
/**
 * @brief Return the cached MSR-value word for an index.
 *
 * @param v vCPU object.
 * @param idx Array index.
 */
inline uint64_t *msrValWord(HvVcpu *v, unsigned idx) { return reinterpret_cast<uint64_t *>(v->rw + kRwMsrVal + idx * 8); }
/**
 * @brief Return the MSR-valid bitmap word for an index.
 *
 * @param v vCPU object.
 * @param w Bitmap word index.
 */
inline uint64_t *msrValidWord(HvVcpu *v, unsigned w) { return reinterpret_cast<uint64_t *>(v->rw + kRwMsrValid + w * 8); }
/**
 * @brief Check whether a value is cached for an MSR.
 *
 * @param v vCPU object.
 * @param idx Array index.
 *
 * @return The bool result.
 */
inline bool msrIsValid(HvVcpu *v, unsigned idx) { return (*msrValidWord(v, idx >> 6) >> (idx & 63)) & 1; }
/**
 * @brief Set or clear the cached-valid bit of an MSR.
 *
 * @param v vCPU object.
 * @param idx Array index.
 * @param on Whether the feature is enabled.
 */
inline void msrSetValid(HvVcpu *v, unsigned idx, bool on)
{
    if (on)
        *msrValidWord(v, idx >> 6) |= 1ull << (idx & 63);
    else
        *msrValidWord(v, idx >> 6) &= ~(1ull << (idx & 63));
}

constexpr unsigned kSpecCtrlCacheIndex = 7;

inline bool msrIsManaged(HvVcpu *v, unsigned idx) { return v->ro[kRoMsrPos + idx] != 0xff; }

void refreshCachedMsrFromCore(HvVcpu *v, unsigned idx, uint32_t msr)
{
    if (amdhv::hv::kMsrOfIdx[idx] != msr || msrIsManaged(v, idx) || !msrIsValid(v, idx))
        return;
    uint64_t coreValue = 0;
    if (v->cpu->msrOp(AMDHV_MSR_READ, msr, 0, &coreValue) != kIOReturnSuccess)
        return;
    *msrValWord(v, idx) = coreValue;
    v->applied[idx] = coreValue;
    v->appliedKnown[idx] = 1;
}
constexpr unsigned R_XCR0 = 50, R_DR0 = 41, R_DR4 = 45, R_DR5 = 46, R_DR6 = 47;   /* registers kept in the page, by the framework's numbers */

/** The core's FP state and XCR0 into the page: the ro FP array (what hv_vcpu_read_fpstate reads) and the XCR0 register. */
void fpuToPage(HvVcpu *v)
{
    uint8_t *dst = v->vm->kva[1] + kRoFpOff + v->id * v->vm->fpStride;
    uint64_t xcr0 = 0;
    v->cpu->getFpuArea(dst, v->vm->fpStride, &xcr0);
    *gprWord(v, R_XCR0) = xcr0;
}

/* Thread trap 7: the client read a slot that is not valid in its cache: ask the SVM core for the field and put it there. */
/** ---- thread traps: registers, capabilities, TLB and managed MSRs ---- */
kern_return_t tReadSlot(void *target, uint64_t slot)
{
    note(HV_THREAD_TRAP, 7, slot);
    HvVcpu *v = static_cast<HvVcpu *>(target);
    if (!v)
        return kHvNoDev;
    VcpuPin pin(v);
    if (!pin)
        return kHvNoDev;
    if (slot == 0 || slot >= kCacheSlots)
        return kHvBadArg;
    uint32_t field = amdhv::hv::kSlotField[slot];
    uint64_t val = 0;
    IOReturn rc = v->cpu->vmcsRead(field, &val);
    if (rc != kIOReturnSuccess)
        return hvFromIo(rc);
    *slotWord(v, (unsigned)slot) = val;
    markValid(v, (unsigned)slot);
    if (field == 0x4002)
        v->procCtls = val;
    return kHvOk;
}

/** Thread trap 11: the client wants DR0..DR7 and the page does not have them current: read them from the core (DR7 is a VMCS slot, the client
 * gets it with the other slots; DR4 and DR5 alias DR6 and DR7). */
kern_return_t tSyncSpecial(void *target, uint64_t arg)
{
    note(HV_THREAD_TRAP, 11, arg);
    HvVcpu *v = static_cast<HvVcpu *>(target);
    if (!v)
        return kHvNoDev;
    VcpuPin pin(v);
    if (!pin)
        return kHvNoDev;
    /* Stage the reads and commit only after all of them succeed: reporting synced with a failed
     * read (and a zero in the page) would keep the client from ever retrying the sync. */
    uint64_t dr[4] = { 0, 0, 0, 0 };
    for (unsigned n = 0; n < 4; n++) {
        IOReturn rc = v->cpu->vmcsRead(0xF010 + 2 * n, &dr[n]);
        if (rc != kIOReturnSuccess)
            return hvFromIo(rc);
    }
    uint64_t val = 0;
    IOReturn rc = v->cpu->vmcsRead(0xF002, &val);
    if (rc != kIOReturnSuccess)
        return hvFromIo(rc);
    const uint64_t dr6 = val;
    val = 0;
    rc = v->cpu->vmcsRead(0x681a, &val);
    if (rc != kIOReturnSuccess)
        return hvFromIo(rc);
    for (unsigned n = 0; n < 4; n++)
        *gprWord(v, R_DR0 + n) = dr[n];
    *gprWord(v, R_DR6) = dr6;
    *gprWord(v, R_DR4) = dr6;
    *gprWord(v, R_DR5) = val;
    v->ro[kRoSynced] |= 1;
    return kHvOk;
}

/** Thread trap 12: capability of a writable field ("may be 0" / "may be 1" words). The control words of VMX have limits: the bits that must be 1
 * (allowed 0-settings, the low half of the capability word) and the bits that may be 1 (allowed 1-settings, the high half), the same numbers
 * hv_vmx_read_capability gives. Everything else (guest state, 64-bit fields) can be written freely. */
kern_return_t tCapWrite(void *target, uint64_t slot)
{
    note(HV_THREAD_TRAP, 12, slot);
    HvVcpu *v = static_cast<HvVcpu *>(target);
    if (!v)
        return kHvNoDev;
    VcpuPin pin(v);
    if (!pin)
        return kHvNoDev;
    if (slot >= kCacheSlots)
        return kHvBadArg;
    uint64_t lo = 0, hi = ~0ull, valid;
    int ci = amdhv::vmx::capIndexForControl(amdhv::hv::kSlotField[slot]);
    if (ci >= 0) {
        lo = v->vm->caps[ci] & 0xFFFFFFFFull;
        hi = v->vm->caps[ci] >> 32;
    }
    __builtin_memcpy(v->ro + kRoCapMin + slot * 8, &lo, 8);
    __builtin_memcpy(v->ro + kRoCapMax + slot * 8, &hi, 8);
    __builtin_memcpy(&valid, v->ro + kRoCapValid + (slot >> 6) * 8, 8);
    valid |= 1ull << (slot & 63);
    __builtin_memcpy(v->ro + kRoCapValid + (slot >> 6) * 8, &valid, 8);
    return kHvOk;
}

/**
 * @brief Invalidate Tlb.
 *
 * @param target Trap target supplied by the framework.
 * @param arg Trap argument supplied by the framework.
 *
 * @return The kern_return_t result.
 */
kern_return_t tInvalidateTlb(void *target, uint64_t arg)
{
    note(HV_THREAD_TRAP, 2, arg);
    HvVcpu *v = static_cast<HvVcpu *>(target);
    if (!v || !v->cpu)
        return kHvNoDev;
    VcpuPin pin(v);
    if (!pin)
        return kHvNoDev;
    /* The guest TLB is no longer flushed on every entry, so this call must actually schedule one. */
    v->cpu->forceTlbFlush();
    return kHvOk;
}

/* Managed MSRs (thread traps 3 enable, 4 disable, 10 set access): the guest uses the MSR natively; the client reads its value from the
 * per-vCPU list in the ro area. */
/** MSRs the framework keeps in VMCS slots (indices 145..150: SYSENTER_CS/ESP/EIP, FS_BASE, GS_BASE, DEBUGCTL): their values already travel
 * through the slot cache, only the guest's native access is switched here. Their bytes in the ro position table do not exist (they would
 * land on the synced flag and the mode byte), so nothing is written there. */
uint32_t slotMsr(unsigned idx)
{
    switch (idx) {
    case 145: return 0x174;
    case 146: return 0x175;
    case 147: return 0x176;
    case 148: return 0xc0000100;
    case 149: return 0xc0000101;
    case 150: return 0x1d9;
    case 144: return 0x10;          /* the TSC: the guest reads it natively, the offset is the VMCB's */
    }
    return 0;
}

/**
 * @brief Enable framework-managed access to an MSR.
 *
 * @param v vCPU object.
 * @param idx Array index.
 *
 * @return The kern_return_t result.
 */
kern_return_t managedOn(HvVcpu *v, unsigned idx)
{
    if (uint32_t sm = slotMsr(idx)) {
        uint64_t unused = 0;
        return hvFromIo(v->cpu->msrOp(AMDHV_MSR_NATIVE_ENABLE, sm, 0, &unused));
    }
    if (idx < 1 || idx > amdhv::hv::kMsrCacheMax || !amdhv::hv::kMsrOfIdx[idx])
        return kHvBadArg;
    if (v->ro[kRoMsrPos + idx] != 0xff)
        return kHvOk;                                     /* already managed */
    if (v->nManaged >= 255)
        return kHvNoRes;
    uint32_t msr = amdhv::hv::kMsrOfIdx[idx];
    uint64_t val = 0;
    IOReturn rc = v->cpu->msrOp(AMDHV_MSR_NATIVE_ENABLE, msr, 0, &val);
    if (rc != kIOReturnSuccess)
        return hvFromIo(rc);
    rc = v->cpu->msrOp(AMDHV_MSR_READ, msr, 0, &val);
    if (rc != kIOReturnSuccess) {
        /* The MSR is native now but its value was not captured: undo the enable instead of
         * publishing a managed entry built on an unread (zeroed) value. */
        uint64_t unused = 0;
        IOReturn rb = v->cpu->msrOp(AMDHV_MSR_NATIVE_DISABLE, msr, 0, &unused);
        if (rb != kIOReturnSuccess)
            AMDHV_WARN("hv front end: managed MSR index %u (0x%x): read failed (0x%x) and native disable rollback failed (0x%x)",
                       idx, msr, (unsigned)rc, (unsigned)rb);
        return hvFromIo(rc);
    }
    unsigned pos = v->nManaged++;
    v->managedIdx[pos] = (uint8_t)idx;
    __builtin_memcpy(v->msrPage + pos * 16, &msr, 4);
    __builtin_memcpy(v->msrPage + pos * 16 + 8, &val, 8);
    v->ro[kRoMsrPos + idx] = (uint8_t)pos;
    msrSetValid(v, idx, false);
    return kHvOk;
}

/**
 * @brief Disable framework-managed access to an MSR.
 *
 * @param v vCPU object.
 * @param idx Array index.
 *
 * @return The kern_return_t result.
 */
kern_return_t managedOff(HvVcpu *v, unsigned idx)
{
    if (uint32_t sm = slotMsr(idx)) {
        uint64_t unused = 0;
        return hvFromIo(v->cpu->msrOp(AMDHV_MSR_NATIVE_DISABLE, sm, 0, &unused));
    }
    if (idx < 1 || idx > amdhv::hv::kMsrCacheMax || !amdhv::hv::kMsrOfIdx[idx])
        return kHvBadArg;
    uint8_t pos = v->ro[kRoMsrPos + idx];
    if (pos == 0xff)
        return kHvOk;
    uint64_t val = 0;
    __builtin_memcpy(&val, v->msrPage + pos * 16 + 8, 8);
    IOReturn rc = v->cpu->msrOp(AMDHV_MSR_NATIVE_DISABLE, amdhv::hv::kMsrOfIdx[idx], 0, &val);
    if (rc != kIOReturnSuccess)
        return hvFromIo(rc);               /* keep the managed list and cache intact on failure */
    v->managedIdx[pos] = 0;                                /* the list keeps a hole, positions never move */
    v->ro[kRoMsrPos + idx] = 0xff;
    __builtin_memcpy(&val, v->msrPage + pos * 16 + 8, 8);
    *msrValWord(v, idx) = val;                             /* the last value stays readable from the cache */
    msrSetValid(v, idx, true);
    v->applied[idx] = val;
    v->appliedKnown[idx] = 1;
    return kHvOk;
}

/**
 * @brief Enable Managed.
 *
 * @param target Trap target supplied by the framework.
 * @param idx Array index.
 *
 * @return The kern_return_t result.
 */
kern_return_t tEnableManaged(void *target, uint64_t idx)
{
    note(HV_THREAD_TRAP, 3, idx);
    HvVcpu *v = static_cast<HvVcpu *>(target);
    if (!v)
        return kHvNoDev;
    VcpuPin pin(v);
    if (!pin)
        return kHvNoDev;
    unsigned msrIdx = 0;
    if (!amdhv::hv::managedMsrIndex(idx, &msrIdx))
        return kHvBadArg;
    return managedOn(v, msrIdx);
}

/**
 * @brief Disable Managed.
 *
 * @param target Trap target supplied by the framework.
 * @param idx Array index.
 *
 * @return The kern_return_t result.
 */
kern_return_t tDisableManaged(void *target, uint64_t idx)
{
    note(HV_THREAD_TRAP, 4, idx);
    HvVcpu *v = static_cast<HvVcpu *>(target);
    if (!v)
        return kHvNoDev;
    VcpuPin pin(v);
    if (!pin)
        return kHvNoDev;
    unsigned msrIdx = 0;
    if (!amdhv::hv::managedMsrIndex(idx, &msrIdx))
        return kHvBadArg;
    return managedOff(v, msrIdx);
}

/** arg = (access << 32) | cache index; any access means "the guest uses it without exits". The
 * index is the low word by design: take it explicitly instead of truncating the whole argument. */
kern_return_t tSetMsrAccess(void *target, uint64_t arg)
{
    note(HV_THREAD_TRAP, 10, arg);
    HvVcpu *v = static_cast<HvVcpu *>(target);
    if (!v)
        return kHvNoDev;
    VcpuPin pin(v);
    if (!pin)
        return kHvNoDev;
    const unsigned idx = (unsigned)(arg & 0xFFFFFFFFull);
    return (arg >> 32) ? managedOn(v, idx) : managedOff(v, idx);
}

void foldHostTscLossIntoClockLocked(HvVm *vm)
{
    const uint64_t hostTscLoss = amdhv::svm::hostTscLoss();
    const uint64_t applied = __atomic_load_n(&vm->clockHostTscLoss, __ATOMIC_ACQUIRE);
    if (!amdhv::tsc::clockFoldPending(hostTscLoss, applied))
        return;
    uint64_t *clockAdjust = reinterpret_cast<uint64_t *>(vm->kva[2] + 8);
    const uint64_t rebased = __atomic_load_n(clockAdjust, __ATOMIC_RELAXED) + (hostTscLoss - applied);
    __atomic_store_n(clockAdjust, rebased, __ATOMIC_RELEASE);
    __atomic_store_n(&vm->clockHostTscLoss, hostTscLoss, __ATOMIC_RELEASE);
}

/** hv_vm_sync_tsc: the guest sees `tsc` now; every vCPU gets the same offset. */
kern_return_t tVmSyncTsc(void *target, uint64_t tsc)
{
    note(HV_TASK_TRAP, 7, tsc);
    HvVm *vm = vmPin(static_cast<HvVm *>(target));
    if (!vm)
        return kHvNoDev;
    const uint64_t hostTscLoss = amdhv::svm::hostTscLoss();
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    uint64_t offset = tsc - (((uint64_t)hi << 32) | lo);
    IOLockLock(vm->lock);
    IOLockLock(vm->tscLock);
    foldHostTscLossIntoClockLocked(vm);
    vm->shared->syncTsc(offset, hostTscLoss);
    for (unsigned id = 0; id < kMaxVcpus; id++)
        if (vm->vcpu[id]) {
            uint64_t *flags = reinterpret_cast<uint64_t *>(vm->vcpu[id]->rw);
            *flags = amdhv::tsc::flagsAfterSync(*flags);
        }
    IOLockUnlock(vm->tscLock);
    IOLockUnlock(vm->lock);
    vmUnpin(vm);
    return kHvOk;
}

/* The general registers live in the page, indexed by the framework's register number. */
enum { R_RAX = 2, R_RCX = 3, R_RDX = 4, R_RBX = 5, R_RSI = 6, R_RDI = 7, R_RSP = 8, R_RBP = 9, R_R8 = 10, R_CR2 = 38, R_TPR = 49 };
/* ---- thread traps: the VMRUN loop ---- */

constexpr uint32_t kRunFields[AMDHV_RUN_NFIELDS] = {
#define AMDHV_X(enc) enc,
    AMDHV_RUN_FIELDS_LIST(AMDHV_X)
#undef AMDHV_X
};
static_assert(kRunFields[0] == 0x4402, "vcpuRun reads the exit reason from fields[0]");
constexpr unsigned kSlotRsp = 75, kSlotRip = 76, kSlotRflags = 77;

/**
 * @brief Enter the guest for one vCPU through the framework trap.
 *
 * @param target Trap target supplied by the framework.
 * @param deadline Absolute mach time deadline.
 *
 * @return The kern_return_t result.
 */
static kern_return_t vcpuRun(void *target, uint64_t deadline)
{
    HvVcpu *v = static_cast<HvVcpu *>(target);
    if (!v)
        return kHvNoDev;
    VcpuPin pin(v);
    if (!pin)
        return kHvNoDev;
    com_amdhv_AMDHVVm *cpu = v->cpu;

    /* A halt that ended by this re-entry counts as idle time (hv_vcpu_get_idle_time: the time the
     * kernel spends on instructions that idle the vCPU, e.g. HLT). The halt interval runs from the
     * HLT exit below until the client runs the vCPU again, which is when an interrupt woke it. */
    if (v->haltSince) {
        uint64_t haltNs = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - v->haltSince, &haltNs);
        v->idleNs += haltNs;
        v->haltSince = 0;
    }

    /* 1. What the client changed since the last run: registers from the page, VMCS fields from the dirty slots. */
    /* A CPUID exit goes to the client, which writes the answer and resumes: filter the answer before it
     * reaches the core. Leaf 7 loses PKU/OSPKE because macOS never enables PKRU in XCR0, so a guest that
     * sees PKU sets CR4.PKE and then fails every signal frame; Fn8000_0007 loses TscRateMsr because the
     * core has no guest TSC scaling; Fn8000_000A keeps only the SVM features AMDHV implements. */
    if (v->cpuidPending) {
        *gprWord(v, R_RCX) = amdhv::cpuid::filterGuestCpuidEcx(v->cpuidLeaf, v->cpuidSub, (uint32_t)*gprWord(v, R_RCX));
        *gprWord(v, R_RDX) = amdhv::cpuid::filterGuestCpuidEdx(v->cpuidLeaf, (uint32_t)*gprWord(v, R_RDX));
    }
    v->cpuidPending = false;

    AMDHVRegs regs = {};
    cpu->getControlRegs(&regs.rsp, &regs.rip, &regs.rflags);
    regs.rax = *gprWord(v, R_RAX);
    regs.rcx = *gprWord(v, R_RCX);
    regs.rdx = *gprWord(v, R_RDX);
    regs.rbx = *gprWord(v, R_RBX);
    regs.rsi = *gprWord(v, R_RSI);
    regs.rdi = *gprWord(v, R_RDI);
    regs.rbp = *gprWord(v, R_RBP);
    uint64_t *r8_15[8] = {&regs.r8, &regs.r9, &regs.r10, &regs.r11, &regs.r12, &regs.r13, &regs.r14, &regs.r15};
    for (unsigned i = 0; i < 8; i++)
        *r8_15[i] = *gprWord(v, R_R8 + i);
    const uint64_t flags = *reinterpret_cast<uint64_t *>(v->rw);   /* 0x01 slots, 0x04 MSRs, 0x08 misc; 0x20 XCR0, 0x40 DRs, 0x80 FP state, 0x100 TSC */
    const uint64_t tscGenAtEntry = v->vm->shared->tscSyncGeneration();
    foldHostTscLossIfChanged(v->vm);
    uint64_t dirty[2] = {*dirtyWord(v, 0), *dirtyWord(v, 1)};
    auto isDirty = [&](unsigned slot) { return (dirty[slot >> 6] >> (slot & 63)) & 1; };
    if (isDirty(kSlotRsp))
        regs.rsp = *slotWord(v, kSlotRsp);
    if (isDirty(kSlotRip))
        regs.rip = *slotWord(v, kSlotRip);
    if (isDirty(kSlotRflags))
        regs.rflags = *slotWord(v, kSlotRflags);
    unsigned rejected = 0;
    AMDHVVmcsWrite batch[8];
    unsigned batchN = 0;
    auto flushBatch = [&]() {
        if (!batchN)
            return;
        uint32_t failed = 0, firstFailed = 0;
        IOReturn firstRc = kIOReturnSuccess;
        cpu->vmcsWriteMany(batch, batchN, &failed, &firstFailed, &firstRc);
        if (failed) {
            rejected += failed;
            static volatile SInt32 logged;
            if (OSIncrementAtomic(&logged) < 20)
                AMDHV_INFO("hv front end: VMCS write refused by the core: field %#x value %#llx (0x%x, %u of %u in batch)",
                         batch[firstFailed].field, (unsigned long long)batch[firstFailed].value, firstRc, failed, batchN);
        }
        batchN = 0;
    };
    auto queueWrite = [&](uint32_t field, uint64_t value) {
        batch[batchN].field = field;
        batch[batchN].value = value;
        if (++batchN == 8)
            flushBatch();
    };
    const uint64_t dirtyMask[2] = {
        dirty[0] & ~(1ull << 0), /* slot 0 unused */
        dirty[1] & ((1ull << (kCacheSlots - 64)) - 1ull)
    };
    for (unsigned w = 0; w < 2; w++) {
        uint64_t bits = dirtyMask[w];
        /* RSP/RIP/RFLAGS are consumed above; never write them as generic VMCS slots. */
        if (w == 1)
            bits &= ~((1ull << (kSlotRsp - 64)) | (1ull << (kSlotRip - 64)) | (1ull << (kSlotRflags - 64)));
        while (bits) {
            const unsigned bit = (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1;
            const unsigned slot = w * 64 + bit;
            const uint32_t field = amdhv::hv::kSlotField[slot];
            if (!field)
                continue;
            const uint64_t value = *slotWord(v, slot);
            if (field == 0x4002) {
                /* Handle separately so the cached processor controls stay coherent. */
                flushBatch();
                IOReturn wr = cpu->vmcsWrite(field, value);
                if (wr == kIOReturnSuccess)
                    v->procCtls = value;
                else {
                    rejected++;
                    static volatile SInt32 logged;
                    if (OSIncrementAtomic(&logged) < 20)
                        AMDHV_INFO("hv front end: VMCS write refused by the core: field %#x slot %u value %#llx (0x%x)", field, slot,
                                 (unsigned long long)value, wr);
                }
                continue;
            }
            queueWrite(field, value);
        }
    }
    flushBatch();
    if (rejected && v->id == 0)
        AMDHV_DBG("hv front end: %u VMCS writes were not accepted by the core", rejected);
    *dirtyWord(v, 0) = 0;
    *dirtyWord(v, 1) = 0;
    *reinterpret_cast<uint64_t *>(v->rw) = 0;

    /* XCR0 and the FP state: the client's copy (rw array) when it wrote one, the core's own otherwise. */
    if (flags & (0x80 | 0x20)) {
        AMDHVFpuState *f = &v->fpu;
        cpu->getFpu(f);
        if (flags & 0x80) {
            uint32_t n = f->size < v->vm->fpStride ? f->size : v->vm->fpStride;
            bcopy(v->vm->kva[0] + kRwFpOff + v->id * v->vm->fpStride, f->area, n);
        }
        /* The client's XCR0 first: trimXstateBv() must compare against the value being enabled in this
         * batch (both wider FP-image writes and XCR0-only shrinks); clearing disabled XSTATE_BV bits
         * resets those components to init state if later re-enabled. */
        f->xcr0 = *gprWord(v, R_XCR0);
        amdhv::fpu::trimXstateBv(f->area, f->size, f->xcr0);
        IOReturn fr = cpu->setFpu(f);
        if (fr != kIOReturnSuccess)
            AMDHV_INFO("hv front end: FP state/XCR0 refused by the core (0x%x), xcr0 %#llx", fr, (unsigned long long)f->xcr0);
    }
    /* hv_vcpu_set_tsc_relative: the framework records the requested value in the rw slice and sets
     * flag 0x100. The guest must read hv_tsc_clock() + value, and hv_tsc_clock() is rdtsc plus the
     * commpage's (adjust - base), so both terms go into the VMCB TSC offset. */
    const uint64_t tscGenNow = v->vm->shared->tscSyncGeneration();
    const amdhv::tsc::OffsetChoice tscChoice =
        amdhv::tsc::chooseOffset(flags, tscGenAtEntry, tscGenNow, cpu->tscSyncApplied());
    if (tscChoice == amdhv::tsc::OffsetChoice::Relative) {
        /* Only a relative TSC request needs the lock: normal runs and pending syncs (handled in
         * the core's run loop) stay lock-free. Re-check the generation under the lock so a
         * concurrent hv_vm_sync_tsc wins over the captured relative request. */
        IOLockLock(v->vm->tscLock);
        if (amdhv::tsc::chooseOffset(flags, tscGenAtEntry,
                v->vm->shared->tscSyncGeneration(), cpu->tscSyncApplied()) ==
            amdhv::tsc::OffsetChoice::Relative) {
            const volatile uint64_t *comm = reinterpret_cast<const volatile uint64_t *>(v->vm->kva[2]);
            const uint64_t rel = *reinterpret_cast<const uint64_t *>(v->rw + kRwTscRelative);
            const uint64_t off = amdhv::tsc::guestOffset(comm[0], comm[1], rel);
            IOReturn tr = cpu->vmcsWrite(0x2010, off);
            if (tr != kIOReturnSuccess) {
                static volatile SInt32 tscLogged;
                if (OSIncrementAtomic(&tscLogged) < 3)
                    AMDHV_INFO("hv front end: TSC offset %#llx refused by the core (0x%x)", (unsigned long long)off,
                             (unsigned)tr);
            }
        }
        IOLockUnlock(v->vm->tscLock);
    }
    /* Debug registers (DR7 is a slot and went with the others). */
    if (flags & 0x40) {
        for (unsigned n = 0; n < 4; n++)
            cpu->vmcsWrite(0xF010 + 2 * n, *gprWord(v, R_DR0 + n));
        cpu->vmcsWrite(0xF002, *gprWord(v, R_DR6));
    }
    /* MSRs of the cache: every valid entry whose value is not what the core was last given. */
    if (flags & 0x4) {
        for (unsigned idx = 1; idx <= amdhv::hv::kMsrCacheMax; idx++) {
            uint32_t msr = amdhv::hv::kMsrOfIdx[idx];
            if (!msr || !msrIsValid(v, idx))
                continue;
            uint64_t val = *msrValWord(v, idx);
            if (v->appliedKnown[idx] && v->applied[idx] == val)
                continue;
            uint64_t unused = 0;
            IOReturn mr = cpu->msrOp(AMDHV_MSR_WRITE, msr, val, &unused);
            v->applied[idx] = val;
            v->appliedKnown[idx] = 1;
            if (mr != kIOReturnSuccess) {
                static volatile SInt32 logged;
                if (OSIncrementAtomic(&logged) < 20)
                    AMDHV_INFO("hv front end: MSR %#x write refused by the core (0x%x), value %#llx", msr, mr, (unsigned long long)val);
            }
        }
    }

    /* HV_X86_TPR is the 8-bit APIC TPR (class in bits 7:4); the core's V_TPR is the 4-bit class. A monitor decides from it whether it may inject an
     * interrupt and answers the guest's CR8 reads from it, so a write has to reach the core and read back (read<<4, write>>4). */
    {
        const uint64_t tpr = *gprWord(v, R_TPR);
        if (v->vm->apicAccel)
            v->lapic.tpr = (uint32_t)tpr;
        if (tpr != v->tprPage) {
            cpu->vmcsWrite(0xF004, (tpr >> 4) & 0xF);
            v->tprPage = tpr;
        }
    }
    {
        /* CR2 is a register of the page, not a VMCS slot: a client that injects a #PF writes it there first. */
        const uint64_t cr2 = *gprWord(v, R_CR2);
        if (cr2 != v->cr2Page) {
            cpu->vmcsWrite(0xF000, cr2);
            v->cr2Page = cr2;
        }
    }

    /* NMI-window exiting is answered here: NMI blocking is not tracked, so the window is open at once (a client that sets the control wants
     * to inject an NMI and clears the control when the exit arrives). Exit reason 8, qualification 0, no guest instruction runs. */
    {
        uint64_t procCtls = 0;
        const bool haveCtls = cpu->vmcsRead(0x4002, &procCtls) == kIOReturnSuccess;
        if (haveCtls)
            v->procCtls = procCtls;
        if (haveCtls && !v->tprLogged && (procCtls & (1u << 21)) && !(procCtls & (1u << 19))) {
            v->tprLogged = true;
            AMDHV_INFO("hv front end: vcpu%u of this client uses the TPR shadow (processor controls %#llx)", v->id, (unsigned long long)procCtls);
        }
        if (haveCtls && (procCtls & (1u << 22))) {
            const unsigned slotReason = amdhv::hv::kFieldSlot[0x4402 >> 1], slotQual = amdhv::hv::kFieldSlot[0x6400 >> 1];
            if (slotReason && slotReason < kCacheSlots) {
                *slotWord(v, slotReason) = 8;
                markValid(v, slotReason);
            }
            if (slotQual && slotQual < kCacheSlots) {
                *slotWord(v, slotQual) = 0;
                markValid(v, slotQual);
            }
            /* The VMCS fields of this batch were applied above; the registers (RIP, RSP, RFLAGS, the GPRs) are applied by runEx, which this path skips,
             * and the dirty bits are already cleared. A client's SMM entry can arrive like this (NMI window first, then CS, RIP... in one batch): the
             * guest must get the new CS together with the new RIP, not run off with the old one. */
            cpu->setRegs(&regs);
            return kHvOk;
        }
    }

    /* In-kernel APIC: feed pending IRQs from the 8259A/IOAPIC models into this vCPU's LAPIC, then
     * present the highest priority vector through the VM-entry event-injection field. The core's
     * applyControls() turns that field into VMCB.eventInj; existing client injections win. */
    if (v->vm->apicAccel) {
        /* Task traps 10/11 deliver IRQs into these same models, so serialize the whole APIC feed
         * with them. The lock is dropped before runEx() takes the core's fLock; the order here is
         * vm->lock -> fLock; tVmSyncTsc takes vm->lock -> tscLock -> fRegLock and never fLock. */
        IOLockLock(v->vm->lock);
        if (v->id == 0) {
            for (unsigned p = 0; p < 2; p++) {
                const unsigned vec = amdhv::apic::atpicPending(v->vm->atpic[p]);
                if (vec)
                    amdhv::apic::setIrr(v->lapic, vec);
            }
            const unsigned vec = amdhv::apic::pendingVector(v->vm->ioapic);
            if (vec)
                amdhv::apic::setIrr(v->lapic, vec);
        }
        uint64_t pending = 0;
        const bool freeSlot = cpu->vmcsRead(0x4016, &pending) == kIOReturnSuccess && !(pending & (1ull << 31));
        if (freeSlot) {
            const unsigned vec = amdhv::apic::takeInterrupt(v->lapic);
            if (vec)
                cpu->vmcsWrite(0x4016, (1ull << 31) | vec);  /* external interrupt, no error code */
        }
        IOLockUnlock(v->vm->lock);
    }

    /* 2. Run. */
    *validWord(v, 0) = 0;                              /* the guest changes things: nothing in the cache is trusted until refilled */
    *validWord(v, 1) = 0;
    v->in.flags = AMDHV_RUN_REGS;
    v->in.nWrites = 0;
    v->in.regs = regs;
    const uint64_t inRax = regs.rax, inRcx = regs.rcx, inRdx = regs.rdx;       /* what the client set before this entry */
    IOReturn rc = cpu->runEx(&v->in, &v->out, deadline);
    if (rc != kIOReturnSuccess) {
        static volatile SInt32 failed;
        if (OSIncrementAtomic(&failed) < 30)
            AMDHV_INFO("hv front end: run vcpu%u failed: 0x%x (rip %#llx)", v->id, rc, (unsigned long long)regs.rip);
        return hvFromIo(rc);
    }
    /*
     * hv_vcpu_get_exec_time reads the first word of the read-only page and never traps, so it has to be
     * current. hv_vcpu_get_idle_time reads the second word: the cumulative HLT idle time accumulated
     * at the top of this function (halt exits return to the client, so the halt interval is the time
     * from the HLT exit until the client runs this vCPU again).
     */
    {
        const uint64_t execNs = cpu->execTimeNs();
        __builtin_memcpy(v->ro, &execNs, sizeof(execNs));
        __builtin_memcpy(v->ro + sizeof(execNs), &v->idleNs, sizeof(v->idleNs));
    }

    /* Sampled run-exit log for debugging stalled guests without flooding the default INFO ring. */
    if (amdhv::log::level() >= AMDHV_LOG_DEBUG) {
        static volatile SInt32 runs;
        SInt32 n = OSIncrementAtomic(&runs) + 1;
        if (n <= 120 || (n % 5000) == 0) {
            uint64_t reason = 0, qual = 0, ilen = 0, intr = 0, cr0 = 0;
            for (unsigned i = 0; i < AMDHV_RUN_NFIELDS; i++) {
                const uint64_t f = v->out.fields[i];
                switch (kRunFields[i]) {
                case 0x4402: reason = f; break;
                case 0x6400: qual = f; break;
                case 0x440c: ilen = f; break;
                case 0x4824: intr = f; break;
                case 0x6800: cr0 = f; break;
                default: break;
                }
            }
            AMDHV_DBG("hv front end: run #%d vcpu%u reason=%llu qual=%#llx ilen=%llu rip=%#llx rflags=%#llx rax=%#llx rcx=%#llx rdx=%#llx in_rax=%#llx in_rcx=%#llx in_rdx=%#llx intr=%#llx cr0=%#llx",
                     (int)n, v->id, (unsigned long long)(reason & 0xffff), (unsigned long long)qual, (unsigned long long)ilen,
                     (unsigned long long)v->out.regs.rip, (unsigned long long)v->out.regs.rflags, (unsigned long long)v->out.regs.rax,
                     (unsigned long long)v->out.regs.rcx, (unsigned long long)v->out.regs.rdx, (unsigned long long)inRax, (unsigned long long)inRcx,
                     (unsigned long long)inRdx, (unsigned long long)intr, (unsigned long long)cr0);
        }
    }
    {
        /* AMDHV_RUN_FIELDS_LIST starts with the exit reason (0x4402): index 0. */
        const uint64_t exitReason = v->out.fields[0];
        if ((exitReason & 0xFFFF) == 10) {
            v->cpuidPending = true;
            v->cpuidLeaf = (uint32_t)v->out.regs.rax;
            v->cpuidSub = (uint32_t)v->out.regs.rcx;
        }
        if ((exitReason & 0xFFFF) == 12)        /* VMX_HLT: the halt interval starts now */
            v->haltSince = mach_absolute_time();
    }
    fpuToPage(v);                                       /* the core's FP state and XCR0 after the run */
    /* The framework's hv_vcpu_exit_info() reads this payload straight out of the ro page. Clear
     * it every run so a stale exit is never reported after an unrelated exit. */
    if (v->vm->apicAccel) {
        AMDHVExitInfo xi = v->cpu->takeApicExitInfo();
        amdhv_exitinfo_encode(v->ro, &xi);
    }
    v->ro[kRoSynced] &= ~1;                             /* the DRs in the page are stale: the next read of one asks (thread trap 11) */
    for (unsigned pos = 0; pos < v->nManaged; pos++) {  /* managed MSRs live in the guest: their values are read from the core after each run */
        unsigned idx = v->managedIdx[pos];
        if (!idx)
            continue;
        uint64_t mv = 0;
        if (cpu->msrOp(AMDHV_MSR_READ, amdhv::hv::kMsrOfIdx[idx], 0, &mv) == kIOReturnSuccess) {
            __builtin_memcpy(v->msrPage + pos * 16 + 8, &mv, 8);
            v->applied[idx] = mv;                       /* what the core holds now: a client write of the old value must not be skipped */
            v->appliedKnown[idx] = 1;
        }
        msrSetValid(v, idx, false);                     /* so that a read goes to the list */
    }
    refreshCachedMsrFromCore(v, kSpecCtrlCacheIndex, amdhv::msr::MSR_SPEC_CTRL);

    /* 3. What happened: the registers into the page, the exit information into its slots, exactly those valid. */
    const AMDHVRegs &o = v->out.regs;
    *gprWord(v, R_RAX) = o.rax;
    *gprWord(v, R_RCX) = o.rcx;
    *gprWord(v, R_RDX) = o.rdx;
    *gprWord(v, R_RBX) = o.rbx;
    *gprWord(v, R_RSI) = o.rsi;
    *gprWord(v, R_RDI) = o.rdi;
    *gprWord(v, R_RBP) = o.rbp;
    const uint64_t *or8_15[8] = {&o.r8, &o.r9, &o.r10, &o.r11, &o.r12, &o.r13, &o.r14, &o.r15};
    for (unsigned i = 0; i < 8; i++)
        *gprWord(v, R_R8 + i) = *or8_15[i];
    *slotWord(v, kSlotRsp) = o.rsp;
    *slotWord(v, kSlotRip) = o.rip;
    *slotWord(v, kSlotRflags) = o.rflags;
    /* CR2 and TPR are registers in the page, not VMCS slots (indices 17/11 in AMDHV_RUN_FIELDS_LIST). */
    v->cr2Page = v->out.fields[17];
    *gprWord(v, R_CR2) = v->cr2Page;
    v->tprPage = (v->out.fields[11] & 0xF) << 4;
    *gprWord(v, R_TPR) = v->tprPage;
    for (unsigned i = 0; i < AMDHV_RUN_NFIELDS; i++) {
        const unsigned slot = amdhv::hv::kRunFieldSlot[i];
        if (slot)
            *slotWord(v, slot) = v->out.fields[i];
    }
    *validWord(v, 0) = amdhv::hv::kRunOutputValid0;
    *validWord(v, 1) = amdhv::hv::kRunOutputValid1;
    return kHvOk;
}

/**
 * @brief Vcpu Run.
 *
 * @param target Trap target supplied by the framework.
 * @param arg Trap argument supplied by the framework.
 *
 * @return The kern_return_t result.
 */
kern_return_t tVcpuRun(void *target, uint64_t arg)
{
    note(HV_THREAD_TRAP, 0, arg);
    return vcpuRun(target, 0);
}

/**
 * @brief Vcpu Run Until.
 *
 * @param target Trap target supplied by the framework.
 * @param arg Trap argument supplied by the framework.
 *
 * @return The kern_return_t result.
 */
kern_return_t tVcpuRunUntil(void *target, uint64_t arg)
{
    note(HV_THREAD_TRAP, 1, arg);
    /* 0 is a deadline that passed at boot: keep it distinct from "no deadline" (HV_DEADLINE_FOREVER). */
    const uint64_t deadline = arg == ~0ull ? 0 : (arg ? arg : 1);
    return vcpuRun(target, deadline);
}

/** hv_vcpu_interrupt: `arg` is a mask of vCPU ids. */
kern_return_t tVcpuInterrupt(void *target, uint64_t arg)
{
    note(HV_TASK_TRAP, 13, arg);
    HvVm *vm = vmPin(static_cast<HvVm *>(target));
    if (!vm)
        return kHvNoDev;
    IOLockLock(vm->lock);                              /* a vCPU cannot be freed while the lock is held */
    for (unsigned id = 0; id < kMaxVcpus; id++)
        if (((arg >> id) & 1) && vm->vcpu[id] && vm->vcpu[id]->cpu)
            vm->vcpu[id]->cpu->kick();
    IOLockUnlock(vm->lock);
    vmUnpin(vm);
    return kHvOk;
}

/** Callbacks the kernel makes. They must not log: `suspend` can run with interrupts off. A thread that dies leaves its vCPU to the
 * task; the task's VM is freed with the task. */
void cbNoopVcpu(void *) {}
/**
 * @brief No-op callback for volatile-state notifications.
 */
void cbNoopVolatile(void *, int) {}
/**
 * @brief Free a task VM when the owning task exits, once no trap still holds it.
 *
 * @param target The exiting task's VM.
 */
void cbTaskDestroy(void *target)
{
    HvVm *vm = static_cast<HvVm *>(target);
    if (!vm)
        return;
    /* Mark the VM dead so no new trap pins it, then wait for the traps that already hold it. The
     * old code freed it immediately; on exec() other threads can still be inside a trap.
     * Thread traps hold no task pin, so claim every bound vCPU too: mark it dying, take
     * teardown's own pin (refs + inFlight) so it stays alive while kicked, then drop the
     * pin once the kick is in. The in-flight wait below then covers thread traps as well.
     * A vCPU whose destroy is already in flight is dying already and keeps its own
     * in-flight pin until it has freed the vCPU, which this wait also covers. */
    HvVcpu *claimed[kMaxVcpus];
    unsigned  nClaimed = 0;
    IOLockLock(gTargetLock);
    vm->dying = true;
    IOLockLock(vm->lock);
    for (unsigned i = 0; i < kMaxVcpus; i++) {
        HvVcpu *v = vm->vcpu[i];
        if (v && !v->dying) {
            v->dying = true;
            v->refs++;
            vm->inFlight++;
            claimed[nClaimed++] = v;
        }
    }
    IOLockUnlock(vm->lock);
    IOLockUnlock(gTargetLock);
    for (unsigned i = 0; i < nClaimed; i++) {
        if (claimed[i]->cpu)
            claimed[i]->cpu->kick();
        vcpuUnpin(claimed[i]);
    }
    IOLockLock(gTargetLock);
    while (!amdhv::vmtarget::teardownCanFree(vm->dying, vm->inFlight))
        IOLockSleep(gTargetLock, (void *)&vm->inFlight, THREAD_UNINT);
    IOLockUnlock(gTargetLock);
    vmFree(vm);
}

/** hv_suspend() runs on the boot CPU after the other CPUs are off and the APIC is shut down, so it
 * cannot rendezvous or touch MSRs. It only closes the door on new guest entries; the PM notification
 * in AMDHV.cpp clears EFER.SVME/VM_HSAVE_PA while every CPU is still up. hv_resume() runs before the
 * APs are online, so it only moves the epoch that makes each vCPU reload its VMCB. */
void cbHvSuspend(void) { amdhv::svm::noteSuspend(); }
/**
 * @brief Notify the SVM layer that the host resumed from sleep.
 */
void cbHvResume(void) { amdhv::svm::noteResume(); }

/* IOReturn of the existing VM code -> the codes the framework expects. */
/** ---- IOReturn -> Hypervisor.framework error codes ---- */
kern_return_t hvFromIo(IOReturn r)
{
    switch ((uint32_t)r) {
    case 0:
        return kHvOk;
    case 0xe00002bd: case 0xe00002be: case 0xe00002db: case 0xe00002de:      /* NoMemory NoResources NoSpace CannotWire */
        return kHvNoRes;
    case 0xe00002c0: case 0xe00002d8: case 0xe00002d9:                       /* NoDevice NotReady NotAttached */
        return kHvNoDev;
    case 0xe00002c1: case 0xe00002e2:                                         /* NotPrivileged NotPermitted */
        return kHvDenied;
    case 0xe00002c9:                                                          /* InternalError: a host fault */
        return kHvFault;
    case 0xe00002c2: case 0xe00002cf: case 0xe00002d0: case 0xe00002f0:      /* BadArgument NotWritable NotAligned NotFound */
    case 0xe00002f1: case 0xe00002c8:                                         /* Invalid VMError */
        return kHvBadArg;
    case 0xe00002c5: case 0xe00002d5:                                         /* ExclusiveAccess Busy */
        return kHvBusy;
    case 0xe00002c7:                                                          /* Unsupported */
        return kHvUnsupported;
    default:
        return kHvError;
    }
}

/* hv_vm_map_item_t: { space, uva, gpa, size, flags }, 40 bytes. Space 0 is the default address space; the
 * space API creates more (see tVmSpaceCreate). */
/* ---- task traps: memory mapping and address spaces ---- */
struct MapItem { uint64_t space, uva, gpa, size, flags; };

/**
 * @brief Map Item.
 *
 * @param vm Virtual machine object.
 * @param arg Trap argument supplied by the framework.
 * @param it Item to add.
 *
 * @return The kern_return_t result.
 */
kern_return_t mapItem(HvVm *vm, uint64_t arg, MapItem *it)
{
    if (!vm)
        return kHvNoDev;
    if (copyin((user_addr_t)arg, it, sizeof(*it)))
        return kHvError;
    if (it->space > 0xFFFFFFFFull || (it->flags >> 32))
        return kHvBadArg;
    return kHvOk;
}

/** hv_vm_space_create: `arg` points at the hv_vm_space_t the framework hands back. */
kern_return_t tVmSpaceCreate(void *target, uint64_t arg)
{
    note(HV_TASK_TRAP, 2, arg);
    HvVm *vm = vmPin(static_cast<HvVm *>(target));
    if (!vm)
        return kHvNoDev;
    uint32_t id = 0;
    kern_return_t k = hvFromIo(vm->shared->spaceCreate(&id));
    if (k == kHvOk && copyout(&id, (user_addr_t)arg, sizeof(id))) {
        vm->shared->spaceDestroy(id);           /* do not leak a space the client cannot name */
        k = kHvError;
    }
    vmUnpin(vm);
    return k;
}

/** hv_vm_space_destroy: `arg` is the space ID itself. */
kern_return_t tVmSpaceDestroy(void *target, uint64_t arg)
{
    note(HV_TASK_TRAP, 3, arg);
    HvVm *vm = vmPin(static_cast<HvVm *>(target));
    if (!vm)
        return kHvNoDev;
    kern_return_t k = arg > 0xFFFFFFFFull ? kHvBadArg : hvFromIo(vm->shared->spaceDestroy((uint32_t)arg));
    vmUnpin(vm);
    return k;
}

/**
 * @brief Vm Map.
 *
 * @param target Trap target supplied by the framework.
 * @param arg Trap argument supplied by the framework.
 *
 * @return The kern_return_t result.
 */
kern_return_t tVmMap(void *target, uint64_t arg)
{
    note(HV_TASK_TRAP, 4, arg);
    HvVm *vm = vmPin(static_cast<HvVm *>(target));
    if (!vm)
        return kHvNoDev;
    MapItem it;
    kern_return_t k = mapItem(vm, arg, &it);
    if (k) {
        vmUnpin(vm);
        return k;
    }
    kern_return_t rc = hvFromIo(vm->shared->map(current_task(), (uint32_t)it.space, it.uva, it.gpa, it.size,
                                                (uint32_t)it.flags));
    vmUnpin(vm);
    return rc;
}

/**
 * @brief Vm Unmap.
 *
 * @param target Trap target supplied by the framework.
 * @param arg Trap argument supplied by the framework.
 *
 * @return The kern_return_t result.
 */
kern_return_t tVmUnmap(void *target, uint64_t arg)
{
    note(HV_TASK_TRAP, 5, arg);
    HvVm *vm = vmPin(static_cast<HvVm *>(target));
    if (!vm)
        return kHvNoDev;
    MapItem it;
    kern_return_t k = mapItem(vm, arg, &it);
    if (k) {
        vmUnpin(vm);
        return k;
    }
    kern_return_t rc = hvFromIo(vm->shared->unmap((uint32_t)it.space, it.gpa, it.size));
    vmUnpin(vm);
    return rc;
}

/**
 * @brief Vm Protect.
 *
 * @param target Trap target supplied by the framework.
 * @param arg Trap argument supplied by the framework.
 *
 * @return The kern_return_t result.
 */
kern_return_t tVmProtect(void *target, uint64_t arg)
{
    note(HV_TASK_TRAP, 6, arg);
    HvVm *vm = vmPin(static_cast<HvVm *>(target));
    if (!vm)
        return kHvNoDev;
    MapItem it;
    kern_return_t k = mapItem(vm, arg, &it);
    if (k) {
        vmUnpin(vm);
        return k;
    }
    kern_return_t rc = hvFromIo(vm->shared->protect((uint32_t)it.space, it.gpa, it.size, (uint32_t)it.flags));
    vmUnpin(vm);
    return rc;
}

/** hv_vcpu_set_space: `arg` is the space ID (the vCPU is this thread's target). */
kern_return_t tSetSpace(void *target, uint64_t arg)
{
    note(HV_THREAD_TRAP, 6, arg);
    HvVcpu *v = static_cast<HvVcpu *>(target);
    if (!v || !v->cpu)
        return kHvNoDev;
    VcpuPin pin(v);
    if (!pin)
        return kHvNoDev;
    if (arg > 0xFFFFFFFFull)
        return kHvBadArg;
    return hvFromIo(v->cpu->setSpace((uint32_t)arg));
}

/** hv_vmx_vcpu_set_apic_address: the client tells where its virtual-APIC page is when it uses the TPR shadow. The core keeps the TPR in V_TPR and
 * never reads that page, so there is nothing to remember; the argument block is not read, so a layout we do not know cannot hurt. */
kern_return_t tSetApicAddress(void *target, uint64_t arg)
{
    note(HV_THREAD_TRAP, 9, arg);
    return target ? kHvOk : kHvNoDev;
}

/** hv_vmx_vcpu_set_shadow_access (thread trap 8): shadow-VMCS access bits have no SVM equivalent.
 * read/write_shadow_vmcs already round-trip in the framework's client-side area, so answer success
 * as a compatibility no-op, like the APIC address above. */
kern_return_t tSetShadowAccess(void *target, uint64_t arg)
{
    note(HV_THREAD_TRAP, 8, arg);
    return target ? kHvOk : kHvNoDev;
}

/* hv_vm_atpic, hv_vm_ioapic, hv_vm_lapic and hv_vm_set_apic_bus_freq arrive as one task trap with a
 * packed op code in the first word (the observed enum values are ASCII-ish sequential: 0x6a..0x7a).
 * The state lives in the VM; 0x6a/0x73 feed the per-vCPU LAPIC IRR that the run path injects. */
/* ---- task traps: APIC emulation controls ---- */
struct ApicCtlArg { uint64_t op, a, b, c, d, e, f, g; };

/**
 * @brief Int Ctl.
 *
 * @param target Trap target supplied by the framework.
 * @param arg Trap argument supplied by the framework.
 *
 * @return The kern_return_t result.
 */
kern_return_t tIntCtl(void *target, uint64_t arg)
{
    note(HV_TASK_TRAP, 10, arg);
    HvVm *vm = vmPin(static_cast<HvVm *>(target));
    if (!vm)
        return kHvNoDev;
    ApicCtlArg x;
    if (copyin((user_addr_t)arg, &x, sizeof(x))) {
        vmUnpin(vm);
        return kHvError;
    }
    const unsigned op = (unsigned)x.op & 0xFFFF;
    amdhv::apic::AtpicState &pic = vm->atpic[(x.a >> 32) & 1];
    const unsigned irq = (unsigned)x.a & 0xFF;
    /* vcpuRun() feeds these same models into the per-vCPU LAPIC, so every read and write of the
     * VM-wide APIC state has to be serialized here. One lock around the switch keeps it simple;
     * IOLock is a sleeping mutex, so copyin/copyout while holding it is fine. */
    IOLockLock(vm->lock);
    auto fail = [&]() -> kern_return_t { IOLockUnlock(vm->lock); vmUnpin(vm); return kHvError; };
    switch (op) {
    case 0x74: if (irq < 8) pic.request |= 1u << irq; break; /* latch IRR even when masked; IMR gates delivery */
    case 0x75: if (irq < 8) pic.request &= ~(1u << irq); break;
    case 0x76: { uint8_t m = pic.mask; if (copyout(&m, (user_addr_t)x.b, 1)) return fail(); break; }
    case 0x77: pic.mask = (uint8_t)(x.a >> 32); break;
    case 0x78: { uint32_t ver = 100;   /* HV_ATPIC_STATE_EXT_VER */
                 if (copyout(&ver, (user_addr_t)x.b, 4) || copyout(&pic, (user_addr_t)x.b + 4, sizeof(pic))) return fail(); break; }
    case 0x79: if (copyin((user_addr_t)x.b + 4, &pic, sizeof(pic))) return fail(); break;
    case 0x6b: amdhv::apic::assertIrq(vm->ioapic, irq); break;
    case 0x6c: amdhv::apic::deassertIrq(vm->ioapic, irq); break;
    case 0x6d: amdhv::apic::assertIrq(vm->ioapic, irq); amdhv::apic::deassertIrq(vm->ioapic, irq); break;
    case 0x6f: { uint32_t v = amdhv::apic::ioRead(vm->ioapic, vm->ioapic.ioregsel);
                 if (copyout(&v, (user_addr_t)x.b, 4)) return fail(); break; }
    case 0x70: amdhv::apic::ioWrite(vm->ioapic, vm->ioapic.ioregsel, (uint32_t)x.b); break;
    case 0x71: { uint32_t ver = 100;   /* HV_IOAPIC_STATE_EXT_VER */
                  /* the state pointer is in a; b is a framework cookie; state begins at +8 */
                  if (copyout(&ver, (user_addr_t)x.a, 4) || copyout(&vm->ioapic, (user_addr_t)x.a + 8, sizeof(vm->ioapic))) return fail(); break; }
    case 0x72: if (copyin((user_addr_t)x.a + 8, &vm->ioapic, sizeof(vm->ioapic))) return fail(); break;
    /* hv_vm_send_ioapic_intr(data): Apple documents data as an IOAPIC redirection table entry
     * (vector 7:0, mask 16, destination 63:56). Deliver to that LAPIC, or to all for 0xff. */
    case 0x73: {
        const amdhv::apic::IoapicIntrWire w = amdhv::apic::decodeIoapicIntr(x.a);
        if (!w.valid)
            break;
        for (unsigned id = 0; id < kMaxVcpus; id++) {
            HvVcpu *vcpu = vm->vcpu[id];
            if (!vcpu || !vcpu->cpu)
                continue;
            const bool selected = w.destination == 0xFF ||
                                  (w.logical ? amdhv::apic::logicalDestMatches(vcpu->lapic.ldr, vcpu->lapic.dfr, w.destination)
                                             : vcpu->lapic.apic_id == w.destination);
            if (selected)
                amdhv::apic::setIrr(vcpu->lapic, w.vector);
        }
        break;
    }
    /* hv_vm_lapic_set_intr(vcpu, vector, trigger): a carries the vCPU id in its low half and the
     * vector in bits 32..39; b's low byte is the trigger. The LAPIC arbiter (AMD APM Vol.2 ch.16)
     * picks the highest IRR entry above PPR and the run path injects it as a guest event. */
    case 0x6a: {
        const amdhv::apic::LapicIntrWire w = amdhv::apic::decodeLapicIntr(x.a, x.b);
        if (w.vcpu >= kMaxVcpus)
            break;
        HvVcpu *vcpu = vm->vcpu[w.vcpu];
        if (vcpu && vcpu->cpu)
            amdhv::apic::setIrr(vcpu->lapic, w.vector);
        break;
    }
    case 0x7a: {                        /* hv_vm_set_apic_bus_freq(freq): recorded for the APIC timer model */
        const uint64_t lo = 16000000ull, hi = 2000000000ull;
        const uint64_t freq = (x.a >= lo && x.a <= hi) ? x.a : (x.b >= lo && x.b <= hi) ? x.b : 0;
        if (freq)
            vm->apicBusFreq = freq;
        break;
    }
    default: IOLockUnlock(vm->lock); vmUnpin(vm); return kHvUnsupported;
    }
    IOLockUnlock(vm->lock);
    vmUnpin(vm);
    return kHvOk;
}

/** hv_vm_lapic_msi packs (data << 32) | addr. Route the message's vector to the addressed LAPIC(s).
 * A redirection hint or destination 0xff reaches every vCPU; logical destinations match the
 * target's LDR/DFR (flat or cluster mode, see logicalDestMatches). */
kern_return_t tLapicMsi(void *target, uint64_t arg)
{
    note(HV_TASK_TRAP, 11, arg);
    HvVm *vm = vmPin(static_cast<HvVm *>(target));
    if (!vm)
        return kHvNoDev;
    const amdhv::apic::LapicMsiWire w = amdhv::apic::decodeLapicMsi((uint32_t)arg, (uint32_t)(arg >> 32));
    if (w.valid) {
        IOLockLock(vm->lock);
        for (unsigned id = 0; id < kMaxVcpus; id++) {
            HvVcpu *vcpu = vm->vcpu[id];
            if (!vcpu || !vcpu->cpu)
                continue;
            bool selected = w.redirect || w.destination == 0xFF;
            if (!selected) {
                selected = w.logical ? amdhv::apic::logicalDestMatches(vcpu->lapic.ldr, vcpu->lapic.dfr, w.destination)
                                     : vcpu->lapic.apic_id == w.destination;
            }
            if (selected)
                amdhv::apic::setIrr(vcpu->lapic, w.vector);
        }
        IOLockUnlock(vm->lock);
    }
    vmUnpin(vm);
    return kHvOk;
}

/* hv_vm_add/remove_pio_notifier arrive as task traps 8/9 with the same five-word block:
 * addr, size, value, mach port name, flags. xnu's hv_io_notifier_grp_* owns the entries and the
 * send rights, so this front end only forwards the request to the VM's group. */
static kern_return_t ionTrap(void *target, uint64_t arg, bool add)
{
    HvVm *vm = vmPin(static_cast<HvVm *>(target));
    if (!vm || !vm->shared || !vm->shared->ionGroup())
        return kHvNoDev;
    uint64_t w[5] = {0};
    kern_return_t rc = copyin((user_addr_t)arg, w, sizeof(w)) ? kHvError : kHvOk;
    if (rc == kHvOk) {
        AMDHVIonWire x = amdhv_ion_decode(w);
        if (!x.valid)
            rc = kHvBadArg;
        else {
            hv_ion_t ion = { x.addr, x.size, x.value, x.portName, x.flags };
            kern_return_t kr = add ? hv_io_notifier_grp_add(vm->shared->ionGroup(), &ion)
                                   : hv_io_notifier_grp_remove(vm->shared->ionGroup(), &ion);
            rc = hvFromIo((IOReturn)kr);
        }
    }
    vmUnpin(vm);
    return rc;
}

kern_return_t tVmAddIon(void *target, uint64_t arg)
{
    note(HV_TASK_TRAP, 8, arg);
    return ionTrap(target, arg, true);
}

kern_return_t tVmRemoveIon(void *target, uint64_t arg)
{
    note(HV_TASK_TRAP, 9, arg);
    return ionTrap(target, arg, false);
}

/** Thread trap 13: per-vCPU APIC sub-ops. The tag is the low byte of word 0 and the state pointer
 * is word 0 shifted right by 8; apic_read/apic_write use 16-bit tags and put their result pointer
 * in word 1. The SDK ext structs put state at +8 (after version and padding). */
kern_return_t tApicSubOp(void *target, uint64_t arg)
{
    note(HV_THREAD_TRAP, 13, arg);
    HvVcpu *v = static_cast<HvVcpu *>(target);
    if (!v)
        return kHvNoDev;
    VcpuPin pin(v);
    if (!pin)
        return kHvNoDev;
    uint64_t w[4] = {0, 0, 0, 0};
    if (copyin((user_addr_t)arg, w, sizeof(w)) != 0)
        return kHvError;
    /* Wire format (decoded live on the validation host, 2026-12-09): the four argument words are
     * one little-endian bit stream — byte 0 = sub-op, bytes 1..2 = arg16 (APIC offset / ctrls /
     * LVT flavor), bytes 5..8 = the 32-bit value (apic_write only, crossing w[0]/w[1]), and the
     * result pointer follows at bit 72 (w[1] >> 8). Earlier decoders matched a 16-bit tag, which
     * conflated the offset's low byte with the tag and broke every offset except 0x80. */
    const unsigned subop = (unsigned)w[0] & 0xFF;
    const uint32_t arg16 = (uint32_t)((w[0] >> 8) & 0xFFFF);
    if (subop == 1) {                                /* hv_vcpu_apic_read */
        if (!v->vm->apicAccel)
            return kHvUnsupported;                   /* the APIC family is opt-in (HV_VM_ACCEL_APIC) */
        const user_addr_t out = (user_addr_t)(w[1] >> 8);
        IOLockLock(v->vm->lock);        /* the run path feeds this LAPIC under the same lock */
        const uint32_t value = amdhv::apic::readReg(v->lapic, arg16);
        IOLockUnlock(v->vm->lock);
        return (out && copyout(&value, out, 4)) ? kHvError : kHvOk;
    }
    if (subop == 2) {                                /* hv_vcpu_apic_write */
        if (!v->vm->apicAccel)
            return kHvUnsupported;
        const uint32_t value          = (uint32_t)(((w[0] >> 40) & 0xFFFFFFull) | ((w[1] & 0xFFull) << 24));
        IOLockLock(v->vm->lock);
        const bool applied = amdhv::apic::writeReg(v->lapic, arg16, value);
        IOLockUnlock(v->vm->lock);
        const user_addr_t out         = (user_addr_t)(w[1] >> 8);
        const uint8_t noSideEffect    = applied ? 0 : 1;
        return (out && copyout(&noSideEffect, out, 1)) ? kHvError : kHvOk;
    }
    const unsigned tag                = subop;
    const user_addr_t state = (user_addr_t)amdhv::hv::apicPointer(w[0]);
    switch (tag) {
    case 0x03: {                                     /* put_state */
        uint8_t buf[8 + sizeof(amdhv::apic::LapicState)];
        if (copyin(state, buf, sizeof(buf)))
            return kHvError;
        IOLockLock(v->vm->lock);
        const bool ok = amdhv::apic::decodeState(v->lapic, buf, sizeof(buf));
        IOLockUnlock(v->vm->lock);
        return ok ? kHvOk : kHvError;
    }
    case 0x04: {                                     /* get_state */
        uint8_t buf[8 + sizeof(amdhv::apic::LapicState)];
        IOLockLock(v->vm->lock);
        amdhv::apic::encodeState(v->lapic, buf);
        IOLockUnlock(v->vm->lock);
        return copyout(buf, state, sizeof(buf)) ? kHvError : kHvOk;
    }
    case 0x06:                                       /* apic_ctrl: ctrls in arg16 */
        if (!v->vm->apicAccel)
            return kHvUnsupported;
        IOLockLock(v->vm->lock);
        v->lapic.apic_controls = arg16;
        IOLockUnlock(v->vm->lock);
        return kHvOk;
    case 0x07:                                       /* trigger_lvt: flavor in arg16, only TIMER (1) exists */
        if (!v->vm->apicAccel)
            return kHvUnsupported;
        if (arg16 != 1)
            return kHvBadArg;
        {
            IOLockLock(v->vm->lock);
            const uint32_t lvtEntry = amdhv::apic::readReg(v->lapic, 0x320);
            const unsigned vector   = lvtEntry & 0xFF;
            if (!(lvtEntry & (1u << 16)) && ((lvtEntry >> 8) & 7) == 0 && vector >= 16)
                amdhv::apic::setIrr(v->lapic, vector);
            IOLockUnlock(v->vm->lock);
        }
        return kHvOk;
    case 0x05:                                       /* LSC enter/invalidate: no AMD equivalent, accepted */
        return kHvOk;
    case 0x00:                                       /* inject_extint: no vector in the encoding */
        if (v->vm->apicAccel) {
            IOLockLock(v->vm->lock);        /* atpic is VM-wide state, fed under this lock elsewhere */
            for (unsigned p = 0; p < 2; p++) {
                amdhv::apic::AtpicState &pic = v->vm->atpic[p];
                const unsigned vector        = amdhv::apic::atpicPending(pic);
                if (!vector)
                    continue;
                amdhv::apic::setIrr(v->lapic, vector);
                amdhv::apic::atpicClearRequest(pic, vector - pic.irq_base);   /* consumed: do not redeliver */
                break;
            }
            IOLockUnlock(v->vm->lock);
        }
        return kHvOk;
    default: {
        static volatile SInt32 logged;
        if (OSIncrementAtomic(&logged) < 8)
            AMDHV_INFO("hv front end: APIC subop %#llx unknown tag %#x", (unsigned long long)arg, tag);
        return kHvUnsupported;
    }
    }
}

template <unsigned Type, unsigned Index>
/** ---- traps this build intentionally does not implement ---- */
kern_return_t stub(void *target, uint64_t arg)
{
    (void)target;
    SInt32 n = OSIncrementAtomic((volatile SInt32 *)&gCount[Type][Index]) + 1;
    if (n <= 24 || (n % 1000) == 0)
        logTrap(Type, Index, arg, n);
    return __atomic_load_n(&gMode, __ATOMIC_ACQUIRE) >= 2 ? KERN_SUCCESS : kHvUnsupported;
}

#define S(T, I) stub<T, I>
/* Task traps: 0 vm_create, 1 vm_destroy, 2/3 space_create/destroy, 4 vm_map, 5 vm_unmap, 6 vm_protect, 7 vm_sync_tsc,
 * 8/9 (PIO notifier), 10 tIntCtl (AT-PIC/IOAPIC), 11 tLapicMsi, 12 vcpu_create and 13 vcpu_interrupt are real;
 * 14/15 are logged stubs. */
/* ---- the tables xnu calls into ---- */
const hv_trap_t kTaskTable[kTraps] = {tVmCreate, tVmDestroy, tVmSpaceCreate, tVmSpaceDestroy, tVmMap, tVmUnmap, tVmProtect,
                                      tVmSyncTsc, tVmAddIon, tVmRemoveIon, tIntCtl, tLapicMsi, tVcpuCreate, tVcpuInterrupt, S(0, 14),
                                      S(0, 15)};
/* Thread traps: 0 run, 1 run_until (deadline clamped onto the slice), 2 invalidate_tlb, 3/4 managed MSRs on/off, 5
 * vcpu_destroy, 6 set address space, 7 read slot, 8 set shadow access (no-op), 9 set APIC address (no-op),
 * 10 set_msr_access, 11 sync special regs, 12 capability of a writable slot and 13 APIC sub-ops are real;
 * 14/15 are logged stubs. */
const hv_trap_t kThreadTable[kTraps] = {tVcpuRun, tVcpuRunUntil, tInvalidateTlb, tEnableManaged, tDisableManaged, tVcpuDestroy,
                                        tSetSpace, tReadSlot, tSetShadowAccess, tSetApicAddress, tSetMsrAccess, tSyncSpecial, tCapWrite,
                                        tApicSubOp, S(1, 14), S(1, 15)};
#undef S

} // namespace

/* ---- registration, callbacks and the kern.hv_support write ---- */

namespace amdhv {
namespace hv {

/**
 * @brief Check whether the hypervisor trap tables are registered.
 *
 * @return The bool result.
 */
bool registered() { return __atomic_load_n(&gRegistered, __ATOMIC_ACQUIRE); }
/**
 * @brief Return the current front-end mode.
 *
 * @return The uint32_t result.
 */
uint32_t mode() { return __atomic_load_n(&gRegistered, __ATOMIC_ACQUIRE) ? __atomic_load_n(&gMode, __ATOMIC_ACQUIRE) : 0; }

/**
 * @brief Set Tpr Shadow.
 *
 * @param on Whether the feature is enabled.
 *
 * @return The bool result.
 */
bool setTprShadow(bool on)
{
    __atomic_store_n(&gTprShadow, on ? 1 : 0, __ATOMIC_RELEASE);
    AMDHV_SYNC("hv front end: TPR shadow is %s for the VMs created from now on", on ? "offered" : "not offered");
    return true;
}

/**
 * @brief Check whether the TPR shadow is offered to new VMs.
 *
 * @return The bool result.
 */
bool tprShadow() { return __atomic_load_n(&gTprShadow, __ATOMIC_ACQUIRE) != 0; }

/** Whether the per-exit FPU round-trip self-check is enabled (amdhv_fpu_check=1). */
bool fpuCheck() { return gFpuCheck != 0; }
/**
 * @brief Check whether the kext wrote kern.hv_support.
 *
 * @return The bool result.
 */
bool sysctlTaken() { return __atomic_load_n(&gSupportSet, __ATOMIC_ACQUIRE); }

/**
 * @brief Register the trap tables and callbacks in place of AppleHV.
 *
 * @return The bool result.
 */
static bool registerTraps()
{
    if (!gTargetLock) {
        AMDHV_WARN("hv front end: target lock missing, not registering");
        return false;
    }
    /*
     * On this Mac Apple's own AppleHV is loaded and has registered its tables (a native hv_vm_create answers with AppleHV's own
     * error). The kernel accepts only one registration, so Apple's is released first. Its callbacks are left alone: they are only
     * called for tasks and threads that have a target, and AppleHV never set one on a machine where its VM creation fails.
     */
    hv_release_traps(HV_THREAD_TRAP);
    hv_release_traps(HV_TASK_TRAP);
    if (hv_set_traps(HV_TASK_TRAP, kTaskTable, kTraps) != KERN_SUCCESS) {
        AMDHV_WARN("hv front end: hv_set_traps(task) refused");
        return false;
    }
    if (hv_set_traps(HV_THREAD_TRAP, kThreadTable, kTraps) != KERN_SUCCESS) {
        AMDHV_WARN("hv front end: hv_set_traps(thread) refused");
        hv_release_traps(HV_TASK_TRAP);
        return false;
    }
    /* The callbacks free a task's VM when the task ends, and keep the scheduler's calls (dispatch, preempt, suspend, ...) harmless.
     * Apple's callbacks are released first, as with the traps. */
    hv_release_callbacks();
    hv_callbacks_t cb = {};
    cb.dispatch = cbNoopVcpu;
    cb.preempt = cbNoopVcpu;
    cb.suspend = cbHvSuspend;
    cb.thread_destroy = cbNoopVcpu;
    cb.task_destroy = cbTaskDestroy;
    cb.volatile_state = cbNoopVolatile;
    cb.resume = cbHvResume;
    if (hv_set_callbacks(cb) != KERN_SUCCESS) {
        AMDHV_WARN("hv front end: hv_set_callbacks refused");
        hv_release_traps(HV_THREAD_TRAP);
        hv_release_traps(HV_TASK_TRAP);
        return false;
    }
    __atomic_store_n(&gRegistered, true, __ATOMIC_RELEASE);
    return true;
}

/**
 * @brief Apply a provider mode change; caller holds gLifecycleLock (or is pre-start).
 *
 * @param m Requested mode (0 refused while registered; values above 2 clamp to 2).
 *
 * @return The bool result.
 */
static bool setModeLocked(uint32_t m)
{
    if (m == 0) {
        /*
         * XNU's hv_release_* routines do not drain dispatch already in flight.
         * A VM count (including zero) cannot prove that no trap or callback is
         * executing or has been dispatched but not yet entered this provider.
         * Keep the provider installed for the kernel lifetime rather than
         * exposing a runtime unregister operation with an unproven safety case.
         */
        if (__atomic_load_n(&gRegistered, __ATOMIC_ACQUIRE)) {
            AMDHV_WARN("hv front end: runtime unregister is disabled; XNU provides no provider-dispatch quiescence barrier");
            return false;
        }
        return true;
    }
    if (m > 2)
        m = 2;
    if (!__atomic_load_n(&gRegistered, __ATOMIC_ACQUIRE)) {
        AMDHV_SYNC("AMDHV hv front end: registering in place of AppleHV");
        if (!registerTraps())
            return false;
    }
    __atomic_store_n(&gMode, m, __ATOMIC_RELEASE);
    AMDHV_INFO("hv front end: registered (mode %u: traps answered %s; trap/run tracing at debug log level)", m,
             m >= 2 ? "success" : "HV_UNSUPPORTED");
    return true;
}

/**
 * @brief Set Mode.
 *
 * @param m Requested mode.
 *
 * @return The bool result.
 */
bool setMode(uint32_t m)
{
    IOLock *lock = gLifecycleLock;
    if (!lock) {
        AMDHV_WARN("hv front end: lifecycle lock missing, refusing mode change");
        return false;
    }
    IOLockLock(lock);
    const bool ok = setModeLocked(m);
    IOLockUnlock(lock);
    return ok;
}

/**
 * @brief Decode the address of hv_support_available from hv_get_support machine code.
 *
 * @param out Output array of four registers.
 *
 * @return The bool result.
 */
bool addressFromCode(volatile int **out)
{
    const void *p = amdhv::hv::decodeSupportPtr(reinterpret_cast<const uint8_t *>(&hv_get_support));
    if (!p)
        return false;
    *out = reinterpret_cast<volatile int *>(const_cast<void *>(p));
    return true;
}

/**
 * @brief Read kern.hv_support through its sysctl OID.
 *
 * @param v Output for the integer value.
 *
 * @return The bool result.
 */
bool oidValue(int *v)
{
    int x = -1;
    size_t len = sizeof(x);
    if (sysctlbyname("kern.hv_support", &x, &len, nullptr, 0) != 0 || len != sizeof(x))
        return false;
    *v = x;
    return true;
}

/**
 * @brief Locate the kernel variable behind kern.hv_support.
 *
 * @param out Output array of four registers.
 *
 * @return The bool result.
 */
bool locateHvSupport(volatile int **out)
{
    volatile int *fromCode = nullptr;
    bool codeOk = addressFromCode(&fromCode);
    AMDHV_INFO("hv front end: hv_support_available from hv_get_support's code %#llx (%s)", (unsigned long long)(uintptr_t)fromCode,
             codeOk ? "decoded" : "code not as expected");
    if (!codeOk || ((uintptr_t)fromCode & (alignof(int) - 1)) != 0) {
        AMDHV_WARN("hv front end: decoded hv_support_available address is not int-aligned");
        return false;
    }
    /*
     * A malformed RIP displacement must not be allowed to turn into a user
     * address or a non-canonical pointer before the first kernel dereference.
     * VM_KERNEL_ADDRESS includes the kernel and kext address ranges for x86_64.
     * This is a range check, not a proof that the page is mapped or writable.
     */
    if (!amdhv::hv::isXnuKernelOrKextAddress((uintptr_t)fromCode)) {
        AMDHV_WARN("hv front end: decoded hv_support_available address is outside the kernel address range");
        return false;
    }
    *out = fromCode;
    return true;
}

/**
 * @brief Apply a kern.hv_support change; caller holds gLifecycleLock.
 *
 * @param on Whether the feature is enabled.
 *
 * @return The bool result.
 */
static bool setSysctlLocked(bool on)
{
    if (!on) {
        if (sysctlTaken() && gSupportPtr) {
            const int saved = gSupportSaved;
            *gSupportPtr = saved;
            gSupportPtr = nullptr;
            gSupportSaved = 0;
            __atomic_store_n(&gSupportSet, false, __ATOMIC_RELEASE);
            AMDHV_INFO("hv front end: kern.hv_support back to %d", saved);
        }
        return true;
    }
    if (!__atomic_load_n(&gRegistered, __ATOMIC_ACQUIRE))
        return false;
    if (sysctlTaken())
        return true;
    volatile int *p = nullptr;
    if (!locateHvSupport(&p)) {
        AMDHV_WARN("hv front end: hv_get_support() is not the code expected (another kernel build); kern.hv_support is left alone");
        return false;
    }
    int cur = *p;
    if (cur != 0 && cur != 1) {
        AMDHV_WARN("hv front end: the int at the located address is %d, not 0 or 1; kern.hv_support is left alone", cur);
        return false;
    }
    int viaOid = -1;
    if (!oidValue(&viaOid) || viaOid != cur) {          /* before writing: the OID must show the same value as the located int */
        AMDHV_WARN("hv front end: kern.hv_support reads %d through its OID but the located int is %d; refusing, nothing written", viaOid, cur);
        return false;
    }
    /*
     * One more witness before writing: the int we decoded must be the one hv_get_support() reads.
     * The OID check above only proves that the OID and the decoded int agree; a wrong decode that
     * happens to hold the same value (0 on AMD) would pass it. If the accessor and the decoded int
     * disagree, the decode is wrong and nothing is written.
     */
    const int viaAccessor = hv_get_support();
    if (viaAccessor != cur) {
        AMDHV_WARN("hv front end: hv_get_support() reads %d but the decoded int is %d; refusing, nothing written", viaAccessor, cur);
        return false;
    }
    gSupportPtr = p;
    gSupportSaved = cur;
    *p = 1;
    if (hv_get_support() != 1 || !oidValue(&viaOid) || viaOid != 1) {      /* the kernel's accessor and the OID must both see it */
        *p = cur;
        gSupportPtr = nullptr;
        gSupportSaved = 0;
        AMDHV_WARN("hv front end: after the write hv_get_support() gives %d and the OID %d, put back %d, refusing", hv_get_support(), viaOid, cur);
        return false;
    }
    __atomic_store_n(&gSupportSet, true, __ATOMIC_RELEASE);
    AMDHV_INFO("hv front end: kern.hv_support was %d, now 1 (read back through hv_get_support and the OID)", cur);
    return true;
}

/**
 * @brief Set Sysctl.
 *
 * @param on Whether the feature is enabled.
 *
 * @return The bool result.
 */
bool setSysctl(bool on)
{
    IOLock *lock = gLifecycleLock;
    if (!lock) {
        AMDHV_WARN("hv front end: lifecycle lock missing, refusing kern.hv_support change");
        return false;
    }
    IOLockLock(lock);
    const bool ok = setSysctlLocked(on);
    IOLockUnlock(lock);
    return ok;
}

/**
 * @brief Fold the current host TSC repair into every live VM's hv_tsc_clock() copy.
 *
 * The host TSC restarts near zero at S3 wake while XNU rebases its own clocks. The
 * commpage copy the client reads directly must not step backwards (hv.h: "The clock
 * value is monotonically increasing"), so it is repaired at wake for every VM before
 * the vCPUs are allowed to run again -- not just for the first vCPU that happens to
 * be pinned afterwards.
 */
void foldWakeClockAll()
{
    IOLockLock(gTargetLock);
    for (HvVm *vm = gClockVms; vm; vm = vm->clockNext) {
        IOLockLock(vm->tscLock);
        foldHostTscLossIntoClockLocked(vm);
        IOLockUnlock(vm->tscLock);
    }
    IOLockUnlock(gTargetLock);
}

/**
 * @brief Start state.
 *
 * @param service Owning IOService.
 */
void start(com_amdhv_AMDHV *service)
{
    /*
     * Record the exact OS build before provider takeover. kern.osversion is the
     * kernel's build identifier (for example, 24H241), not a compatibility
     * guarantee; it makes field reports reproducible and supports an explicit
     * XNU-build matrix.
     */
    char osBuild[32] = {};
    size_t osBuildLength = sizeof(osBuild);
    const int osBuildResult = sysctlbyname("kern.osversion", osBuild, &osBuildLength, nullptr, 0);
    if (osBuildResult == 0 && osBuildLength > 0 && osBuild[0] != '\0') {
        osBuild[sizeof(osBuild) - 1] = '\0';
        AMDHV_INFO("kernel build: kern.osversion=%s", osBuild);
    } else {
        AMDHV_WARN("could not read kern.osversion (sysctl result %d, len %zu)", osBuildResult, osBuildLength);
    }

    /*
     * kern.version normally carries the Darwin/XNU source version in its
     * kernel build string. Keep it as diagnostic evidence, not as an ABI
     * compatibility decision: downstream Apple builds can differ from tags.
     */
    char kernelVersion[512] = {};
    size_t kernelVersionLength = sizeof(kernelVersion);
    const int kernelVersionResult = sysctlbyname("kern.version", kernelVersion, &kernelVersionLength, nullptr, 0);
    if (kernelVersionResult == 0 && kernelVersionLength > 0 && kernelVersion[0] != '\0') {
        kernelVersion[sizeof(kernelVersion) - 1] = '\0';
        AMDHV_INFO("kernel version: %s", kernelVersion);
    } else {
        AMDHV_WARN("could not read kern.version (sysctl result %d, len %zu)", kernelVersionResult, kernelVersionLength);
    }

    gSvc = service;
    if (!gTargetLock)
        gTargetLock = IOLockAlloc();
    if (!gLifecycleLock)
        gLifecycleLock = IOLockAlloc();
    if (!gTargetLock || !gLifecycleLock) {
        AMDHV_ERR("hv front end: cannot allocate the target/lifecycle lock, not starting");
        return;
    }
    uint32_t v = 0;
    uint32_t tprArg = 1;
    if (PE_parse_boot_argn("amdhv_tpr_shadow", &tprArg, sizeof(tprArg)))
        __atomic_store_n(&gTprShadow, tprArg ? 1 : 0, __ATOMIC_RELEASE);
    uint32_t apicArg = 0;
    if (PE_parse_boot_argn("amdhv_apic", &apicArg, sizeof(apicArg)))
        gApicAccel = apicArg ? 1 : 0;
    uint32_t fpuCheckArg = 0;
    if (PE_parse_boot_argn("amdhv_fpu_check", &fpuCheckArg, sizeof(fpuCheckArg)))
        gFpuCheck = fpuCheckArg ? 1 : 0;
    if (!PE_parse_boot_argn("amdhv_hv", &v, sizeof(v)) || v == 0)
        return;
    if (!setMode(v))
        return;
    /* kern.hv_support = 1 by default once the traps are registered: QEMU (and other clients) check the sysctl
     * before they try Hypervisor.framework. PE_parse_boot_argn returns false when the argument is absent, so
     * parse first and only test the value: absent means the default (1), amdhv_hv_sysctl=0 means leave it. */
    uint32_t sc = 1;
    PE_parse_boot_argn("amdhv_hv_sysctl", &sc, sizeof(sc));
    if (sc)
        setSysctl(true);
}

/**
 * @brief Stop state.
 */
bool stop()
{
    IOLock *lifecycle = gLifecycleLock;
    if (lifecycle)
        IOLockLock(lifecycle);
    /*
     * A registered provider cannot be safely detached: XNU release operations
     * do not wait for trap/callback dispatch already in flight. In particular,
     * do not clear kern.hv_support or free gTargetLock while XNU may still call
     * this provider. This is a conservative refusal, not proof that IOKit's
     * service/module lifetime is pinned; the caller must not interpret it as
     * making KEXT unload safe.
     */
    if (registered()) {
        if (lifecycle)
            IOLockUnlock(lifecycle);
        AMDHV_WARN("hv front end: stop refused while provider is registered; provider state must remain resident");
        return false;
    }
    setSysctlLocked(false);
    const bool ok = setModeLocked(0);
    if (ok && gTargetLock) {
        IOLockFree(gTargetLock);
        gTargetLock = nullptr;
    }
    if (lifecycle)
        IOLockUnlock(lifecycle);
    return ok;
}

} // namespace hv
} // namespace amdhv
