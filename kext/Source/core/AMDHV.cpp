#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <pexpert/pexpert.h>

#include "Frontend.hpp"
#include "Log.hpp"
#include "AMDHV.hpp"
#include "SVM.hpp"
#include "SleepPolicy.hpp"

#define super IOService

#ifndef AMDHV_VERSION
#define AMDHV_VERSION "0.0.0"
#endif

OSDefineMetaClassAndStructors(com_amdhv_AMDHV, IOService)

namespace {

/**
 * @brief Read a boolean boot-arg flag, defaulting to the given value.
 *
 * @param name Name of the symbol.
 *
 * @return The bool result.
 */
bool bootArgFlag(const char *name)
{
    uint32_t v = 0;
    return PE_parse_boot_argn(name, &v, sizeof(v));
}

/**
 * @brief Read a numeric boot-arg value into the output.
 *
 * @param name Name of the symbol.
 * @param out Output array of four registers.
 *
 * @return The bool result.
 */
bool bootArgValue(const char *name, uint32_t *out)
{
    return PE_parse_boot_argn(name, out, sizeof(*out));
}

/**
 * @brief Map an IOKit PM message to the policy event.
 *
 * @param messageType The kIOMessage* value XNU delivered.
 *
 * @return The amdhv::svm::PmEvent result.
 */
amdhv::svm::PmEvent pmEvent(UInt32 messageType)
{
    using amdhv::svm::PmEvent;
    switch (messageType) {
    case kIOMessageCanSystemSleep:     return PmEvent::CanSleep;
    case kIOMessageSystemWillSleep:    return PmEvent::WillSleep;
    case kIOMessageSystemWillNotSleep: return PmEvent::WillNotSleep;
    case kIOMessageSystemWillPowerOn:  return PmEvent::WillPowerOn;
    case kIOMessageSystemHasPoweredOn: return PmEvent::HasPoweredOn;
    case kIOMessageSystemWillPowerOff: return PmEvent::WillPowerOff;
    case kIOMessageSystemWillRestart:  return PmEvent::WillRestart;
    case kIOMessageSystemPagingOff:    return PmEvent::PagingOff;
    default:                          return PmEvent::Other;
    }
}

} // namespace

bool com_amdhv_AMDHV::start(IOService *provider)
{
    /* Kill switch first, before we touch anything. Plain IOLog: our own log is not up yet. */
    if (bootArgFlag("-amdhv_off")) {
        IOLog("AMDHV: boot-arg -amdhv_off present, not starting\n");
        return false;
    }

    if (!super::start(provider))
        return false;

    amdhv::log::init();
    AMDHV_INFO("AMDHV " AMDHV_VERSION " (ABI %d) built " __DATE__ " " __TIME__, AMDHV_ABI_VERSION);

    amdhv::svm::probe(&fInfo, true);

    AMDHV_INFO("cpus=%u amd=%u family=0x%x model=0x%x step=%u", fInfo.nCpus, fInfo.vendorIsAmd,
             fInfo.cpuFamily, fInfo.cpuModel, fInfo.cpuStepping);
    AMDHV_INFO("svm=%u disabledByBios=%u locked=%u rev=%u asids=%u features=0x%x usableCpus=%u",
             fInfo.svmSupported, fInfo.svmDisabledByBios, fInfo.svmLocked, fInfo.svmRevision,
             fInfo.numAsids, fInfo.svmFeatures, fInfo.nCpusSvmUsable);

    uint32_t selftest = 0;
    bootArgValue("amdhv_selftest", &selftest);
    fSelfTest = selftest != 0;

    /* The SDK's own entry point for a root-domain priority client: it does exactly
     * gRootDomain->registerInterest(gIOPriorityPowerStateInterest, ...), so no cast to
     * IOService is needed. */
    fPMNotifier = registerPrioritySleepWakeInterest(&com_amdhv_AMDHV::sleepWakeHandler, this);
    if (!fPMNotifier)
        AMDHV_WARN("could not register for sleep/wake notifications");

    registerService();

    if (!fInfo.vendorIsAmd || !fInfo.svmSupported) {
        AMDHV_WARN("no SVM on this CPU, diagnostics only");
    } else if (fInfo.svmDisabledByBios) {
        AMDHV_WARN("SVM is disabled in firmware (VM_CR.SVMDIS), enable 'SVM Mode' in BIOS");
    } else if (fInfo.nCpusSvmUsable != fInfo.nCpus) {
        AMDHV_WARN("SVM is usable on only %u of %u CPUs, refusing to enable", fInfo.nCpusSvmUsable,
                 fInfo.nCpus);
    } else {
        /* Enabling SVM changes CPU state, so it is opt-in. */
        uint32_t enable = 0;
        bootArgValue("amdhv_enable_svm", &enable);
        if (enable) {
            uint32_t n = amdhv::svm::enableAll();
            if (n && fSelfTest) {
                uint32_t ok, total;
                amdhv::svm::verifyAll(&ok, &total);
            }
        } else {
            AMDHV_INFO("probe only; add boot-arg amdhv_enable_svm=1 to enable SVM");
        }
    }
    amdhv::hv::start(this);        /* the native front end, only with boot-arg amdhv_hv=1 */
    return true;
}

