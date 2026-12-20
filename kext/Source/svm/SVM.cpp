#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/OSAtomic.h>
#include <libkern/OSKextLib.h>
#include <machine/machine_routines.h>

#include "KernelDecls.hpp"
#include "LateCpuPolicy.hpp"
#include "Log.hpp"
#include "SleepPolicy.hpp"
#include "SVM.hpp"
#include "TscOffset.hpp"
#include "X86.hpp"

namespace {

struct CpuProbe {
    uint32_t vendorAmd;
    uint32_t family, model, stepping;
    uint32_t svmSupported;
    uint32_t svmRevision;
    uint32_t numAsids;
    uint32_t features;
    uint32_t svmDisabled;
    uint32_t svmLocked;
    uint32_t eferSvme;
};

struct CpuVerify {
    uint64_t efer;
    uint64_t hsave;
    uint32_t checked;
};

CpuProbe                  gProbe[AMDHV_MAX_CPUS];
CpuVerify                 gVerify[AMDHV_MAX_CPUS];
IOBufferMemoryDescriptor *gHostSave[AMDHV_MAX_CPUS];
uint64_t                  gHostSavePa[AMDHV_MAX_CPUS];
uint8_t                   gSeenCpu[AMDHV_MAX_CPUS];     /* this CPU has been probed (release-published) */
uint8_t                   gOn[AMDHV_MAX_CPUS];          /* SVM is on here (counted in gActive) */
IOLock                   *gRescanLock;
bool                      gEventRegistered;           /* CPU_ACTIVE callback is installed (never unregistered: XNU panics) */
volatile SInt32           gNewCpus;                   /* CPUs a rescan found */
volatile SInt32           gRescanSeen;                /* CPUs a rescan's rendezvous reached */
volatile bool             gWantEnabled;               /* enableAll() succeeded: CPUs that show up later get SVM too */
uint32_t                  gNCpus;                     /* accessed with __atomic_load/store (late CPUs grow it) */
volatile SInt32           gActive;
volatile SInt32           gHealed;    /* times ensureThisCpu() restored EFER.SVME or VM_HSAVE_PA */
volatile SInt32           gSeen;      /* CPUs that ran probeAction */
volatile SInt32           gMaxIndex;  /* highest cpu_number() seen */
volatile bool             gReadMsrs = true;   /* set before the probe rendezvous */
volatile bool             gSuspended;
volatile bool             gStopping;           /* disableAll() rendezvous: no new guest entries */
uint64_t                  gSleepEpoch;          /* bumped on suspend/resume: see SleepPolicy.hpp */
uint64_t                  gTscBeforeSleep;
volatile bool             gWakeTscPending;
uint64_t                  gHostTscLoss;

uint64_t readTsc()
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

void recordWakeTsc()
{
    if (!__atomic_exchange_n(&gWakeTscPending, false, __ATOMIC_ACQ_REL))
        return;
    __atomic_add_fetch(&gHostTscLoss, amdhv::tsc::sleepLoss(gTscBeforeSleep, readTsc()), __ATOMIC_RELEASE);
}

/**
 * @brief Check whether a CPU can run SVM guests.
 *
 * @param p Page or pointer.
 *
 * @return The bool result.
 */
bool cpuUsable(const CpuProbe &p)
{
    return p.vendorAmd && p.svmSupported && !p.svmDisabled;
}

/* Publish gProbe[i] before gSeenCpu[i]; readers test the flag first with acquire. */
bool cpuUsableAt(uint32_t cpu)
{
    return __atomic_load_n(&gSeenCpu[cpu], __ATOMIC_ACQUIRE) && cpuUsable(gProbe[cpu]);
}

/* Serialize late-CPU callbacks, rescan(), enable/disable and sleep transitions. */
struct StateLock {
    bool owned;
    StateLock() : owned(gRescanLock != nullptr)
    {
        if (owned)
            IOLockLock(gRescanLock);
    }
    ~StateLock()
    {
        if (owned)
            IOLockUnlock(gRescanLock);
    }
};

/** gMaxIndex is raised by several CPUs at once, so a plain compare-and-store could lose the highest one. */
void noteIndex(int cpu)
{
    for (;;) {
        SInt32 m = gMaxIndex;
        if (cpu <= m || OSCompareAndSwap((UInt32)m, (UInt32)cpu, (volatile UInt32 *)&gMaxIndex))
            return;
    }
}

/**
 * @brief Probe SVM support on the current CPU.
 *
 * @param cpu CPU index.
 */
void probeThisCpu(int cpu)
{
    CpuProbe &p = gProbe[cpu];
    uint32_t r[4];

    amdhv_cpuid(0, 0, r);
    p.vendorAmd = amdhv_is_amd_vendor(r[1], r[2], r[3]) ? 1u : 0u;
    if (!p.vendorAmd)
        return;

    amdhv_cpuid(1, 0, r);
    p.family   = amdhv_amd_family(r[0]);
    p.model    = amdhv_amd_model(r[0]);
    p.stepping = amdhv_amd_stepping(r[0]);

    amdhv_cpuid(0x80000000u, 0, r);
    uint32_t maxExt = r[0];

    if (maxExt >= 0x80000001u) {
        amdhv_cpuid(0x80000001u, 0, r);
        p.svmSupported = (r[2] >> 2) & 1;
    }

    if (p.svmSupported && maxExt >= 0x8000000Au) {
        amdhv_cpuid(0x8000000Au, 0, r);
        p.svmRevision = r[0] & 0xFF;
        p.numAsids    = r[1];
        p.features    = r[3];
    }

    if (!gReadMsrs)
        return;

    if (p.svmSupported) {
        uint64_t vmcr = amdhv_rdmsr(AMDHV_MSR_VM_CR);
        p.svmDisabled = (vmcr & AMDHV_VM_CR_SVMDIS) ? 1 : 0;
        p.svmLocked   = (vmcr & AMDHV_VM_CR_LOCK) ? 1 : 0;
    }

    p.eferSvme = (amdhv_rdmsr(AMDHV_MSR_EFER) & AMDHV_EFER_SVME) ? 1 : 0;
}

/**
 * @brief Probe one framework API call and report its result.
 */
void probeAction(void *)
{
    int cpu = cpu_number();
    OSIncrementAtomic(&gSeen);
    noteIndex(cpu);
    if (cpu < 0 || cpu >= AMDHV_MAX_CPUS)
        return;
    probeThisCpu(cpu);
    __atomic_store_n(&gSeenCpu[cpu], 1, __ATOMIC_RELEASE);
}

/** A later look at the CPUs: only the ones that were not probed yet. */
void rescanProbeAction(void *)
{
    int cpu = cpu_number();
    OSIncrementAtomic(&gRescanSeen);
    if (cpu < 0 || cpu >= AMDHV_MAX_CPUS ||
        __atomic_load_n(&gSeenCpu[cpu], __ATOMIC_ACQUIRE))
        return;
    noteIndex(cpu);
    OSIncrementAtomic(&gNewCpus);
    probeThisCpu(cpu);
    __atomic_store_n(&gSeenCpu[cpu], 1, __ATOMIC_RELEASE);
}

/**
 * @brief Enable a CPU feature during the rescan.
 */
void enableAction(void *)
{
    int cpu = cpu_number();
    if (cpu < 0 || cpu >= AMDHV_MAX_CPUS)
        return;
    if (gOn[cpu])
        return;               /* counted already (a rescan runs this on every CPU again) */
    if (!cpuUsableAt((uint32_t)cpu) || !gHostSavePa[cpu])
        return;

    /* Read-modify-write: keep every EFER bit the kernel already relies on. APM 15.30.1 makes SVME
     * an MBZ write while VM_CR.SVMDIS is set, so verify the write before counting this CPU as on. */
    uint64_t efer = amdhv_rdmsr(AMDHV_MSR_EFER);
    if (!(efer & AMDHV_EFER_SVME)) {
        amdhv_wrmsr(AMDHV_MSR_EFER, efer | AMDHV_EFER_SVME);
        if (!(amdhv_rdmsr(AMDHV_MSR_EFER) & AMDHV_EFER_SVME)) {
            AMDHV_ERR("cpu %u: EFER.SVME stayed clear (SVMDIS set), not counted as active", cpu);
            return;
        }
    }
    amdhv_wrmsr(AMDHV_MSR_VM_HSAVE_PA, gHostSavePa[cpu]);

    gOn[cpu] = 1;
    __atomic_fetch_add(&gActive, 1, __ATOMIC_ACQ_REL);
}

/**
 * @brief Disable a CPU feature during the rescan.
 */
void disableAction(void *)
{
    int cpu = cpu_number();
    if (cpu < 0 || cpu >= AMDHV_MAX_CPUS)
        return;
    if (!cpuUsableAt((uint32_t)cpu))
        return;

    uint64_t efer = amdhv_rdmsr(AMDHV_MSR_EFER);
    if (efer & AMDHV_EFER_SVME) {
        amdhv_wrmsr(AMDHV_MSR_VM_HSAVE_PA, 0);
        amdhv_wrmsr(AMDHV_MSR_EFER, efer & ~AMDHV_EFER_SVME);
    }
    gOn[cpu] = 0;
}

/**
 * @brief Verify one CPU feature after enablement.
 */
void verifyAction(void *)
{
    int cpu = cpu_number();
    if (cpu < 0 || cpu >= AMDHV_MAX_CPUS)
        return;
    if (!cpuUsableAt((uint32_t)cpu))
        return;

    CpuVerify &v = gVerify[cpu];
    v.efer    = amdhv_rdmsr(AMDHV_MSR_EFER);
    v.hsave   = amdhv_rdmsr(AMDHV_MSR_VM_HSAVE_PA);
    v.checked = 1;
}

/**
 * @brief Allocate the host save state area for a CPU.
 *
 * @param cpu CPU index.
 *
 * @return The bool result.
 */
bool allocHostSave(uint32_t cpu)
{
    /* One 4K page, physically contiguous, 4K aligned, below 2^52.
     * kIOMemoryMapperNone: the page is addressed by physical address (VM_HSAVE_PA), never DMA-mapped.
     * Without it IOBufferMemoryDescriptor asks IOMapper::checkForSystemMapper(), which at boot waits
     * for the system mapper and prints the "waitForSystemMapper" backtrace with this kext in it. */
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone, 4096,
        0x000FFFFFFFFFF000ULL);
    if (!md) {
        AMDHV_ERR("cpu %u: host save area: allocation failed", cpu);
        return false;
    }

