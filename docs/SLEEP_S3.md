# S3 sleep and wake on this host

Status: S3 works and was verified end to end on 2026-12-06 with the installed
0.5.1 kext, then re-validated on 0.6.0 after the release reboot (UUID
`56DCF586`): a live-guest S3 cycle passed cleanly (see Acceptance run). The host
spent 7 s in **Normal Sleep** in the 0.5.1 run, the kext saw both transitions
(`sleepEvents` and `wakeEvents` +1), `vmInvalidExits` and `assertFailures` stayed
0, and `amdhv-smoke` passed after the resume.

The earlier "S3 does not work" observations were not a kext failure. They were
sleep attempts that never reached S3: the machine was pulled back to a full wake
while `powerd` was still holding the transition, so `kern.sleep_abs_time` stayed
at 0 and the kext never received `kIOMessageSystemWillSleep`.

## What a real cycle looks like

```
2026-12-06 01:51:55  Sleep      Entering Sleep state due to 'Software Sleep pid=...': Using AC 7 secs
2026-12-06 01:52:02  DarkWake   DarkWake from Normal Sleep [CDN] : due to GPP0 PT21 PT23/
2026-12-06 01:52:07  Wake       DarkWake to FullWake from Normal Sleep [CDNVA] : due to HID Activity
```

1. the machine entered S3 ("Normal Sleep") and stayed there for 7 seconds;
2. a PCIe power-management event (PME) pulled it into a dark wake;
3. a user-activity assertion promoted the dark wake to a full wake, which is when
   `kIOMessageSystemHasPoweredOn` reaches the kext and `wakeEvents` moves.

## Why a sleep attempt can stop before S3

`pmset sleepnow` only starts the transition. `powerd` sends
`kIOMessageSystemWillSleep`, then `com.apple.powermanagement.darkwakelinger`
holds the machine for roughly 15 seconds before the CPUs are actually powered
down. Any user activity in that window aborts it: XNU's
`kStimulusDarkWakeActivityTickle` calls `requestFullWake`, so the log records
`DarkWake from Invalid` and `kern.sleep_abs_time` never changes. Touching the
keyboard or mouse to "check whether it slept" is enough to cancel the sleep.

Two practical rules:

- do not touch input while a test is running;
- wait at least 30 s after `pmset sleepnow` before reading the counters, because
  the state read 5 s later is the state *before* S3.

The wake line is the quickest tell: `DarkWake from Invalid` means the host never
reached S3, `DarkWake from Normal Sleep` means it did. `scripts/sleep-test.sh`
uses `--settle 45` by default for this reason and only then reads the counters.

## Why `sleepEvents` and `wakeEvents` can stay 0

Both counters live in the kext and start at zero on every boot, and
`kern.sleep_abs_time` is boot-scoped as well. A boot that has not slept reads 0
in all of them. But if `kern.sleep_abs_time` does not change after a run that
`pmset` calls a sleep, the transition was aborted (see above); that is not a
reading problem.

`kern.sleep_abs_time` is the reliable "did it really sleep" signal on this host.
`mach_continuous_time() - mach_absolute_time()` was tried and did **not** track
the measured S3 duration reliably, so the script does not use it.

## Wake source

The wake reason names the ACPI devices whose `_PRW` GPE fired:

| Name | ACPI path | What it is |
| --- | --- | --- |
| `GPP0` | `\_SB.PCI0.GPP0` | AMD Matisse PCIe root port |
| `PT21` | `\_SB.PCI0.GPP1.PT02.PT21` | chipset PCIe downstream port (GPE 8) |
| `PT23` | `\_SB.PCI0.GPP1.PT02.PT23` | downstream port with `LAN@0` = Realtek RTL8125B |

`en0` is that RTL8125 (`18:c0:4d:d9:e7:d1`, driver `LucyRTL8125Ethernet`). Its
current packet filters show `IOEthernetWakeOnLANFilterGroup = 0`, and `pmset -g`
already has `womp 0`, so the software side is not asking for WOL. The chip or the
firmware still asserts PME, which is why the fix starts in the BIOS.

The HID step from dark wake to full wake is normal: an input event or a
user-activity assertion does that. It is not what ends S3; it only decides whether
the dark wake becomes a full wake. `scripts/sleep-test.sh` uses
`caffeinate -u -t 2` for that step so a test does not need a key press.