void com_amdhv_AMDHV::stop(IOService *provider)
{
    AMDHV_INFO("stopping");
    /* Stop the callbacks first: a sleep event landing mid-teardown must not reach a half-torn-down
     * service. This also keeps the notifier out of the live-VM path below. */
    if (fPMNotifier) {
        fPMNotifier->remove();
        fPMNotifier = nullptr;
    }
    if (!amdhv::hv::stop()) {
        /* Live VMs still hold the provider. Clearing SVME and freeing the host save areas now
         * would let a vCPU's #VMEXIT write into freed memory. Leave SVM on for such a teardown. */
        AMDHV_INFO("stop: live VMs, not disabling SVM (host save areas stay mapped)");
    } else {
        amdhv::svm::disableAll();
    }
    super::stop(provider);
}

IOReturn com_amdhv_AMDHV::sleepWakeHandler(void *target, void *, UInt32 messageType,
                                                   IOService *, void *, vm_size_t)
{
    com_amdhv_AMDHV *me = static_cast<com_amdhv_AMDHV *>(target);

    /*
     * Apple's root-domain sequence drives the SVM lifecycle through one policy table
     * (SleepPolicy.hpp, tested on the host): the same message can arrive twice or be
     * balanced differently on a cancel, and only the transitions may touch SVM.
     */
    switch (amdhv::svm::pmAction(pmEvent(messageType), amdhv::svm::isSuspended())) {
    case amdhv::svm::PmAction::Suspend:
        AMDHV_STAT_INC(sleepEvents);
        amdhv::svm::captureWallClock();
        amdhv::svm::suspend();
        break;
    case amdhv::svm::PmAction::Cancel:
        /* The transition was cancelled after WillSleep. If SVM was already turned off,
         * turn it back on: vCPU threads wait in hv_vcpu_run for the resume. */
        if (amdhv::svm::cancelSuspend() && me->fSelfTest) {
            uint32_t ok, total;
            amdhv::svm::verifyAll(&ok, &total);
        }
        break;
    case amdhv::svm::PmAction::NoteWake:
        /*
         * Power is back, so any cached VMCB state is gone: move the sleep epoch and
         * fold the TSC repair now. Do NOT re-enable SVM here -- that happens on
         * HasPoweredOn, which also clears the flag the waiting vCPUs are parked on.
         */
        amdhv::svm::noteResume();
        amdhv::svm::applyWallSleep();
        amdhv::hv::foldWakeClockAll();
        break;
    case amdhv::svm::PmAction::Resume:
        AMDHV_STAT_INC(wakeEvents);
        amdhv::svm::applyWallSleep();
        amdhv::hv::foldWakeClockAll();
        if (amdhv::svm::resume() && me->fSelfTest) {
            uint32_t ok, total;
            amdhv::svm::verifyAll(&ok, &total);
        }
        break;
    case amdhv::svm::PmAction::None:
    default:
        break;
    }

    /* Returning success acknowledges the notification. */
    return kIOReturnSuccess;
}

void com_amdhv_AMDHV::getInfo(AMDHVInfo *out)
{
    /* The CPUs are counted at start-up, and on some systems (macOS 26) only one is online then: keep the numbers live. */
    fInfo.nCpus           = amdhv::svm::cpuCount();
    fInfo.nCpusSvmUsable  = amdhv::svm::usableCpuCount();
    fInfo.nCpusSvmActive  = amdhv::svm::activeCpuCount();
    *out = fInfo;
}

void com_amdhv_AMDHV::getStats(AMDHVStats *out)
{
    AMDHVStats base = amdhv::gStats;
    base.logLevel = amdhv::log::level();
    amdhv::stats::aggregate(base, amdhv::stats::gCpuCounters, amdhv::stats::kNumBlocks, out);
}

bool com_amdhv_AMDHV::runSelfTest(uint32_t *ok, uint32_t *total)
{
    return amdhv::svm::verifyAll(ok, total);
}