    bzero(md->getBytesNoCopy(), 4096);

    IOByteCount len = 0;
    addr64_t pa = md->getPhysicalSegment(0, &len, kIOMemoryMapperNone);
    if (!pa || len < 4096 || (pa & 0xFFF)) {
        AMDHV_ERR("cpu %u: host save area: bad physical segment pa=0x%llx len=%llu", cpu,
                (unsigned long long)pa, (unsigned long long)len);
        md->release();
        return false;
    }

    gHostSave[cpu]   = md;
    gHostSavePa[cpu] = pa;
    AMDHV_DBG("cpu %u: host save area at pa 0x%llx", cpu, (unsigned long long)pa);
    return true;
}

/**
 * @brief Release Host Save.
 */
void freeHostSave()
{
    for (uint32_t i = 0; i < AMDHV_MAX_CPUS; i++) {
        if (gHostSave[i]) {
            gHostSave[i]->release();
            gHostSave[i] = nullptr;
        }
        gHostSavePa[i] = 0;
    }
}

/**
 * @brief Count the CPUs that can run SVM guests.
 *
 * @return The uint32_t result.
 */
uint32_t usableCount()
{
    uint32_t n = 0;
    const uint32_t cpus = __atomic_load_n(&gNCpus, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < cpus; i++) {
        if (cpuUsableAt(i))
            n++;
    }
    return n;
}