## Running guests and S3

A running Virtualization.framework guest survives S3 on this host. Verified
2026-12-06 02:13: with a guest actively running (`vmRuns` climbing), the host
spent a cycle in Normal Sleep and the same VM process (pid 1191) was still alive
after the wake, still issuing `vmRuns`, with no new crash reports.

That was not always true. When the kext turns SVM off for the sleep notification,
`VmRun` used to refuse guest entry and return `kIOReturnNotReady`, which the
framework surfaces as `HV_NO_DEVICE`; its vCPU thread then trapped with `SIGILL`
and the VM died at the suspend (observed 2026-12-06 01:46: a guest up 33 minutes
died in the same second, and a manager that auto-restarts it crash-looped).
`VmRun` now treats an in-progress suspend differently from an enable failure: it
drops `fLock` and waits inside `hv_vcpu_run` until `resume()` (or
`cancelSuspend()`) re-enables SVM and clears the suspended flag, still honouring
`hv_vcpu_interrupt` kicks so a destroy can end the wait. The guest sees one very
long `hv_vcpu_run` call instead of a fatal error, and the sleep-epoch reload makes
the next entry re-read the VMCB.

If a sleep is cancelled after `kIOMessageSystemWillSleep`, XNU balances it for
root-domain priority clients with `kIOMessageSystemHasPoweredOn`
(`IOPMrootDomain::tellChangeUp` on the idle-cancel/revert path) — i.e. the same
`resume()` proven above. `kIOMessageSystemWillNotSleep` (`tellNoChangeDown`, the
vetoed-idle-sleep path) reaches us only when no teardown has happened yet, and
`cancelSuspend()` is a guarded no-op then. Demand sleep cannot be cancelled once
clients are notified (XNU, `systemDidNotSleep`: "sleep cannot be canceled once
they are notified"), which five attempts on 2026-12-06 02:29-02:32 confirmed: a
`PreventSystemSleep` assertion fired on the `sleepEvents` flip or at +33 s always
arrived too late (real S3, guest fine), and one at +30 s vetoed before `WillSleep`
(`sleepEvents` unchanged, guest fine). No attempt produced a teardown without its
balancing resume, and no crash reports appeared.

## Fix order

### 1. BIOS (primary)

On this class of AMD boards, disable the firmware wake sources:

- `Wake on LAN` / `Resume by LAN` / `Power On by Onboard LAN` -> Disabled
- `Power On by PCIe/PCI` / `ErP` wake options -> Disabled
- `Wake on USB` / `Resume by USB` -> Disabled (optional; this only affects the
  dark-to-full step)
- `ErP Ready` -> Enabled (S4+S5) on boards that keep the NIC powered in S3

If the board keeps the RTL8125 powered and armed in S3, no OS setting can stop
the PME. Enabling ErP is the usual fix, at the cost of things like charge-on-USB
and wake-by-keyboard while powered off.

### 2. macOS power settings

Already correct on this host, but for reference:

```sh
sudo pmset -a womp 0 powernap 0 networkoversleep 0
pmset -g | grep -E 'womp|powernap|sleep|standby|autopoweroff'
```

`hibernatemode 0`, `sleep 0`, `powernap 0`, `womp 0` are what a desktop wants.

### 3. Confirm the NIC is the source

Before touching the BIOS, prove the diagnosis with the script's LAN mode:

```sh
sudo ./scripts/sleep-test.sh --go --down-lan
```

It drops `en0` before sleeping and brings it back after the wake. If the host now
stays asleep until a full wake, the RTL8125 was the wake source. A powered-off
NIC cannot assert PME, so this is a safe, reversible test.

### 4. Optional ACPI `_PRW` override (advanced)

Only do this after the BIOS options and the `--down-lan` test. Nulling `_PRW` stops
macOS from arming the GPE, but it cannot stop a firmware-level wake.

An SSDT cannot simply redefine `_PRW`: the name already exists in the DSDT, so the
table fails to load with `AE_ALREADY_EXISTS`. The working recipe is a rename plus a
small SSDT, the same pattern as `SSDT-GPRW`:

1. Dump the DSDT/SSDTs (MaciASL -> File -> New from ACPI, or `acpidump` + `iasl -d`)
   and locate `_PRW` inside `\_SB.PCI0.GPP1.PT02.PT23`.
2. In `config.plist` -> `ACPI` -> `Patch`, add a `Find`/`Replace` of `_PRW` (bytes
   `5F 50 52 57`) to `XPRW` (`58 50 52 57`), scoped with `Base`/`OemTableId` to the
   table that holds the device. A blanket rename of every `_PRW` also disables wake
   for every other device, so scope it if you can.
3. Add an SSDT in the same scope that only re-adds the nulled `_PRW`:

```asl
DefinitionBlock ("", "SSDT", 2, "AMDHV", "NOWAKE", 0x00000000)
{
    External (_SB_.PCI0.GPP1.PT02.PT23, DeviceObj)
    External (_SB_.PCI0.GPP1.PT02.PT23.XPRW, MethodObj)   // or UnknownObj

    Scope (_SB_.PCI0.GPP1.PT02.PT23)
    {
        Method (_PRW, 0, NotSerialized)
        {
            Return (Package (0x02) { 0x00, 0x00 })
        }
    }
}
```

Compile it with `iasl`/MaciASL, put the `.aml` in `EFI/OC/ACPI`, and list it in
`ACPI -> Add`. Test with a serial console or a known-good EFI entry, because a bad
table can stop the boot.

## Acceptance run

The counter check needs a sleep on the current boot, with the installed kext:

```sh
./scripts/sleep-test.sh                 # dry run: counters and last events
sudo ./scripts/sleep-test.sh --go       # sleep, wait, promote to a full wake, verify
sudo ./scripts/sleep-test.sh --go --down-lan   # same, with en0 down across S3
sudo ./scripts/sleep-test.sh --go --settle 40  # longer settle if the host is slow
```

The script must run as root (for `pmset sleepnow`), waits `--settle` seconds
(default 45), then declares user activity so a dark wake is promoted to a full
wake before it reads the counters. Do not type or move the mouse while it runs:
input during the linger aborts the transition. A settle that is too short has
the same effect — `caffeinate` fires while `powerd` is still holding the
transition, the log shows `DarkWake from Invalid`, and `sleepEvents` stays 0
because `kIOMessageSystemWillSleep` was never delivered (the 02:10 attempt with
`--settle 25`). A running guest needs no special handling; its vCPU threads
wait out the suspend (see above).

A pass requires:

- `kern.sleep_abs_time` changed and is non-zero (the host really entered S3);
- `sleepEvents` and `wakeEvents` both increased;
- `vmInvalidExits = 0` and `assertFailures = 0`;
- `amdhv-smoke` still passes, i.e. a fresh VM works after the resume.

The verified 2026-12-06 run: `sleep_abs_time` `1961930535431` -> `2299251229562`,
`sleepEvents` 1 -> 2, `wakeEvents` 1 -> 2, `assertFailures` 0, `vmInvalidExits` 0,
`amdhv-smoke` PASS. A second run at 02:13 (suspend-wait fix, kext UUID
`5B9823A3-3435-38F6-A7AD-8E7BEF13B34B`, `--settle 45`) with a live guest:
`sleep_abs_time` 0 -> `334199907883`, `sleepEvents` 0 -> 1, `wakeEvents` 0 -> 1,
counters clean, guest pid unchanged across S3. A third run at 02:58 on the
0.6.0 build (UUID `56DCF586`, after install + reboot) passed the same way
(`sleep_abs_time` 0 -> `142228118877`, guest pid 1174 unchanged across the cycle).

If `sleepEvents` does not move while `kern.sleep_abs_time` does, that is a kext
bug: the suspend callback did not run. If the host never sleeps at all, check the
assertions the script prints, the `DarkWake from Invalid` line, and the BIOS wake
settings above.

## Related code and tests

- `kext/Source/policy/SleepPolicy.hpp` - suspend epoch, `canEnterGuest`, `needsReload`.
- `kext/Source/svm/SVM.cpp` - `suspend()`, `resume()`, VMCB reload, TSC loss folding.
- `kext/Source/core/AMDHV.cpp` - `sleepWakeHandler`, PM registration.
- `kext/Source/core/VmRun.cpp` - `activeOnAllUsable`/`ensureThisCpu` gating before VMRUN.
- `tests/sleep_policy_test.cpp` - host-side ordering rules.
- `scripts/sleep-test.sh` - one-cycle acceptance test used above.
