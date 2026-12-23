#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>

#include "KernelDecls.hpp"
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
    uint32_t guestPhysBits;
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
uint8_t                   gSeenCpu[AMDHV_MAX_CPUS];     /* this CPU has been probed */
uint8_t                   gOnlineCpu[AMDHV_MAX_CPUS];   /* present in the most recent CPU rendezvous */
volatile bool             gOnlineCpuRefreshing;         /* gate VMRUN while that set is rebuilt */
uint8_t                   gOn[AMDHV_MAX_CPUS];          /* SVM is on here (counted in gActive) */
IOLock                   *gRescanLock;
IOLock                   *gSuspendWaitLock;      /* event wait for vCPUs parked across host sleep */
volatile SInt32           gNewCpus;                   /* CPUs a rescan found */
volatile SInt32           gRescanSeen;                /* CPUs a rescan's rendezvous reached */
volatile bool             gWantEnabled;               /* enableAll() succeeded: CPUs that show up later get SVM too; atomic, read outside the lock */
bool                      gCapabilitiesReady;
uint32_t                  gCommonSvmFeatures;
uint32_t                  gMinimumAsids;
uint32_t                  gMinimumGuestPhysBits;
uint32_t                  gNCpus;
volatile SInt32           gActive;
volatile SInt32           gHealed;    /* times ensureThisCpu() restored EFER.SVME or VM_HSAVE_PA */
volatile SInt32           gSeen;      /* CPUs that ran probeAction */
volatile SInt32           gMaxIndex;  /* highest cpu_number() seen */
volatile bool             gReadMsrs = true;   /* set before the probe rendezvous */
volatile bool             gSuspended;
volatile bool             gStopping;           /* disableAll() rendezvous: no new guest entries */
char                      gResumeEnableToken;  /* explicit enableAction() permission during resume */
uint64_t                  gSleepEpoch;          /* bumped on suspend/resume: see SleepPolicy.hpp */
uint64_t                  gTscBeforeSleep;
volatile bool             gWakeTscPending;
uint64_t                  gHostTscLoss;
uint64_t                  gTscAfterWake;         /* last value read when a wake was recorded */
uint64_t                  gLastWakeLoss;          /* TSC ticks that wake repaired (0 when the TSC kept counting) */
uint64_t                  gWallNsBefore;          /* calendar time at the suspend notification */
uint64_t                  gAbsBefore;             /* mach_absolute_time paired with it */
bool                      gWallCaptured;
bool                      gTscWallClock;          /* amdhv_tsc_wall: the guest TSC also includes the sleep */
uint64_t                  gLastSleepDuration;     /* ticks of host sleep added in the last cycle */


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
    /*
     * On this platform the TSC restarts from a small value at S3 wake (measured: the TSC
     * origin matches the last wake while mach_absolute_time keeps the full uptime). The
     * pre-sleep value is therefore the amount to add back, so the guest TSC and the
     * framework's clock stay continuous instead of stepping backwards. A TSC that kept
     * counting gives a zero loss and changes nothing.
     */
    const uint64_t before = gTscBeforeSleep;
    const uint64_t after = readTsc();
    const uint64_t loss = amdhv::tsc::sleepLoss(before, after);
    gTscAfterWake = after;
    gLastWakeLoss = loss;
    const uint64_t totalLoss = __atomic_add_fetch(&gHostTscLoss, loss, __ATOMIC_RELEASE);
    AMDHV_INFO("S3 TSC wake: before=%llu after=%llu loss=%llu totalLoss=%llu epoch=%llu abs=%llu",
               (unsigned long long)before, (unsigned long long)after,
               (unsigned long long)loss,
               (unsigned long long)totalLoss,
               (unsigned long long)__atomic_load_n(&gSleepEpoch, __ATOMIC_ACQUIRE),
               (unsigned long long)absNow);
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
    if (!p.vendorAmd || !p.svmSupported || p.svmDisabled)
        return false;
    /*
     * Once the initial VM capability contract has been published, a CPU that
     * appears later may join only if it can safely execute every feature and
     * address width already exposed to VMs. Otherwise it stays out of the SVM
     * execution set; changing the contract underneath existing VMs is unsafe.
     */
    if (!gCapabilitiesReady)
        return true;
    return (p.features & gCommonSvmFeatures) == gCommonSvmFeatures &&
           p.numAsids >= gMinimumAsids &&
           p.guestPhysBits >= gMinimumGuestPhysBits;
}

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

    if (maxExt >= 0x80000008u) {
        amdhv_cpuid(0x80000008u, 0, r);
        const uint32_t physBits = r[0] & 0xFFu;
        const uint32_t guestBits = (r[0] >> 16) & 0xFFu;
        p.guestPhysBits = guestBits ? guestBits : physBits;
        if (p.guestPhysBits < 12 || p.guestPhysBits >= 64)
            p.guestPhysBits = 0;
    }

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
    __atomic_store_n(&gOnlineCpu[cpu], 1, __ATOMIC_RELEASE);
    gSeenCpu[cpu] = 1;
    probeThisCpu(cpu);
}