/* XNU has no safe way to unregister a CPU_ACTIVE callback, so keep the kext's code loaded
 * for the rest of the boot. OSKextRetainKextWithLoadTag() prevents explicit and automatic unload. */
bool retainKextForCallback()
{
    const OSKextLoadTag tag = OSKextGetCurrentLoadTag();   /* libkmod reads our kmod_info.id */
    if (tag == kOSKextInvalidLoadTag)
        return false;
    return OSKextRetainKextWithLoadTag(tag) == kOSReturnSuccess;
}

struct LateCpuResult {
    uint8_t  newlyProbed;
    uint8_t  usable;
    uint8_t  enabled;
    uint8_t  repaired;
    uint8_t  failed;
};

/* Publish gProbe[cpu] before gSeenCpu[cpu]; readers test the flag first with acquire. */
void publishProbedCpu(int cpu)
{
    __atomic_store_n(&gSeenCpu[cpu], 1, __ATOMIC_RELEASE);
    noteIndex(cpu);
    const uint32_t need = (uint32_t)cpu + 1;
    uint32_t have = __atomic_load_n(&gNCpus, __ATOMIC_ACQUIRE);
    while (need > have &&
           !__atomic_compare_exchange_n(&gNCpus, &have, need, false,
                                        __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
        ;
}

/* Runs on the newly-online CPU (IPI context, interrupts off): no allocation or logging here. */
void lateCpuSetupAction(void *arg)
{
    LateCpuResult *r = static_cast<LateCpuResult *>(arg);
    int cpu = cpu_number();
    if (cpu < 0 || cpu >= AMDHV_MAX_CPUS) {
        r->failed = 1;
        return;
    }

    const bool newlyProbed = !__atomic_load_n(&gSeenCpu[cpu], __ATOMIC_ACQUIRE);
    if (newlyProbed)
        probeThisCpu(cpu);

    const bool usable = cpuUsable(gProbe[cpu]);
    r->newlyProbed = newlyProbed ? 1 : 0;
    r->usable = usable ? 1 : 0;

    if (usable &&
        amdhv::svm::lateCpuShouldEnable(__atomic_load_n(&gWantEnabled, __ATOMIC_ACQUIRE),
                                        __atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE),
                                        __atomic_load_n(&gStopping, __ATOMIC_ACQUIRE))) {
        const uint64_t hsavePa = gHostSavePa[cpu];
        if (!hsavePa) {
            r->failed = 1;
        } else {
            uint64_t efer = amdhv_rdmsr(AMDHV_MSR_EFER);
            bool restoredEfer = false;
            if (!(efer & AMDHV_EFER_SVME)) {
                amdhv_wrmsr(AMDHV_MSR_EFER, efer | AMDHV_EFER_SVME);
                if (!(amdhv_rdmsr(AMDHV_MSR_EFER) & AMDHV_EFER_SVME))
                    r->failed = 1;
                else
                    restoredEfer = true;
            }
            if (!r->failed) {
                if (amdhv_rdmsr(AMDHV_MSR_VM_HSAVE_PA) != hsavePa)
                    amdhv_wrmsr(AMDHV_MSR_VM_HSAVE_PA, hsavePa);

                if (!gOn[cpu]) {
                    gOn[cpu] = 1;
                    __atomic_fetch_add(&gActive, 1, __ATOMIC_ACQ_REL);
                    r->enabled = 1;
                } else if (restoredEfer) {
                    r->repaired = 1;
                }
            }
        }
    }

    /* A vCPU thread can already run on this CPU before processor_startup() reaches the
     * CPU_ACTIVE broadcast. Do not expose the CPU as usable before its enable attempt has
     * finished, or VmCreate can see usable=active+1 and refuse the VM. */
    if (newlyProbed)
        publishProbedCpu(cpu);
}

/* CPU_ACTIVE fires on the CPU that started a late CPU, after that CPU is online. */
bool lateCpuEventCallback(void *, enum cpu_event event, unsigned int cpu)
{
    if (!amdhv::svm::lateCpuEventIsTarget(event == CPU_ACTIVE, cpu, AMDHV_MAX_CPUS))
        return true;

    /* XNU requires cpu_event callbacks to stay registered (unregister panics), so this
     * callback is installed once and must treat a torn-down SVM state as no-op. */
    StateLock lock;
    if (!lock.owned)
        return true;

    /* Allocate before the IPI: a resume rendezvous can only enable a CPU that has a host save
     * page, and allocation may block (CPU_ACTIVE allows it). Keep the page while suspended. */
    const bool want     = __atomic_load_n(&gWantEnabled, __ATOMIC_ACQUIRE);
    const bool stopping = __atomic_load_n(&gStopping, __ATOMIC_ACQUIRE);
    if (amdhv::svm::lateCpuShouldAllocate(want, stopping, gHostSavePa[cpu] != 0) &&
        !allocHostSave(cpu))
        AMDHV_WARN("cpu %u: came online, host save allocation failed", cpu);

    LateCpuResult res = {};
    if ((unsigned)cpu_number() == cpu) {
        lateCpuSetupAction(&res);
    } else if (!mp_cpus_call(1ull << cpu, 0 /* SYNC */, lateCpuSetupAction, &res)) {
        AMDHV_WARN("cpu %u came online but the setup IPI was not delivered", cpu);
        return true;
    }

    if (res.failed)
        AMDHV_WARN("cpu %u: late online setup failed", cpu);
    if (res.newlyProbed)
        AMDHV_INFO("cpu %u came online: probed (usable=%u)", cpu, (unsigned)res.usable);
    if (res.enabled || res.repaired)
        AMDHV_INFO("cpu %u: SVM %s automatically (%d/%u active)", cpu,
                   res.enabled ? "enabled" : "repaired",
                   (int)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE), usableCount());
    return true;
}

} // namespace

