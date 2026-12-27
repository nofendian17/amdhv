/* sleep_policy_test.cpp - host tests for kext/Source/policy/SleepPolicy.hpp. */
#include <stdio.h>

#include "../kext/Source/policy/SleepPolicy.hpp"

using namespace amdhv::svm;

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main()
{
    bool     suspended = false;
    uint64_t epoch     = 0;

    /* A healthy machine: every usable CPU has SVM on. */
    CHECK(canEnterGuest(suspended, 12, 12));
    CHECK(!canEnterGuest(suspended, 0, 12));
    CHECK(!canEnterGuest(suspended, 6, 12));      /* a partial re-enable must not run a guest */

    /* Suspend: the flag must be set before the EFER/HSAVE_PA rendezvous. The old code set it after,
     * so a vCPU could still pass activeOnAllUsable() and call ensureThisCpu() during teardown. */
    CHECK(beginSuspend(suspended, epoch) == true);
    CHECK(suspended);
    CHECK(epoch == 1);
    CHECK(!canEnterGuest(suspended, 12, 12));     /* teardown window: no new VMRUN */
    CHECK(needsReload(0, epoch));

    /* Both notifications report the same sleep; the second one must not move the epoch again
     * and must report "not first" so callers do not overwrite pre-sleep snapshots. */
    CHECK(beginSuspend(suspended, epoch) == false);
    CHECK(epoch == 1);

    /* hv_resume() runs before the APs are online: it only moves the epoch. */
    noteWake(epoch);
    CHECK(epoch == 2);
    CHECK(suspended);                             /* still no guest entry */
    CHECK(!canEnterGuest(suspended, 12, 12));

    /* PM resume re-enabled every CPU; only now may a guest run again. */
    endResume(suspended, epoch);
    CHECK(!suspended);
    CHECK(epoch == 3);
    CHECK(canEnterGuest(suspended, 12, 12));

    /* Every vCPU built before the sleep sees a different epoch and reloads its VMCB. */
    CHECK(needsReload(0, epoch));
    CHECK(!needsReload(epoch, epoch));

    /* A failed/partial re-enable still ends the suspended state (rescan() can finish the job) but
     * canEnterGuest() stays false until the count matches. */
    beginSuspend(suspended, epoch);
    endResume(suspended, epoch);
    CHECK(!suspended);
    CHECK(!canEnterGuest(suspended, 6, 12));
    CHECK(canEnterGuest(suspended, 12, 12));

    /* A second resume without a suspend is not a transition. */
    uint64_t before = epoch;
    endResume(suspended, epoch);
    CHECK(epoch == before);

    /* A kick that exits a suspended run must be consumed; a later kick must remain observable. */
    volatile uint32_t kick = 1;
    CHECK(consumeKick(kick));
    CHECK(kick == 0);
    CHECK(!consumeKick(kick));
    __atomic_store_n(&kick, 1, __ATOMIC_RELEASE);
    CHECK(consumeKick(kick));
    CHECK(kick == 0);

    /* Inside hv_vcpu_run during a suspend the thread waits for the resume instead of returning
     * an error (the framework treats that as fatal and tears the VM down). A kick ends the wait
     * so destroy/interrupt stay responsive; unsuspended, a kick is the normal loop's business. */
    CHECK(suspendWait(false, false) == SuspendWait::NotSuspended);
    CHECK(suspendWait(false, true)  == SuspendWait::NotSuspended);
    CHECK(suspendWait(true,  false) == SuspendWait::Wait);
    CHECK(suspendWait(true,  true)  == SuspendWait::KickedOut);

    /* The same states through the real transitions: suspended after beginSuspend, clear again
     * after endResume. */
    beginSuspend(suspended, epoch);
    CHECK(suspendWait(suspended, false) == SuspendWait::Wait);
    CHECK(suspendWait(suspended, true)  == SuspendWait::KickedOut);
    endResume(suspended, epoch);
    CHECK(suspendWait(suspended, false) == SuspendWait::NotSuspended);

    /* A vCPU that cannot enter the guest: only a real teardown may turn into a fatal
     * error. A sleep in progress parks; a resume with CPUs still missing parks and
     * retries; a stopped/never-enabled SVM reports the error. */
    CHECK(cpuWait(true,  true,  false) == CpuWait::Suspended);
    CHECK(cpuWait(true,  false, false) == CpuWait::Suspended);   /* probe-only instance */
    CHECK(cpuWait(false, true,  false) == CpuWait::Rescan);      /* partial re-enable after wake */
    CHECK(cpuWait(false, true,  true)  == CpuWait::None);        /* disableAll() in progress */
    CHECK(cpuWait(false, false, false) == CpuWait::None);        /* SVM was never enabled */

    /* HLT intercept with latched STI shadow (SVM intState bit 0). */
    {
        const uint32_t extInt = (1u << 31) | (0u << 8) | 0xEC; /* valid external interrupt vector 0xEC */
        CHECK(hltShadowAction(extInt, 0, 0x246) == HltShadowAction::None);          /* no shadow */
        CHECK(hltShadowAction(extInt, 1, 0x246) == HltShadowAction::ReinjectExtInt); /* shadow + ext int + IF */
        CHECK(hltShadowAction(extInt, 1, 0x046) == HltShadowAction::ReturnToClient); /* IF=0 */
        CHECK(hltShadowAction(0, 1, 0x246) == HltShadowAction::ReturnToClient);      /* no pending event */
        const uint32_t nmi = (1u << 31) | (2u << 8) | 2; /* NMI, not external interrupt */
        CHECK(hltShadowAction(nmi, 1, 0x246) == HltShadowAction::ReturnToClient);
        const uint32_t hwExc = (1u << 31) | (3u << 8) | 0xE; /* #PF */
        CHECK(hltShadowAction(hwExc, 1, 0x246) == HltShadowAction::ReturnToClient);
    }

    /* Normal idle STI;HLT exits are spaced by the guest timer (milliseconds), so returning HLT to
     * userspace must not sleep. The post-S3 VZ storm only exists after a suspend cycle has happened;
     * on a fresh boot (epoch 0) there must never be a 1ms backoff even if two HLT exits are close. */
    {
        CHECK(hltShadowBackoff(false, false, 0, 0) == HltShadowBackoff::None);
        CHECK(hltShadowBackoff(false, true, 1000000, 1100000) == HltShadowBackoff::None);  /* pre-S3: never sleep */
        CHECK(hltShadowBackoff(true, false, 0, 0) == HltShadowBackoff::None);
        CHECK(hltShadowBackoff(true, true, 1000000, 3000000) == HltShadowBackoff::None);     /* normal idle: 2ms */
        CHECK(hltShadowBackoff(true, true, 1000000, 2000000) == HltShadowBackoff::None);     /* exactly 1ms */
        CHECK(hltShadowBackoff(true, true, 1000000, 1100000) == HltShadowBackoff::Backoff);  /* storm: 100us */
        CHECK(hltShadowBackoff(true, true, 2000000, 1000000) == HltShadowBackoff::None);     /* clock went back */
    }

    /* ---- Apple's root-domain message sequences (IOPMrootDomain.cpp) ---- */

    /* Normal S3 with a full wake: WillSleep -> [power off] -> WillPowerOn -> HasPoweredOn. */
    {
        bool s = false;
        CHECK(pmAction(PmEvent::WillSleep, s) == PmAction::Suspend);
        s = true;
        CHECK(pmAction(PmEvent::WillPowerOn, s) == PmAction::NoteWake);
        CHECK(pmAction(PmEvent::HasPoweredOn, s) == PmAction::Resume);
        s = false;
        CHECK(pmAction(PmEvent::HasPoweredOn, s) == PmAction::None);   /* nothing outstanding */
    }

    /* IOServicePM sends WillSleep twice for one sleep: the second must not tear down again. */
    {
        bool s = false;
        CHECK(pmAction(PmEvent::WillSleep, s) == PmAction::Suspend);
        s = true;
        CHECK(pmAction(PmEvent::WillSleep, s) == PmAction::None);
    }

    /* Idle cancel after WillSleep: XNU balances it with WillPowerOn + HasPoweredOn. */
    {
        bool s = true;
        CHECK(pmAction(PmEvent::WillPowerOn, s) == PmAction::NoteWake);
        CHECK(pmAction(PmEvent::HasPoweredOn, s) == PmAction::Resume);
    }

    /* Vetoed idle sleep: CanSystemSleep -> WillNotSleep, and nothing was torn down. */
    {
        bool s = false;
        CHECK(pmAction(PmEvent::CanSleep, s) == PmAction::None);
        CHECK(pmAction(PmEvent::WillNotSleep, s) == PmAction::None);
    }

    /* Defensive: WillNotSleep after a teardown (XNU does not send this) undoes it. */
    CHECK(pmAction(PmEvent::WillNotSleep, true) == PmAction::Cancel);

    /* Dark wake, then back to sleep: the wake does not end the suspend and the next sleep
     * does not tear down an already suspended system. */
    {
        bool s = false;
        CHECK(pmAction(PmEvent::WillSleep, s) == PmAction::Suspend);
        s = true;
        CHECK(pmAction(PmEvent::WillPowerOn, s) == PmAction::NoteWake);
        CHECK(pmAction(PmEvent::WillSleep, s) == PmAction::None);
        CHECK(pmAction(PmEvent::WillPowerOn, s) == PmAction::NoteWake);
        CHECK(pmAction(PmEvent::HasPoweredOn, s) == PmAction::Resume);
    }

    /* Shutdown/restart/paging and unknown messages do not touch the sleep state machine:
     * the provider's stop() owns that teardown. */
    {
        bool s = false;
        CHECK(pmAction(PmEvent::WillPowerOff, s) == PmAction::None);
        CHECK(pmAction(PmEvent::WillRestart, s) == PmAction::None);
        CHECK(pmAction(PmEvent::PagingOff, s) == PmAction::None);
        CHECK(pmAction(PmEvent::Other, s) == PmAction::None);
    }

    if (fails) { printf("sleep_policy_test: %d FAILED\n", fails); return 1; }
    printf("sleep_policy_test: OK\n");
    return 0;
}