/** A later look at the CPUs: only the ones that were not probed yet. */
void rescanProbeAction(void *)
{
    int cpu = cpu_number();
    OSIncrementAtomic(&gRescanSeen);
    if (cpu < 0 || cpu >= AMDHV_MAX_CPUS)
        return;
    __atomic_store_n(&gOnlineCpu[cpu], 1, __ATOMIC_RELEASE);
    if (gSeenCpu[cpu])
        return;
    noteIndex(cpu);
    OSIncrementAtomic(&gNewCpus);
    gSeenCpu[cpu] = 1;
    probeThisCpu(cpu);
}

/**
 * @brief Enable a CPU feature during the rescan.
 */
void enableAction(void *arg)
{
    /*
     * A rescan can overlap the sleep/stop transition at the lifecycle level. Check the
     * state on the target CPU immediately before touching EFER/VM_HSAVE_PA:
     *   - normal enableAll()/rescan() must not undo suspend() or disableAll();
     *   - resume/cancelSuspend() explicitly pass a non-null argument because SVM
     *     must be re-enabled while gSuspended is still set.
     *
     * The rendezvous which tears SVM down runs on every CPU after publishing the
     * state flag, so a callback which started before that publication is followed
     * by the teardown callback; callbacks which run afterwards are rejected here.
     */
    const bool resumePath = arg != nullptr;
    if (__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE) ||
        (!resumePath && __atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE)))
        return;

    int cpu = cpu_number();
    if (cpu < 0 || cpu >= AMDHV_MAX_CPUS)
        return;
    __atomic_store_n(&gOnlineCpu[cpu], 1, __ATOMIC_RELEASE);
    if (gOn[cpu])
        return;               /* counted already (a rescan runs this on every CPU again) */
    if (!cpuUsable(gProbe[cpu]) || !gHostSavePa[cpu])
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
    if (amdhv_rdmsr(AMDHV_MSR_VM_HSAVE_PA) != gHostSavePa[cpu]) {
        AMDHV_ERR("cpu %u: VM_HSAVE_PA readback mismatch; not counted as active", cpu);
        return;
    }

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
    if (!cpuUsable(gProbe[cpu]))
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
    if (!cpuUsable(gProbe[cpu]))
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
    for (uint32_t i = 0; i < gNCpus; i++) {
        if (cpuUsable(gProbe[i]))
            n++;
    }
    return n;
}

/* mp_rendezvous_no_intrs() visits CPUs online at that instant, not every CPU ever
 * discovered. Keep the execution gate scoped to that live set; gNCpus/gProbe retain
 * the capability inventory so a CPU that comes online later can still be enabled. */
void clearOnlineCpu()
{
    for (uint32_t i = 0; i < AMDHV_MAX_CPUS; i++)
        __atomic_store_n(&gOnlineCpu[i], 0, __ATOMIC_RELEASE);
}

uint32_t onlineUsableCount()
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < gNCpus; i++) {
        if (__atomic_load_n(&gOnlineCpu[i], __ATOMIC_ACQUIRE) && cpuUsable(gProbe[i]))
            n++;
    }
    return n;
}