namespace amdhv {
namespace svm {

/**
 * @brief Probe the supported framework APIs.
 *
 * @param out Output array of four registers.
 * @param readMsrs Whether to read MSRs.
 */
void probe(AMDHVInfo *out, bool readMsrs)
{
    if (!gRescanLock)
        gRescanLock = IOLockAlloc();
    StateLock lock;
    bzero(gProbe, sizeof(gProbe));
    bzero(gSeenCpu, sizeof(gSeenCpu));
    gReadMsrs = readMsrs;

    /* Register before the probe rendezvous, under the state lock: a CPU_ACTIVE from a CPU that
     * starts during the probe then either finds it in the rendezvous or runs after we release
     * the lock. Retain the kext first so the callback cannot outlive its code: XNU has no safe
     * unregister path (cpu_event_unregister_callback() panics). */
    if (!gEventRegistered) {
        if (retainKextForCallback()) {
            cpu_event_register_callback(lateCpuEventCallback, nullptr);
            gEventRegistered = true;
        } else {
            AMDHV_WARN("CPU_ACTIVE callback not registered: could not retain the kext against unload");
        }
    }

    /*
     * The CPU count is not exported to kexts (ml_get_max_cpus does not exist on Sequoia), so count
     * the CPUs that take part in the rendezvous. Indices are contiguous from 0.
     */
    gSeen     = 0;
    gMaxIndex = 0;
    mp_rendezvous_no_intrs(probeAction, nullptr);
    AMDHV_STAT_INC(probeRuns);

    gNCpus = (uint32_t)gMaxIndex + 1;
    if ((uint32_t)gSeen != gNCpus)
        AMDHV_WARN("rendezvous ran on %d CPUs but the highest cpu_number is %d", (int)gSeen, (int)gMaxIndex);
    if (gNCpus > AMDHV_MAX_CPUS) {
        AMDHV_WARN("machine reports %u CPUs, only the first %u are handled", gNCpus, AMDHV_MAX_CPUS);
        gNCpus = AMDHV_MAX_CPUS;
    }
    __atomic_store_n(&gNCpus, gNCpus, __ATOMIC_RELEASE);
    AMDHV_INFO("probe: %u CPUs online now; later CPUs are enabled automatically", gNCpus);

    bzero(out, sizeof(*out));
    out->abiVersion = AMDHV_ABI_VERSION;
    out->nCpus      = __atomic_load_n(&gNCpus, __ATOMIC_ACQUIRE);

    /* CPU 0 is the reference; the per-CPU usable count catches asymmetric setups. */
    const CpuProbe &p = gProbe[0];
    out->vendorIsAmd       = p.vendorAmd;
    out->cpuFamily         = p.family;
    out->cpuModel          = p.model;
    out->cpuStepping       = p.stepping;
    out->svmSupported      = p.svmSupported;
    out->svmDisabledByBios = p.svmDisabled;
    out->svmLocked         = p.svmLocked;
    out->svmRevision       = p.svmRevision;
    out->numAsids          = p.numAsids;
    out->svmFeatures       = p.features;
    out->nCpusSvmUsable    = usableCount();
    out->nCpusSvmActive    = (uint32_t)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE);