uint32_t onlineActiveCount()
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < gNCpus; i++) {
        if (__atomic_load_n(&gOnlineCpu[i], __ATOMIC_ACQUIRE) && gOn[i] && cpuUsable(gProbe[i]))
            n++;
    }
    return n;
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
    if (!gSuspendWaitLock)
        gSuspendWaitLock = IOLockAlloc();
    gCapabilitiesReady = false;
    gCommonSvmFeatures = 0;
    gMinimumAsids = 0;
    gMinimumGuestPhysBits = 0;
    bzero(gProbe, sizeof(gProbe));
    bzero(gSeenCpu, sizeof(gSeenCpu));
    clearOnlineCpu();
    gReadMsrs = readMsrs;

    /* Experimental wall-clock timeline for the TSC repair across S3: see applyWallSleep(). */
    uint32_t tscWall = 0;
    gTscWallClock = PE_parse_boot_argn("amdhv_tsc_wall", &tscWall, sizeof(tscWall)) && tscWall != 0;

    /*
     * The CPU count is not exported to kexts (ml_get_max_cpus does not exist on Sequoia), so count
     * the CPUs that take part in the rendezvous. Indices are contiguous from 0.
     */
    gSeen     = 0;
    gMaxIndex = 0;
    __atomic_store_n(&gOnlineCpuRefreshing, true, __ATOMIC_RELEASE);
    mp_rendezvous_no_intrs(probeAction, nullptr);
    AMDHV_STAT_INC(probeRuns);

    gNCpus = (uint32_t)gMaxIndex + 1;
    if ((uint32_t)gSeen != gNCpus)
        AMDHV_WARN("rendezvous ran on %d CPUs but the highest cpu_number is %d", (int)gSeen, (int)gMaxIndex);
    if (gNCpus > AMDHV_MAX_CPUS) {
        AMDHV_WARN("machine reports %u CPUs, only the first %u are handled", gNCpus, AMDHV_MAX_CPUS);
        gNCpus = AMDHV_MAX_CPUS;
    }
    AMDHV_INFO("probe: %u CPUs online now; more may come up later, rescan() picks them up", gNCpus);

    bzero(out, sizeof(*out));
    out->abiVersion = AMDHV_ABI_VERSION;
    out->nCpus      = gNCpus;

    /*
     * VM creation and VMRUN may execute on any CPU in the usable set. CPU 0 is
     * therefore not a safe source for SVM capabilities on systems where the
     * online CPUs do not expose an identical CPUID feature set. Advertise only
     * capabilities common to every CPU that can run SVM, and the smallest ASID
     * namespace available on that set.
     *
     * Keep the first usable CPU as the descriptive CPU identity. If no CPU is
     * usable, retain CPU 0's diagnostic fields so GetInfo still explains why.
     */
    const CpuProbe *reference = &gProbe[0];
    uint32_t commonFeatures = 0xFFFFFFFFu;
    uint32_t minAsids = 0xFFFFFFFFu;
    uint32_t minGuestPhysBits = 0xFFFFFFFFu;
    uint32_t usable = 0;
    for (uint32_t i = 0; i < gNCpus; i++) {
        const CpuProbe &c = gProbe[i];
        if (!cpuUsable(c))
            continue;
        if (!usable)
            reference = &c;
        commonFeatures &= c.features;
        if (c.numAsids < minAsids)
            minAsids = c.numAsids;
        if (!c.guestPhysBits)
            minGuestPhysBits = 0;
        else if (minGuestPhysBits && c.guestPhysBits < minGuestPhysBits)
            minGuestPhysBits = c.guestPhysBits;
        usable++;
    }

    gCommonSvmFeatures = usable ? commonFeatures : 0;
    gMinimumAsids = usable ? minAsids : 0;
    gMinimumGuestPhysBits = usable ? minGuestPhysBits : 0;
    gCapabilitiesReady = true;
    __atomic_store_n(&gOnlineCpuRefreshing, false, __ATOMIC_RELEASE);

    const CpuProbe &p = *reference;
    out->vendorIsAmd       = p.vendorAmd;
    out->cpuFamily         = p.family;
    out->cpuModel          = p.model;
    out->cpuStepping       = p.stepping;
    out->svmSupported      = p.svmSupported;
    out->svmDisabledByBios = p.svmDisabled;
    out->svmLocked         = p.svmLocked;
    out->svmRevision       = p.svmRevision;
    out->numAsids          = usable ? minAsids : p.numAsids;
    out->svmFeatures       = usable ? commonFeatures : p.features;
    out->nCpusSvmUsable    = usableCount();
    out->nCpusSvmActive    = (uint32_t)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE);
    AMDHV_INFO("SVM capability intersection: %u usable CPUs, common features=0x%x, minimum ASIDs=%u",
               usable, out->svmFeatures, out->numAsids);

    for (uint32_t i = 0; i < gNCpus; i++) {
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
    if (!gRescanLock)
        return 0;
    IOLockLock(gRescanLock);
    if (__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gRescanLock);
        return (uint32_t)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE);
    }

    const uint32_t before = (uint32_t)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE);
    if (onlineUsableCount() && onlineActiveCount() == onlineUsableCount()) {
        IOLockUnlock(gRescanLock);
        return onlineActiveCount();    /* fully enabled on the live CPU set */
    }

    for (uint32_t i = 0; i < gNCpus; i++) {
        if (cpuUsable(gProbe[i]) && !allocHostSave(i)) {
            AMDHV_ERR("enableAll: giving up, SVM stays off");
            AMDHV_STAT_INC(enableFailures);
            freeHostSave();
            IOLockUnlock(gRescanLock);
            return 0;
        }
    }

    /* If the next step panics, this is the last line you will see. */
    AMDHV_SYNC("enabling SVM on %u CPUs now (writing EFER and VM_HSAVE_PA)", usableCount());

    /* Refresh the live CPU set: the probe inventory can outlive CPU hotplug. */
    __atomic_store_n(&gOnlineCpuRefreshing, true, __ATOMIC_RELEASE);
    clearOnlineCpu();
    mp_rendezvous_no_intrs(enableAction, nullptr);
    __atomic_store_n(&gOnlineCpuRefreshing, false, __ATOMIC_RELEASE);

    uint32_t active = (uint32_t)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE);
    AMDHV_STAT_ADD(enableCpusOk, active - before);   /* CPUs added by this call, not a recount */
    const bool suspended = __atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE);
    if (onlineActiveCount() != onlineUsableCount()) {
        AMDHV_ERR("enableAll: only %u of %u online usable CPUs are active", onlineActiveCount(), onlineUsableCount());
        AMDHV_STAT_INC(enableFailures);
    } else {
        AMDHV_INFO("SVM enabled on %u CPUs", active);
    }
    /*
     * noteSuspend() can publish gSuspended without gRescanLock while we hold
     * the lock; enableAction() will then refuse to touch EFER/HSAVE for this
     * non-resume rendezvous. Preserve the caller's intent in that case so
     * resume/cancelSuspend() can re-enable SVM instead of leaving it off.
     */
    __atomic_store_n(&gWantEnabled, (active > 0) || suspended, __ATOMIC_RELEASE);
    IOLockUnlock(gRescanLock);
    return onlineActiveCount();
}