    const uint32_t cpus = __atomic_load_n(&gNCpus, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < cpus; i++) {
        const CpuProbe &c = gProbe[i];
        AMDHV_DBG("cpu %u: amd=%u fam=0x%x model=0x%x svm=%u dis=%u lock=%u rev=%u asids=%u "
                "feat=0x%x efer.svme=%u",
                i, c.vendorAmd, c.family, c.model, c.svmSupported, c.svmDisabled, c.svmLocked,
                c.svmRevision, c.numAsids, c.features, c.eferSvme);
    }
}

/**
 * @brief Enable SVM on all usable CPUs.
 *
 * @return The uint32_t result.
 */
uint32_t enableAll()
{
    AMDHV_STAT_INC(enableCalls);
    StateLock lock;

    const uint32_t before = (uint32_t)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE);
    if (before && before == usableCount())
        return before;                 /* fully enabled, nothing to retry */

    const uint32_t cpus = __atomic_load_n(&gNCpus, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < cpus; i++) {
        if (cpuUsableAt(i) && !allocHostSave(i)) {
            AMDHV_ERR("enableAll: giving up, SVM stays off");
            AMDHV_STAT_INC(enableFailures);
            freeHostSave();
            return 0;
        }
    }

    /* If the next step panics, this is the last line you will see. */
    AMDHV_SYNC("enabling SVM on %u CPUs now (writing EFER and VM_HSAVE_PA)", usableCount());

    mp_rendezvous_no_intrs(enableAction, nullptr);

    uint32_t active = (uint32_t)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE);
    AMDHV_STAT_ADD(enableCpusOk, active - before);   /* CPUs added by this call, not a recount */
    if (active != usableCount()) {
        AMDHV_ERR("enableAll: only %u of %u CPUs took the enable path", active, usableCount());
        AMDHV_STAT_INC(enableFailures);
    } else {
        AMDHV_INFO("SVM enabled on %u CPUs", active);
    }
    __atomic_store_n(&gWantEnabled, active > 0, __ATOMIC_RELEASE);
    return active;
}

/**
 * @brief Take all CPUs out of SVM mode.
 */
void disableAll()
{
    AMDHV_STAT_INC(disableCalls);
    StateLock lock;

    /* Close the door before the rendezvous: a vCPU that passes activeOnAllUsable() here could
     * otherwise re-enable SVME in ensureThisCpu() after disableAction ran, then take #VMEXIT
     * into a host save page that freeHostSave() is about to release. */
    __atomic_store_n(&gStopping, true, __ATOMIC_SEQ_CST);

    if (__atomic_load_n(&gActive, __ATOMIC_ACQUIRE)) {
        AMDHV_SYNC("disabling SVM on all CPUs");
        mp_rendezvous_no_intrs(disableAction, nullptr);
        __atomic_store_n(&gActive, 0, __ATOMIC_RELEASE);
    }
    bzero(gOn, sizeof(gOn));
    __atomic_store_n(&gWantEnabled, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gSuspended, false, __ATOMIC_RELEASE);
    freeHostSave();
    __atomic_store_n(&gStopping, false, __ATOMIC_RELEASE);
}

/**
 * @brief Record Suspend.
 */
void noteSuspend()
{
    /* Probe-only and stopped kexts have nothing to tear down. Without this guard a suspend would
     * set the flag and resume() would enable SVM on a machine that never asked for it. */
    if (!__atomic_load_n(&gWantEnabled, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&gActive, __ATOMIC_ACQUIRE) == 0)
        return;
    amdhv::svm::beginSuspend(gSuspended, gSleepEpoch);
    gTscBeforeSleep = readTsc();
    __atomic_store_n(&gWakeTscPending, true, __ATOMIC_RELEASE);
}

/**
 * @brief Record Resume.
 */
void noteResume()
{
    recordWakeTsc();
    amdhv::svm::noteWake(gSleepEpoch);
}

uint64_t hostTscLoss()
{
    return __atomic_load_n(&gHostTscLoss, __ATOMIC_ACQUIRE);
}

/**
 * @brief Return the current sleep epoch.
 *
 * @return The uint64_t result.
 */
uint64_t sleepEpoch()
{
    return __atomic_load_n(&gSleepEpoch, __ATOMIC_ACQUIRE);
}

/**
 * @brief Notify the SVM layer that the system is suspending.
 */
void suspend()
{
    /* Before the rendezvous, not after: see SleepPolicy.hpp. A vCPU that is about to call
     * ensureThisCpu() must see the suspend and leave EFER.SVME alone. */
    noteSuspend();
    StateLock lock;

    if (!__atomic_load_n(&gActive, __ATOMIC_ACQUIRE))
        return;

    AMDHV_SYNC("sleep: turning SVM off, host save areas are kept");
    mp_rendezvous_no_intrs(disableAction, nullptr);
    __atomic_store_n(&gActive, 0, __ATOMIC_RELEASE);
    bzero(gOn, sizeof(gOn));
}

/**
 * @brief Re-enable SVM after a sleep that took it down, and end the suspended state.
 *
 * Shared by resume() and cancelSuspend(): the sleep may have been cancelled after
 * suspend() already turned SVM off, in which case nothing powered the CPUs down and
 * the teardown has to be undone exactly the same way.
 *
 * @param why Log prefix ("wake" or "sleep cancelled").
 *
 * @return The uint32_t result: the number of CPUs active afterwards.
 */
static uint32_t reenableAfterSuspend(const char *why)
{
    recordWakeTsc();
    StateLock lock;
    if (!__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE))
        return 0;
    if (!__atomic_load_n(&gWantEnabled, __ATOMIC_ACQUIRE)) {
        /* Defensive: a suspended flag with SVM never enabled (or already stopped) must not turn
         * SVM on at wake. */
        amdhv::svm::endResume(gSuspended, gSleepEpoch);
        return 0;
    }

    AMDHV_SYNC("%s: turning SVM back on", why);
    __atomic_store_n(&gActive, 0, __ATOMIC_RELEASE);
    bzero(gOn, sizeof(gOn));
    mp_rendezvous_no_intrs(enableAction, nullptr);

    uint32_t active = (uint32_t)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE);
    /* Clear "suspended" even when the re-enable was partial: rescan() can finish it, and
     * activeOnAllUsable() still refuses to run a guest until every usable CPU is back. */
    amdhv::svm::endResume(gSuspended, gSleepEpoch);

    if (active != usableCount())
        AMDHV_ERR("%s: only %u of %u CPUs re-enabled", why, active, usableCount());
    else
        AMDHV_INFO("%s: SVM re-enabled on %u CPUs", why, active);
    return active;
}