/**
 * @brief Take all CPUs out of SVM mode.
 */
void disableAll()
{
    AMDHV_STAT_INC(disableCalls);

    /* Close the door before the rendezvous: a vCPU that passes activeOnAllUsable() here could
     * otherwise re-enable SVME in ensureThisCpu() after disableAction ran, then take #VMEXIT
     * into a host save page that freeHostSave() is about to release. */
    __atomic_store_n(&gStopping, true, __ATOMIC_SEQ_CST);
    if (!gRescanLock) {
        __atomic_store_n(&gStopping, false, __ATOMIC_RELEASE);
        return;
    }
    IOLockLock(gRescanLock);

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
    IOLockUnlock(gRescanLock);
    wakeSuspendWaiters();
}

/**
 * @brief Record Suspend.
 */
void noteSuspend()
{
    if (!gRescanLock)
        return;                       /* probe could not initialise SVM lifecycle state */
    /* Mark suspend even while enableAll() is in flight. The lifecycle lock serialises
     * the actual teardown; reenableAfterSuspend() checks gWantEnabled before enabling,
     * so probe-only instances remain a no-op on resume. */
    if (!amdhv::svm::beginSuspend(gSuspended, gSleepEpoch))
        return;                       /* duplicate suspend; keep the original pre-sleep snapshot */
    gTscBeforeSleep = readTsc();
    __atomic_store_n(&gWakeTscPending, true, __ATOMIC_RELEASE);
    AMDHV_INFO("S3 TSC suspend: before=%llu epoch=%llu",
               (unsigned long long)gTscBeforeSleep,
               (unsigned long long)__atomic_load_n(&gSleepEpoch, __ATOMIC_ACQUIRE));
}