/**
 * @brief Notify the SVM layer that the system has resumed.
 *
 * @return The uint32_t result.
 */
uint32_t resume()
{
    return reenableAfterSuspend("wake");
}

/**
 * @brief The sleep was cancelled after suspend(): undo the teardown and let vCPUs run again.
 *
 * @return The uint32_t result.
 */
uint32_t cancelSuspend()
{
    return reenableAfterSuspend("sleep cancelled");
}

bool isSuspended()
{
    return __atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE);
}

/**
 * @brief Verify SVM state on every usable CPU.
 *
 * @param ok Success flag.
 * @param total Total byte count.
 *
 * @return The bool result.
 */
bool verifyAll(uint32_t *ok, uint32_t *total)
{
    *ok = 0;
    *total = 0;
    StateLock lock;
    if (!__atomic_load_n(&gActive, __ATOMIC_ACQUIRE)) {
        AMDHV_WARN("selftest: SVM is not active, nothing to verify");
        return false;
    }

    bzero(gVerify, sizeof(gVerify));
    mp_rendezvous_no_intrs(verifyAction, nullptr);

    const uint32_t cpus = __atomic_load_n(&gNCpus, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < cpus; i++) {
        const CpuVerify &v = gVerify[i];
        if (!v.checked)
            continue;
        (*total)++;

        bool svme  = (v.efer & AMDHV_EFER_SVME) != 0;
        bool hsave = v.hsave == gHostSavePa[i];
        if (svme && hsave) {
            (*ok)++;
            AMDHV_DBG("selftest cpu %u: ok (efer=0x%llx hsave=0x%llx)", i,
                    (unsigned long long)v.efer, (unsigned long long)v.hsave);
        } else {
            AMDHV_ERR("selftest cpu %u: MISMATCH efer=0x%llx (svme=%d) hsave=0x%llx expected 0x%llx",
                    i, (unsigned long long)v.efer, svme, (unsigned long long)v.hsave,
                    (unsigned long long)gHostSavePa[i]);
        }
    }

    AMDHV_STAT_INC(selftestRuns);
    AMDHV_STAT_ADD(selftestCpusOk, *ok);
    AMDHV_INFO("selftest: %u of %u CPUs ok", *ok, *total);
    return true;
}

/**
 * @brief Count the CPUs with SVM active.
 *
 * @return The uint32_t result.
 */
uint32_t activeCpuCount()
{
    return (uint32_t)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE);
}

/**
 * @brief Check whether SVM is active on every usable CPU.
 *
 * @return The bool result.
 */
bool activeOnAllUsable()
{
    return canEnterGuest(__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE) ||
                         __atomic_load_n(&gStopping, __ATOMIC_ACQUIRE), (uint32_t)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE), usableCount());
}

/**
 * @brief Make sure SVM is enabled on the current CPU.
 *
 * @return The int result.
 */
int ensureThisCpu()
{
    /* A suspend may be in progress on another CPU. Do not repair EFER.SVME/VM_HSAVE_PA now: the
     * suspend rendezvous is about to clear them (or already did), and the caller must not VMRUN. */
    if (__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE) || __atomic_load_n(&gStopping, __ATOMIC_ACQUIRE))
        return -3;

    int cpu = cpu_number();
    if (cpu < 0 || cpu >= AMDHV_MAX_CPUS)
        return -1;
    if (!__atomic_load_n(&gSeenCpu[cpu], __ATOMIC_ACQUIRE))
        return -2;
    if (!cpuUsableAt((uint32_t)cpu) || !gHostSavePa[cpu])
        return -1;
    uint64_t efer = amdhv_rdmsr(AMDHV_MSR_EFER);
    uint64_t hsave = amdhv_rdmsr(AMDHV_MSR_VM_HSAVE_PA);
    if ((efer & AMDHV_EFER_SVME) && hsave == gHostSavePa[cpu])
        return 0;
    if (!(efer & AMDHV_EFER_SVME)) {
        amdhv_wrmsr(AMDHV_MSR_EFER, efer | AMDHV_EFER_SVME);
        /* APM 15.30.1: with SVMDIS set the SVME write is silently ignored. Never let VMRUN reach
         * CLGI with SVME clear -- that is #UD in kernel mode. */
        if (!(amdhv_rdmsr(AMDHV_MSR_EFER) & AMDHV_EFER_SVME))
            return -4;
    }
    if (hsave != gHostSavePa[cpu])
        amdhv_wrmsr(AMDHV_MSR_VM_HSAVE_PA, gHostSavePa[cpu]);
    /* enableAll/rescan count a CPU in gOn/gActive only when enableAction ran; if EFER/HSAVE drifted later we repaired
     * them here but the counters stayed behind, so activeOnAllUsable() and the stats would lie. Keep them in sync. */
    if (!gOn[cpu]) {
        gOn[cpu] = 1;
        __atomic_fetch_add(&gActive, 1, __ATOMIC_ACQ_REL);
    }
    OSIncrementAtomic(&gHealed);
    return 1;
}