/**
 * @brief Record Resume.
 */
void noteResume()
{
    if (!__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE))
        return;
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
 * @brief Record the calendar time at the suspend notification.
 *
 * The RTC is only safe to read from the power-management callback, not from
 * hv_suspend() (interrupts off, APIC down), so the sleep duration is bracketed
 * here and applied on wake.
 */
void captureWallClock()
{
    if (!gTscWallClock)
        return;
    clock_sec_t secs   = 0;
    clock_usec_t usecs = 0;
    uint64_t abs       = 0;
    clock_get_calendar_absolute_and_microtime(&secs, &usecs, &abs);
    gWallNsBefore = (uint64_t)secs * 1000000000ull + (uint64_t)usecs * 1000ull;
    gAbsBefore    = abs;
    gWallCaptured = true;
}

/**
 * @brief Add the time the host spent asleep to the TSC repair (amdhv_tsc_wall=1).
 *
 * The calendar clock keeps running through S3, mach_absolute_time() does not:
 * their difference is the sleep. This turns the guest TSC into a wall-clock
 * timeline instead of an uptime one, for clients whose timers expect the sleep
 * to have elapsed. Consumes the capture, so calling it on both wake messages is
 * safe.
 */
void applyWallSleep()
{
    if (!gWallCaptured)
        return;
    gWallCaptured = false;

    clock_sec_t secs   = 0;
    clock_usec_t usecs = 0;
    uint64_t abs       = 0;
    clock_get_calendar_absolute_and_microtime(&secs, &usecs, &abs);
    const uint64_t wallNs = (uint64_t)secs * 1000000000ull + (uint64_t)usecs * 1000ull;

    uint64_t wallAbs = 0;
    if (wallNs > gWallNsBefore)
        nanoseconds_to_absolutetime(wallNs - gWallNsBefore, &wallAbs);
    const uint64_t slept = amdhv::tsc::sleepDuration(wallAbs, abs - gAbsBefore);
    if (!slept) {
        AMDHV_INFO("S3 TSC wall-sleep: no delta (wallAbs=%llu absDelta=%llu)", 
                   (unsigned long long)wallAbs,
                   (unsigned long long)(abs - gAbsBefore));
        return;
    }
    gLastSleepDuration = slept;
    const uint64_t totalLoss = __atomic_add_fetch(&gHostTscLoss, slept, __ATOMIC_RELEASE);
    AMDHV_INFO("S3 TSC wall-sleep: sleptTicks=%llu totalLoss=%llu (amdhv_tsc_wall=1)",
               (unsigned long long)slept, (unsigned long long)totalLoss);
}

/**
 * @brief Notify the SVM layer that the system is suspending.
 */
void suspend()
{
    /* Before the rendezvous, not after: see SleepPolicy.hpp. A vCPU that is about to call
     * ensureThisCpu() must see the suspend and leave EFER.SVME alone. */
    noteSuspend();

    if (!gRescanLock)
        return;
    IOLockLock(gRescanLock);
    if (!__atomic_load_n(&gActive, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gRescanLock);
        return;
    }

    AMDHV_SYNC("sleep: turning SVM off, host save areas are kept");
    mp_rendezvous_no_intrs(disableAction, nullptr);
    __atomic_store_n(&gActive, 0, __ATOMIC_RELEASE);
    bzero(gOn, sizeof(gOn));
    IOLockUnlock(gRescanLock);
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
    if (!gRescanLock)
        return 0;
    IOLockLock(gRescanLock);
    if (!__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gRescanLock);
        return 0;
    }
    if (!__atomic_load_n(&gWantEnabled, __ATOMIC_ACQUIRE)) {
        /* Defensive: a suspended flag with SVM never enabled (or already stopped) must not turn
         * SVM on at wake. */
        amdhv::svm::endResume(gSuspended, gSleepEpoch);
        IOLockUnlock(gRescanLock);
        wakeSuspendWaiters();
        return 0;
    }

    AMDHV_SYNC("%s: turning SVM back on", why);
    __atomic_store_n(&gActive, 0, __ATOMIC_RELEASE);
    bzero(gOn, sizeof(gOn));
    __atomic_store_n(&gOnlineCpuRefreshing, true, __ATOMIC_RELEASE);
    clearOnlineCpu();
    mp_rendezvous_no_intrs(enableAction, &gResumeEnableToken);
    __atomic_store_n(&gOnlineCpuRefreshing, false, __ATOMIC_RELEASE);

    uint32_t active = (uint32_t)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE);
    /* The rendezvous only visits CPUs currently online. Offline CPUs remain in the
     * capability inventory but must not block guest execution after wake; a later
     * rescan adds them to the live set before they can run a vCPU. */
    amdhv::svm::endResume(gSuspended, gSleepEpoch);

    if (onlineActiveCount() != onlineUsableCount())
        AMDHV_ERR("%s: only %u of %u online usable CPUs re-enabled", why, onlineActiveCount(), onlineUsableCount());
    else
        AMDHV_INFO("%s: SVM re-enabled on %u CPUs", why, active);
    /* Safe to log here: the hv_* callbacks (which must not log) only record the values. */
    if (gLastWakeLoss)
        AMDHV_INFO("%s: host TSC restarted, repaired %llu ticks (before=%llu after=%llu total=%llu)",
                   why, (unsigned long long)gLastWakeLoss, (unsigned long long)gTscBeforeSleep,
                   (unsigned long long)gTscAfterWake,
                   (unsigned long long)__atomic_load_n(&gHostTscLoss, __ATOMIC_ACQUIRE));
    IOLockUnlock(gRescanLock);
    wakeSuspendWaiters();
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

/*
 * Park a vCPU thread on an XNU event instead of waking it periodically while the
 * host is asleep. The predicate and the wait are protected by the same IOLock as
 * the wakeup, so a resume or kick cannot be lost between them.
 */
bool waitWhileSuspended(volatile uint32_t *kickRequested)
{
    IOLock *lock = gSuspendWaitLock;
    if (!lock || !kickRequested)
        return false;

    IOLockLock(lock);
    while (__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(kickRequested, __ATOMIC_ACQUIRE))
        IOLockSleep(lock, (void *)&gSuspended, THREAD_UNINT);
    IOLockUnlock(lock);
    return true;
}

/* Wake all parked vCPUs after resume/cancel, or when a client kicks one while asleep. */
void wakeSuspendWaiters()
{
    IOLock *lock = gSuspendWaitLock;
    if (!lock)
        return;
    IOLockLock(lock);
    IOLockWakeup(lock, (void *)&gSuspended, false);
    IOLockUnlock(lock);
}

bool wantEnabled()
{
    return __atomic_load_n(&gWantEnabled, __ATOMIC_ACQUIRE);
}