/**
 * @brief Count the CPUs that were re-enabled after sleep.
 *
 * @return The uint32_t result.
 */
uint32_t healedCount()
{
    return (uint32_t)gHealed;
}

/**
 * @brief Return the number of logical CPUs.
 *
 * @return The uint32_t result.
 */
uint32_t cpuCount()
{
    return __atomic_load_n(&gNCpus, __ATOMIC_ACQUIRE);
}

/**
 * @brief Count the CPUs that support SVM.
 *
 * @return The uint32_t result.
 */
uint32_t usableCpuCount()
{
    return usableCount();
}

void snapshotCounts(uint32_t *cpus, uint32_t *usable, uint32_t *active)
{
    StateLock lock;
    *cpus   = cpuCount();
    *usable = usableCount();
    *active = activeCpuCount();
}

/**
 * @brief Rescan CPU SVM capabilities and refresh per-CPU state.
 *
 * @return The uint32_t result.
 */
uint32_t rescan()
{
    if (!gRescanLock)
        return 0;

    uint32_t enabled = 0;
    IOLockLock(gRescanLock);

    gNewCpus = 0;
    gRescanSeen = 0;
    mp_rendezvous_no_intrs(rescanProbeAction, nullptr);
    /* Logged the first time even when nothing is new: it tells whether the rendezvous reaches the late CPUs at all. */
    static bool sLoggedOnce;
    if (gNewCpus || !sLoggedOnce) {
        sLoggedOnce = true;
        AMDHV_INFO("rescan: the rendezvous reached %d CPUs (highest index %d), %d of them new", (int)gRescanSeen, (int)gMaxIndex, (int)gNewCpus);
    }
    if (gNewCpus) {
        uint32_t n = (uint32_t)gMaxIndex + 1;
        if (n > AMDHV_MAX_CPUS)
            n = AMDHV_MAX_CPUS;
        uint32_t have = __atomic_load_n(&gNCpus, __ATOMIC_ACQUIRE);
        while (n > have &&
               !__atomic_compare_exchange_n(&gNCpus, &have, n, false,
                                            __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
            ;
        AMDHV_INFO("rescan: %d CPUs came online after the start, %u known now, %u can use SVM",
                 (int)gNewCpus, __atomic_load_n(&gNCpus, __ATOMIC_ACQUIRE), usableCount());
    }

    if (__atomic_load_n(&gWantEnabled, __ATOMIC_ACQUIRE)) {
        bool need = false;
        const uint32_t cpus = __atomic_load_n(&gNCpus, __ATOMIC_ACQUIRE);
        for (uint32_t i = 0; i < cpus; i++) {
            if (!cpuUsableAt(i) || gOn[i])
                continue;
            /* Allocate even while suspended: wake's enableAction() skips CPUs without a save
             * page, and the allocation itself is safe with the host asleep. */
            if (!gHostSavePa[i] && !allocHostSave(i))
                continue;
            if (!__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE))
                need = true;
        }
        if (need) {
            int before = (int)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE);
            AMDHV_SYNC("rescan: enabling SVM on the CPUs that came up late");
            mp_rendezvous_no_intrs(enableAction, nullptr);
            enabled = (uint32_t)((int)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE) - before);
            AMDHV_INFO("rescan: SVM now on %d of %u CPUs", (int)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE), usableCount());
        }
    }

    IOLockUnlock(gRescanLock);
    return enabled;
}

} // namespace svm
} // namespace amdhv