bool stopping()
{
    return __atomic_load_n(&gStopping, __ATOMIC_ACQUIRE);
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
    if (!__atomic_load_n(&gActive, __ATOMIC_ACQUIRE)) {
        AMDHV_WARN("selftest: SVM is not active, nothing to verify");
        return false;
    }

    bzero(gVerify, sizeof(gVerify));
    mp_rendezvous_no_intrs(verifyAction, nullptr);

    for (uint32_t i = 0; i < gNCpus; i++) {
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
    return onlineActiveCount();
}

/**
 * @brief Check whether SVM is active on every usable CPU.
 *
 * @return The bool result.
 */
bool activeOnAllUsable()
{
    if (__atomic_load_n(&gOnlineCpuRefreshing, __ATOMIC_ACQUIRE))
        return false;
    return canEnterGuest(__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE) ||
                         __atomic_load_n(&gStopping, __ATOMIC_ACQUIRE), onlineActiveCount(), onlineUsableCount());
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
    if (!gSeenCpu[cpu])
        return -2;
    if (!cpuUsable(gProbe[cpu]) || !gHostSavePa[cpu])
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
    if (hsave != gHostSavePa[cpu]) {
        amdhv_wrmsr(AMDHV_MSR_VM_HSAVE_PA, gHostSavePa[cpu]);
        if (amdhv_rdmsr(AMDHV_MSR_VM_HSAVE_PA) != gHostSavePa[cpu])
            return -5;
    }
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
    return gNCpus;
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

/* CPUID 8000_000A:EBX minimum across CPUs allowed to execute guests. */
uint32_t commonAsidCount()
{
    return gCapabilitiesReady ? gMinimumAsids : 0;
}

/*
 * Return the smallest nested-paging guest-physical width across all CPUs that
 * can execute a guest. Zero means at least one usable CPU did not report a
 * valid width; callers must fail closed rather than assume 48/57 bits.
 */
uint32_t guestPhysAddrBits()
{
    return gCapabilitiesReady ? gMinimumGuestPhysBits : 0;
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
    __atomic_store_n(&gOnlineCpuRefreshing, true, __ATOMIC_RELEASE);
    clearOnlineCpu();
    mp_rendezvous_no_intrs(rescanProbeAction, nullptr);
    /* Logged the first time even when nothing is new: it tells whether the rendezvous reaches the late CPUs at all. */
    static bool sLoggedOnce;
    if (gNewCpus || !sLoggedOnce) {
        sLoggedOnce = true;
        AMDHV_INFO("rescan: the rendezvous reached %d CPUs (highest index %d), %d of them new", (int)gRescanSeen, (int)gMaxIndex, (int)gNewCpus);
    }
    if (gNewCpus) {
        uint32_t n = (uint32_t)gMaxIndex + 1;
        gNCpus = n > AMDHV_MAX_CPUS ? AMDHV_MAX_CPUS : n;
        AMDHV_INFO("rescan: %d CPUs came online after the start, %u known now, %u can use SVM",
                 (int)gNewCpus, gNCpus, usableCount());
    }

    if (__atomic_load_n(&gWantEnabled, __ATOMIC_ACQUIRE)) {
        bool need = false;
        for (uint32_t i = 0; i < gNCpus; i++) {
            if (!cpuUsable(gProbe[i]) || gOn[i])
                continue;
            /* Allocate even while suspended: wake's enableAction() skips CPUs without a save
             * page, and the allocation itself is safe with the host asleep. */
            if (!gHostSavePa[i] && !allocHostSave(i))
                continue;
            if (__atomic_load_n(&gOnlineCpu[i], __ATOMIC_ACQUIRE) && !__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE))
                need = true;
        }
        if (need) {
            int before = (int)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE);
            AMDHV_SYNC("rescan: enabling SVM on the CPUs that came up late");
            mp_rendezvous_no_intrs(enableAction, nullptr);
            enabled = (uint32_t)((int)__atomic_load_n(&gActive, __ATOMIC_ACQUIRE) - before);
            AMDHV_INFO("rescan: SVM now on %u of %u online usable CPUs", onlineActiveCount(), onlineUsableCount());
        }
    }

    __atomic_store_n(&gOnlineCpuRefreshing, false, __ATOMIC_RELEASE);
    IOLockUnlock(gRescanLock);
    return enabled;
}

} // namespace svm
} // namespace amdhv
