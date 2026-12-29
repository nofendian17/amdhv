# What Virtualization.framework uses, and what AMDHV answers

This page records the public Hypervisor.framework surface a Virtualization.framework (VZ) client
can reach, what AMDHV implements today, and how to check a build without guessing from the kernel
log. `tools/amdhv-probe` prints the same table on a live machine:

```bash
make tools
build/amdhv-probe          # needs the com.apple.security.hypervisor entitlement, already applied
```

The probe forks/execs itself for the four probes that need a task without a VM (the in-kernel APIC
variant, a second `hv_vm_create`, the vCPU count and the full API matrix). Everything else runs in
one task.

**How to read this page.** "Yes" means a real code path with a host test and/or live probe;
"Framework" means Hypervisor.framework answers it in userspace; "No-op" returns success without a
VM effect; "No" is an unsupported stub. The full status vocabulary is in the
[docs index](README.md#status-words). For the long-form evidence and open-work register, see
[COMPATIBILITY_CHECKLIST.md](COMPATIBILITY_CHECKLIST.md).

## Contents

- [What VZ actually calls](#what-vz-actually-calls)
- [Historical baseline (0.2.0)](#historical-baseline-020-before-the-03-fixes)
- [The API matrix](#the-api-matrix)
- [Full public API matrix, measured on 0.2.0](#full-public-api-matrix-measured-on-020)
- [Capability words follow the implementation](#capability-words-follow-the-implementation)
- [Guest compatibility seen on this host](#guest-compatibility-seen-on-this-host)
- [In-kernel APIC work](#in-kernel-apic-work-phase-3-in-progress)
- [A framework quirk worth knowing](#a-framework-quirk-worth-knowing)

Version caveat: the probe records below were measured on the 2026-11-23 validation build (AMDHV
0.2.0). The latest tagged release is **v0.7.7** (2026-12-29; `CHANGELOG.md`; `kext/Makefile` stamps
the latest `v*` tag into the built `Info.plist`). It ships the lifecycle, CPUID-masking, exit-info,
Docker Desktop / Virtualization.framework performance fixes, and the hot-path batch (per-CPU stats,
TSC_AUX swap skip, cached VMCS controls, batched dirty-slot writes, LAPIC-NPF lazy coverage check,
plus exit-reason and LAPIC-offset diagnostic counters). The latest full
compatibility-probe validation remains the compatibility batch (build stamped 0.7.4, UUID
`C10A2BD6-85CE-3BE4-9AE7-C8B290953FB0`) on 2026-12-25 on macOS 26.7.3 (SDK 26.5): `make test`
25/25, `amdhv-smoke` PASS, `--matrix` 79/79, and the live CPUID-mask, exit-info and APIC-MMIO
paging probes all passed. The hot-path batch was separately validated live on 2026-12-29 (loaded
builds stamped 0.7.6, UUIDs `60CD0F8F` and diagnostic `F9DA9F9B`): `make test` 29/29,
`amdhv-smoke` PASS, `--matrix` 79/79, failure counters 0, and a Kiri/VZ nginx rebuild benchmark
halved per-build VM exits (median 43.05 s vs 47.23 s, inside noise). Older counts in the records
below are from earlier validation builds.

## What VZ actually calls

A VZ VM on x86 is a userspace device model on top of a small hypervisor API. The live trap log of a
running VZ VM (`com.apple.Virtualization.VirtualMachine`, Kiri with six containers) shows only:

| trap | call | frequency |
| --- | --- | --- |
| task 12 | `hv_vcpu_create` | once per vCPU |
| thread 1 | `hv_vcpu_run_until` (`HV_DEADLINE_FOREVER`) | after every exit |
| thread 7 | `hv_vmx_vcpu_read_vmcs` (exit fields) | after every exit |
| task 13 | `hv_vcpu_interrupt` | when the device model injects an IRQ |

No in-kernel APIC, IOAPIC, PIO notifier or address-space call appears in that log. That is why the
remaining missing stubs below do not stop VZ today: VZ emulates the APIC, the timer and every device
itself and only needs memory mapping, vCPU state, VM exits and interrupt injection.

VZ uses `hv_vcpu_run_until`, not `hv_vcpu_run`: the live trap log shows `thread 1 vcpu_run_until` with
arg `0xffffffffffffffff` (`HV_DEADLINE_FOREVER`) after every exit. (`hv_vcpu_run` has no deadline
argument, so it cannot be "called with FOREVER".) VZ therefore does not depend on the preemption
timer, but the `run_until` path is on its hot path today. A finite deadline is clamped onto the
core's 10 ms slice and reported as VMX exit reason 52; VZ never asks for one.

## Historical baseline (0.2.0, before the 0.3 fixes)

```
hv_vm_create(HV_VM_ACCEL_APIC)                       HV_UNSUPPORTED
hv_vm_create twice in one task                       HV_BUSY
vCPUs created in one VM (per-thread)                 16 of 64

hv_vm_create(HV_VM_DEFAULT)                          ok
hv_vm_map (1 MiB, R|W|X)                             ok
hv_vm_map over an existing mapping                   HV_BUSY
hv_vm_map unaligned user address                     HV_BAD_ARGUMENT
hv_vm_protect                                        ok
hv_vm_sync_tsc                                       ok
hv_vm_space_create                                   HV_UNSUPPORTED

hv_vcpu_create                                       ok
hv_vcpu_read_register(RIP)                           ok
hv_vcpu_write_msr(LSTAR)                             ok
hv_vcpu_read_msr(LSTAR)                              ok
hv_vcpu_enable_native_msr(FS_BASE)                   ok
hv_vcpu_set_msr_access(FS_BASE, off)                 ok
hv_vcpu_read_fpstate                                 ok
hv_vcpu_invalidate_tlb                               ok
hv_vcpu_inject_extint                                HV_UNSUPPORTED
hv_vcpu_vmx_status                                   HV_ERROR
hv_vcpu_exit_info                                    HV_ERROR

hv_vcpu_run (guest executes HLT)                     ok, exit 12
hv_vcpu_run_until(past deadline)                     ok, ~10 ms, exit 1
hv_vcpu_run_until(FOREVER) + interrupt               ok, ~10 ms, exit 1

hv_vcpu_get_exec_time                                ok
hv_vcpu_get_idle_time                                ok
  (exec / idle)                                      0 ns / 0 ns
hv_vcpu_apic_read(0x80)                              HV_UNSUPPORTED
hv_vcpu_apic_write(0x80)                             HV_UNSUPPORTED
hv_vm_lapic_set_intr(0x20)                           HV_UNSUPPORTED
hv_vm_lapic_msi                                      HV_UNSUPPORTED
hv_vm_ioapic_read                                    HV_UNSUPPORTED
hv_vm_ioapic_write                                   HV_UNSUPPORTED
hv_vm_ioapic_assert_irq(0)                           HV_UNSUPPORTED
hv_vm_ioapic_deassert_irq(0)                         HV_UNSUPPORTED
hv_vm_add_pio_notifier(0x3f8)                        HV_UNSUPPORTED
hv_vm_remove_pio_notifier(0x3f8)                     HV_UNSUPPORTED
```

Two answers in that baseline are the visible symptoms of the gaps fixed in this branch:

- `16 of 64`: the front end reserved 64 slices but the core had `fVcpus[16]`. VZ allows up to 64
  vCPUs (`VZVirtualMachineConfiguration.maximumAllowedCPUCount`), so a large VM could not start.
- `run_until(past deadline)` took ~10 ms and reported exit 1: the deadline was ignored and the
  core's 10 ms slice was the only limit. It should return at once with exit 52 (VMX preemption
  timer expired). `run_until(FOREVER)` ending at ~10 ms with exit 1 is the same slice, this time
  reported as an external interrupt — the probe's kick is scheduled 100 ms out, so the slice wins.

## The API matrix

| API | AMDHV | Notes |
| --- | --- | --- |
| `hv_vm_create` | yes | one VM per task; `HV_VM_ACCEL_APIC` needs boot-arg `amdhv_apic=1`, otherwise `HV_UNSUPPORTED`; reserved option bits are ignored; `HV_VM_SPECIFY_MITIGATIONS` with any `HV_VM_MITIGATION_*_ENABLE` bit is `HV_UNSUPPORTED` (AMD SVM cannot enable Intel's per-VM mitigations; specifying none is accepted) |
| `hv_vm_destroy` | yes | refused while a vCPU or a trap still holds the VM; a live vCPU makes the client answer `HV_ERROR`, and the call succeeds after the last `hv_vcpu_destroy` |
| `hv_vm_map` / `unmap` / `protect` | yes | map/protect require 4 KiB-aligned ranges; no single-map-size or total-memory cap, as in AppleHV (`hv_capability` exposes only vCPU/address-space maxima, no memory capability). Registration is lazy: `hv_vm_map` wires nothing, each 2 MiB chunk is prepared and installed on the first guest fault inside it, so untouched guest RAM costs the host nothing. Unmap accepts sub-page ranges and rounds them to page boundaries |
| `hv_vm_sync_tsc` | yes | handed to vCPUs created later too |
| `hv_vm_space_create` / `map_space` / `protect_space` / `unmap_space` / `space_destroy` | yes | up to 64 extra address spaces, each with its own NPT root; `space_destroy` answers `HV_BUSY` while a vCPU is bound to it |
| `hv_vm_add_pio_notifier` / `remove` | yes | xnu `hv_io_notifier_grp_*`; a matching guest `OUT` sends an `hv_ion_message_t` and suppresses the exit; the client needs a send right on the port |
| `hv_vm_atpic_*` / `hv_vm_ioapic_*` / `hv_vm_lapic_*` | opt-in | task trap 10 (`tIntCtl`) with `amdhv_apic=1`; see [In-kernel APIC work](#in-kernel-apic-work-phase-3-in-progress) |
| `hv_vcpu_create` / `destroy` | yes | one vCPU per thread, up to 64 |
| `hv_vcpu_read/write_register` | yes | through the shared page, no trap |
| `hv_vcpu_read/write_msr` | yes | MSR cache plus native/managed lists |
| `hv_vcpu_enable_native_msr` / `set_msr_access` | yes | |
| `hv_vcpu_read/write_fpstate` | yes | XSAVE, XCR0 |
| `hv_vcpu_flush` | n/a | deprecated by Apple, always `HV_UNSUPPORTED` |
| `hv_vcpu_invalidate_tlb` | yes | schedules a TLB flush for that vCPU's next entry |
| `hv_vcpu_set_space` | yes | rebinds the vCPU's VMCB `nCR3` and flushes its ASID on the next entry |
| `hv_vcpu_run` | yes | blocks until a VM exit; 10 ms host slice |
| `hv_vcpu_run_until` | yes | finite deadline folded into the slice, reported as exit 52 |
| `hv_vcpu_interrupt` | yes | IPI to the CPU in the guest |
| `hv_vcpu_inject_extint` | partial | thread trap 13 sub-op 0 carries no vector; with `amdhv_apic=1` it delivers the 8259A model's pending vector into the LAPIC IRR |
| `hv_vcpu_apic_*` | yes (opt-in) | thread trap 13 wire format decoded live (sub-op byte, arg16 offset/ctrls/flavor, 32-bit value crossing w0/w1): get/put state, read and write are real LAPIC register accesses; `apic_ctrl` stores the flags (`IOAPIC_EOI` converts EOI to a run exit); `trigger_lvt(TIMER)` raises the LVT timer interrupt; LSC stays an accepted no-op (no AMD equivalent); requires `amdhv_apic=1` |
| `hv_vcpu_get_exec_time` | yes | ro page offset 0, updated after every run |
| `hv_vcpu_get_idle_time` | yes | ro page offset 8; cumulative HLT idle time (halt exit until the client runs the vCPU again) |
| `hv_vcpu_exit_info` | yes (opt-in APIC) | framework reads the ro page at `+0x20`; the front end publishes `HV_VM_EXITINFO_*` on matching in-kernel APIC events and clears it every run |
| `hv_vcpu_vmx_status` | `HV_ERROR` | ro page `+0x30` stays 0, i.e. "no extra information", as on Apple |
| `hv_vmx_read_capability` | yes | the VMX capability words VZ/QEMU build their controls from. `HV_VMX_CAP_PREEMPTION_TIMER` (32) is a valid index and reads 0: there is no guest-programmable preemption timer (run deadlines are enforced host-side); indices 17–31 and 33+ are `HV_BAD_ARGUMENT`, as in the framework's own validation |
| `hv_vmx_vcpu_read/write_vmcs` | yes | the VMCS shadow in `VmcsState.hpp` |
| `hv_vcpu_set_tsc_relative` | yes | applied on the next run as `commpage(adjust - base) + relative` (`TscOffset.hpp`) |
| `hv_vmx_vcpu_read/write_shadow_vmcs` / `set_shadow_access` | yes (client-side) | values round-trip in the framework's area; SVM has no shadow VMCS for the core |

## Full public API matrix, measured on 0.2.0

The older probe walked client paths and left nine SDK names unmeasured. `amdhv-probe --matrix` now
calls all 79 exported x86 functions once with benign arguments in a fresh task and prints each
answer. Run it with:

```bash
build/amdhv-probe --matrix
```

Measured on an AMD Ryzen 5 3600, macOS 15.8.3, SDK macOS 15, with the Phase 1 kext loaded
(com.amdhv.AMDHV 0.2.0, UUID `D7CA29BF-7FA7-3C02-89EA-C22F24539562`). Clock and TSC-offset numbers
change per run:

```
Public x86 Hypervisor.framework API matrix (SDK macOS 15)
  hv_vm_create                                         ok
  hv_vm_space_create                                   ok
  hv_capability                                        ok
    (hv_capability value)                              VCPUMAX=64
  hv_vm_map                                            ok
  hv_vm_protect                                        ok
  hv_vm_map_space                                      ok
  hv_vm_protect_space                                  ok
  hv_vm_unmap_space                                    ok
  hv_vm_unmap                                          ok
  hv_vm_sync_tsc                                       ok
  hv_tsc_clock                                         73091529535968 (uint64_t, not hv_return_t)
  hv_vm_add_pio_notifier                               HV_UNSUPPORTED
  hv_vm_remove_pio_notifier                            HV_UNSUPPORTED
  hv_vcpu_create                                       ok
  hv_vcpu_set_space                                    ok
  hv_vm_space_destroy                                  ok
  hv_vcpu_read_register                                ok
  hv_vcpu_write_register                               ok
  hv_vcpu_read_fpstate                                 ok
  hv_vcpu_write_fpstate                                ok
  hv_vcpu_enable_native_msr                            ok
  hv_vcpu_enable_managed_msr                           ok
  hv_vcpu_set_msr_access                               ok
  hv_vcpu_write_msr                                    ok
  hv_vcpu_read_msr                                     ok
  hv_vcpu_flush                                        HV_UNSUPPORTED
  hv_vcpu_invalidate_tlb                               ok
  hv_vcpu_interrupt                                    ok
  hv_vcpu_set_tsc_relative                             ok
    (set_tsc_relative effect)                          wired (offset 0xffffff7b5757b459 -> 0x1000)
  hv_vcpu_run                                          ok
  hv_vcpu_run_until                                    ok
  hv_vcpu_get_exec_time                                ok
  hv_vcpu_get_idle_time                                ok
  hv_vcpu_vmx_status                                   HV_ERROR
  hv_vcpu_exit_info                                    HV_ERROR
  hv_vm_lapic_set_intr                                 HV_UNSUPPORTED
  hv_vm_lapic_msi                                      HV_UNSUPPORTED
  hv_vm_ioapic_assert_irq                              HV_UNSUPPORTED
  hv_vm_ioapic_deassert_irq                            HV_UNSUPPORTED
  hv_vm_ioapic_pulse_irq                               HV_UNSUPPORTED
  hv_vm_ioapic_read                                    HV_UNSUPPORTED
  hv_vm_ioapic_write                                   HV_UNSUPPORTED
  hv_vm_ioapic_get_state                               HV_UNSUPPORTED
  hv_vm_ioapic_put_state                               HV_UNSUPPORTED
  hv_vm_send_ioapic_intr                               HV_UNSUPPORTED
  hv_vm_atpic_assert_irq                               HV_UNSUPPORTED
  hv_vm_atpic_deassert_irq                             HV_UNSUPPORTED
  hv_vm_atpic_port_read                                HV_UNSUPPORTED
  hv_vm_atpic_port_write                               HV_UNSUPPORTED
  hv_vm_atpic_get_state                                HV_UNSUPPORTED
  hv_vm_atpic_put_state                                HV_UNSUPPORTED
  hv_vm_set_apic_bus_freq                              HV_UNSUPPORTED
  hv_vcpu_inject_extint                                HV_UNSUPPORTED
  hv_vcpu_apic_read                                    HV_UNSUPPORTED
  hv_vcpu_apic_write                                   HV_UNSUPPORTED
  hv_vcpu_apic_get_state                               HV_UNSUPPORTED
  hv_vcpu_apic_put_state                               HV_UNSUPPORTED
  hv_vcpu_exit_init_ap                                 HV_ERROR
  hv_vcpu_exit_startup_ap                              HV_ERROR
  hv_vcpu_exit_ioapic_eoi                              HV_ERROR
  hv_vcpu_exit_apic_access_read                        HV_ERROR
  hv_vcpu_exit_inject_excp                             HV_ERROR
  hv_vcpu_apic_lsc_enter_r32                           HV_UNSUPPORTED
  hv_vcpu_apic_lsc_enter_imm32                         HV_UNSUPPORTED
  hv_vcpu_apic_lsc_invalidate                          HV_UNSUPPORTED
  hv_vcpu_apic_ctrl                                    HV_UNSUPPORTED
  hv_vcpu_apic_trigger_lvt                             HV_UNSUPPORTED
  hv_vmx_vcpu_read_vmcs                                ok
  hv_vmx_vcpu_write_vmcs                               ok
  hv_vmx_vcpu_get_cap_write_vmcs                       ok
  hv_vmx_vcpu_read_shadow_vmcs                         ok
  hv_vmx_vcpu_write_shadow_vmcs                        ok
    (shadow VMCS round-trip)                           wired (read-back 0x1234)
  hv_vmx_vcpu_set_shadow_access                        ok
  hv_vmx_read_capability                               ok
  hv_vmx_get_msr_info                                  ok
    (msr_info value)                                   0
  hv_vmx_vcpu_set_apic_address                         ok
  hv_vmx_vcpu_set_apic_address_space                   ok
  hv_vcpu_destroy                                      ok
  hv_vm_destroy                                        ok
  public API functions observed                        79 of 79
```

Three `ok` answers need a careful reading before they become a compatibility claim:

- `hv_vcpu_set_tsc_relative` now works: the framework writes the relative value to `rw+0xc78` and
  sets flag `0x100`, and the front end folds in the commpage delta before loading the VMCB offset.
  The probe reads `0x1000` after the guest run, replacing the previous baseline from `hv_vm_sync_tsc`.
- `hv_vmx_vcpu_read/write_shadow_vmcs` store and return the value in the framework's client-side
  area (the 0x1234 round-trip proves that), but SVM has no shadow VMCS for the core to consume.
  `hv_vmx_vcpu_set_shadow_access` now answers `ok` as a no-op from thread trap 8, consistent with
  them.
- `hv_vmx_vcpu_set_apic_address_space` is a no-op success, like the already documented
  `hv_vmx_vcpu_set_apic_address`: the core keeps the TPR in `V_TPR` and never reads that page.

`hv_capability` reports `VCPUMAX=64`, matching `AMDHV_MAX_VCPUS_PER_VM`; `hv_tsc_clock` returns a
monotonic value; `hv_vmx_get_msr_info` answers 0 for the Intel-only `IA32_ARCH_CAPABILITIES` info
field. `hv_vcpu_vmx_status` answers `HV_ERROR` because ro page `+0x30` stays 0, as on Apple. The
exit-info helpers are framework decoders of a payload at ro `+0x20` (code), `+0x48` (event-dependent
union: qword target bitmap for INIT/SIPI, dword read value for `APIC_ACCESS_READ`, byte vector for
EOI/`INJECT_EXCP`), `+0x49` (`valid`, only for `INJECT_EXCP`), `+0x4c` (error code) and `+0x50`
(startup RIP/restart flag). Without a matching in-kernel APIC event all six answer `HV_ERROR`.
On the 2026-12-25 reloaded kext (UUID `C10A2BD6`), `--exitinfo` confirmed all six helpers answer
`HV_ERROR` with no event; `--exitinfo-mmio` returned code 7 with value `0x10000` and code 4 with
`vec=0x30`; `--exitinfo-init` returned code 2 with bitmap `0x1000`, then code 3 with bitmap
`0x1000` and RIP `0x8000`; and `--exitinfo-gp` returned code 5, vector `0xd`, `valid=1`, err 0,
restart 0. The encoder was fixed in the same tree (the old one wrote the bitmap at `+0x28` and
clobbered `+0x49` for non-`INJECT_EXCP` events); `tests/exitinfo_test.cpp` covers the wire layout,
including a read value `0x10100` whose second byte is nonzero.

## Capability words follow the implementation

`hv_vmx_read_capability` no longer returns a fixed copy of an Intel Mac's words. `kext/Source/vmcs/VmcsCaps.hpp`
derives each control word from what the kext actually implements, so a client that canonicalises its
controls through `cap2ctrl` (QEMU, the Android emulator, the smoke test) cannot ask for a feature that
would only be shadowed:

| word | offered now | no longer offered |
| --- | --- | --- |
| pin-based | external-interrupt and NMI exiting | virtual NMIs, preemption timer, posted interrupts |
| primary | TSC offsetting, HLT/INVLPG/MWAIT/RDPMC/RDTSC, CR3/CR8 exiting, MOV-DR, I/O exiting, MONITOR/PAUSE, NMI-window, secondary controls, TPR shadow (switch permitting) | I/O bitmaps, MSR bitmaps, monitor trap flag |
| secondary | EPT/NPT, RDTSCP, WBINVD exiting, unrestricted guest, INVPCID | VPID, virtual APIC/x2APIC, virtual-interrupt delivery, PLE, PML, #VE, TSC scaling, ... |
| EPT/VPID | 4-level walk, WB memory | execute-only, 2 MiB/1 GiB leaves, INVEPT, A/D bits |

Virtual NMIs, I/O bitmaps, MSR bitmaps and VPID are still **accepted** as compatibility no-ops (the old
table advertised them, and VirtualBox/QEMU may write them directly), but they are not advertised. A
control write with any other unadvertised bit is refused by `VmcsState::write()` and logged by the front
end instead of being silently stored; `tests/vmcs_state_test.cpp` covers both the words and the refusal.
NMI-window exiting stays advertised because `Frontend.cpp` answers it immediately.

### Guest CPUID feature exposure

The front end filters the client's CPUID answer before re-entering the guest
(`kext/Source/policy/CpuidPolicy.hpp`, host-tested by `tests/cpuid_policy_test.cpp`):

- CPUID leaf 7 subleaf 0 ECX clears PKU (`bit 3`) and OSPKE (`bit 4`) because macOS never enables
  PKRU in XCR0.
- CPUID Fn8000_0007 EDX clears `TscRateMsr` (`bit 27`) because the core has no guest TSC scaling.
- CPUID Fn8000_000A EDX is intersected with AMDHV's SVM whitelist (`NP`, `NRIPS`, `VMCB_CLEAN`,
  `FLUSH_BY_ASID`, `DECODE_ASSISTS`, `PAUSE_FILTER`, `PAUSE_THRESH`); `LBRV`, `SVML`, `TSCRATE`,
  `AVIC`, `vVMSAVE/VMLOAD`, `VGIF` and reserved bits are hidden. Other leaves are unchanged.

Live-validated on 2026-12-25 via `amdhv-probe --cpuid-mask`: leaf 7.0 ECX answered `0xffffffe7`,
leaf 7.1 stayed all-ones, Fn8000_0007 EDX answered `0xf7ffffff`, Fn8000_000A EDX answered
`0x14e9`, and Fn8000_0008 stayed all-ones.

### Verified with 0.1.2

The rebuilt kext was installed to the EFI partition and loaded after a reboot on 2026-11-22:

- `make test`: all host tests pass, including the new capability and control-rejection checks.
- `amdhv-smoke`: `PASS: a VMM written against the public Hypervisor.framework API works`.
- `amdhv-probe`: `64 of 64` vCPUs, `run_until(past deadline)` returns in microseconds with exit 52,
  and exec time is non-zero.
- Android emulator 37.3.10: the Android 17 AVD boots to the launcher; ADB, input and network work.
- VirtualBox 7.2.22: a Lubuntu 24.04 live guest (2 vCPU, 2 GiB) reaches the installer with NAT
  connected; pausing the VM stops the AMDHV exit counter and resuming restarts it.
- `vmInvalidExits` and `assertFailures` stayed 0 and no new panic log was written.

## What changed in 0.3.x

- `AMDHV_MAX_VCPUS_PER_VM` is 64, matching the 64 slices the front end already reserves and the
  VZ maximum. After a reboot the probe prints `64 of 64`.
- `hv_vcpu_run_until` carries a deadline into `runEx`/`run`. The core clamps it onto its 10 ms
  slice (`RunDeadline.hpp`, covered by `tests/run_deadline_test.cpp`) and reports a deadline-driven
  return as VMX exit reason 52. A past deadline returns without entering the guest. VZ exercises
  the `HV_DEADLINE_FOREVER` branch of this path on every run (see the trap table above). The probe
  now reports `run_until(past deadline)` in microseconds with exit 52.
- `hv_vcpu_get_exec_time` is real: the core accumulates the time spent inside VMRUN and the front
  end copies it to ro page offset 0 after every run. `hv_vcpu_get_idle_time` (offset 8) accumulates
  each halt interval from the HLT exit until the client runs the vCPU again; `amdhv-probe --idle`
  verifies it grows across a 250 ms halt.

All three are built, installed and host-tested. Run `build/amdhv-probe` and compare with the
baseline above: the vCPU count, the `run_until(past deadline)` line and the exec/idle line changed;
everything else should still match.

## Guest compatibility seen on this host

Hypervisor.framework clients other than VZ were also exercised on an AMD Ryzen 5 3600 host with
the 0.1.x kext loaded:

| guest | client | result |
| --- | --- | --- |
| Windows 10 (64-bit), 4 vCPU, 8 GiB | VirtualBox 7.2.22 | boots to desktop; Task Manager reports 4 vCPUs and uptime advances |
| Lubuntu 24.04 live, 2 vCPU, 2 GiB | VirtualBox 7.2.22 | reaches the installer; NAT connected; pause/resume stops and restarts the exit counter (0.1.2) |
| Android 17 AVD (`Medium_Phone_API_37.0`) | Android Studio emulator 37.3.10 | boots to launcher; ADB online, input, UI and network work (re-checked on 0.1.2) |
| LinuxKit / Docker Desktop | VZ | works; engine starts and containers serve traffic |
| Lubuntu 24.04, 4 vCPU, QEMU `tsc=reliable` | QEMU 11.1.3 `-accel hvf` | boots to login prompt |
| Windows 10 and 11 | QEMU 11.1.3 `-accel hvf` | OVMF, `BOOTX64.EFI` and `cdboot.efi` load and Windows Setup starts; a missed CD boot-key press falls through to PXE, and Win11 needs the `LabConfig` requirements bypass |

On the 2026-12-25 0.7.4 retest, Kiri 0.3.4 (VZ) and QEMU 11.1.4 `-accel hvf` (CirrOS 0.6.1)
passed; see [CLIENTS.md](CLIENTS.md) and
[SHIPPING.md §7](SHIPPING.md#7-client-retest-history).

The VirtualBox and Android results are not guesses from a window being open: `com.amdhv.AMDHV`'s
`vmExits` counter stops increasing while the VirtualBox VM is paused or the emulator process is
suspended, and resumes when each is allowed to run. No other VBox kernel extension is loaded, and
`vmInvalidExits` and `assertFailures` stayed at zero. So Windows and Android do run through
HVF/AMDHV. The QEMU symptom was an OVMF CD boot-key timeout (VM falls through to PXE), plus the
Windows 11 installer's TPM/Secure Boot gate — not a missing capability in this kext. HVF here also
rejects `-machine q35,smm=on` (`System Management Mode not supported by this hypervisor`), so the
standard Secure Boot OVMF path is unavailable. See [QEMU.md](QEMU.md). The QEMU attempts produced no
host panic either.

### Support status

None of these clients is officially supported by this project. See the
[client index](CLIENTS.md) for the per-client status, guides and the shared verification method.

QEMU's TPM device setup additionally needs the sub-page `hv_vm_unmap` rounding fixed
(commit `356d903`); without it QEMU aborts with `HV_BAD_ARGUMENT` before the guest starts.

## In-kernel APIC work (Phase 3, in progress)

The 34 refused calls are not all blocked in the kext: with a default VM, Apple's framework answers
most of them in userspace before any trap is reached. A follow-log capture of `amdhv-probe --matrix`
shows only `hv_vm_lapic_msi` reaching task trap 11; the gate is `hv_vm_create(HV_VM_ACCEL_APIC)`,
which is now open with boot-arg `amdhv_apic=1` (below).

The first slice added a host-testable register model (`kext/Source/arch/ApicState.hpp`,
`tests/apic_test.cpp`) whose LAPIC/IOAPIC/8259A layouts match the SDK state structs byte for byte.
`tVmCreate` accepts `HV_VM_ACCEL_APIC` with boot-arg `amdhv_apic=1`; on the rebooted host that made
the call return `ok`, and `amdhv-probe --apic` exercised all 32 APIC calls under such a VM.

A trap-log capture decoded task trap 10's op codes (`0x6a`–`0x7a` for LAPIC/IOAPIC/AT-PIC and bus
frequency) and task 11's `(data << 32) | addr` MSI argument. Task traps 10/11 are wired to the
register model, and thread trap 13's sub-ops are decoded from the live-captured bit-stream encoding
(read/write are real register accesses, ctrl/trigger_lvt act on the model, LSC stays an accepted
no-op). On the installed kext, `--apic` shows **27 `ok`** answers out of 32 calls; the five
event-specific `hv_vcpu_exit_*` helpers it probes answer `HV_ERROR` without an exit-info event.
The front end now publishes
`HV_VM_EXITINFO_*` in the ro page, and on the 2026-12-25 reloaded kext the exit-info probes
live-validated `exit_info` empty defaults, `init_ap`, `startup_ap`, `ioapic_eoi`, `apic_access_read`
and `inject_excp`; `--apic-mmio-paging` also live-validated the paging/DecodeAssists MMIO path.
IOAPIC get/put state used the wrong word of the arg block; the fix is live-verified (both calls
answer `ok`).

The guest path is now live-verified with `amdhv-probe --apic-run`: a real-mode guest with an IVT entry
for vector `0x30` and an IOAPIC redirect from IRQ0 exits with RIP `0x1200` (the handler), not the
entry HLT at `0x1000`. The trap log shows `pending=48` for that run. The fix that made it work was
the `hv_ioapic_state_ext_t` layout: state starts at offset `+8`, not `+4`; the 4-byte shift made the
mask bit appear set. `offsetof` on the macOS 15 SDK gives `ioapic=8`, `apic=8`, `atpic=4`.

The exit helpers never reach a trap: the framework decodes the `HV_VM_EXITINFO_*` payload written
into the ro page. With no event all six answer `HV_ERROR`; `exit_info`, `apic_access_read`,
`ioapic_eoi`, `init_ap`, `startup_ap` and `inject_excp` were live-verified on the 2026-12-25
reloaded kext. LAPIC
`get_state`/`put_state` use the SDK layout (state at `+8`) and are real; `hv_vcpu_apic_read`/`write`
decode the live-captured bit-stream encoding (sub-op byte, arg16 offset, 32-bit value crossing two
words, result pointer at bit 72) and are real LAPIC register accesses on opt-in VMs. An earlier
get_state version caused an SMAP panic by copying straight to a user pointer; the current code uses
`copyout`/`copyin` through a kernel buffer. Guest-visible routing is exercised only for the
8259A/IOAPIC → LAPIC IRR path above. The exit-info encoder fix (union at `+0x48`, `valid` at `+0x49`
only for `INJECT_EXCP`) and `--exitinfo-init`/`--exitinfo-gp`/`--apic-mmio-paging` passed live after
the 2026-12-25 reload; see [APIC_PENDING.md](APIC_PENDING.md).

Limited to the 8259A/IOAPIC → LAPIC IRR path. See [APIC_PENDING.md](APIC_PENDING.md) for the
decoded wire format and the verified results.

## A framework quirk worth knowing

Calling `hv_vm_create` a second time in one task answers `HV_BUSY` (correct), but then
`hv_vm_destroy` aborts the process inside `hv_vmx_vm_destroy` (`malloc_zone_error`, SIGABRT). The
kext is not involved: Apple's userspace framework corrupts its own heap on the error path. The
probe runs that sequence in a child and exits before destroying, and so should any test that checks
the one-VM-per-task rule.

## Related

- [README](../README.md) — build, install and boot-args.
- [CLIENTS.md](CLIENTS.md) — which clients use this surface.
- [COMPATIBILITY_CHECKLIST.md](COMPATIBILITY_CHECKLIST.md) — evidence and open-work register.
- [APIC_PENDING.md](APIC_PENDING.md) — APIC wire format and remaining gaps.
- [docs index](README.md) — the full documentation map.

## XNU provider ABI audit (2026-12-20)

This section distinguishes the public userspace Hypervisor.framework contract from the
kernel-side provider interface used by AMDHV.

### What was compared

The project-local declaration in `kext/Source/core/HvKextAbi.hpp` was compared with
Apple's `osfmk/kern/hv_support_kext.h` at:

- [xnu-11417.140.69](https://github.com/apple-oss-distributions/xnu/blob/xnu-11417.140.69/osfmk/kern/hv_support_kext.h)
- [xnu-12377.121.6](https://github.com/apple-oss-distributions/xnu/blob/xnu-12377.121.6/osfmk/kern/hv_support_kext.h)

The declarations match for both revisions: `hv_trap_t`, trap type values, the two-field
trap-table structure, the eight callback fields and their order, and the registration,
release, target, and dispatch declarations. In particular, `memory_pressure` remains
the eighth callback slot even though the XNU implementation does not invoke it in the
reviewed source. The existing `tests/hv_kext_abi_test.cpp` checks the callback field
offsets, total size, and trap type values; `tests/hv_support_decode_test.cpp` checks the
recognized x86-64 leaf layouts used by the `hv_get_support` decoder (with or without a
frame-pointer prologue, plus the optional `endbr64` prefix). The `IOT_ANY` change in
`hv_io_notifier.c` between the two tags is internal to typed-port matching and does not
change `hv_ion_t` or the notifier function signatures.

This is a source comparison against two XNU tags, not a guarantee for every macOS build.
The declarations are kernel-provider internals, not a stable public KEXT ABI contract.
The public Hypervisor.framework documentation describes userspace VM/vCPU APIs and
requires the platform's supported virtualization hardware; it does not promise that
third-party KEXTs may replace Apple's provider or that these private declarations remain
binary-compatible. See Apple's [Hypervisor overview](https://developer.apple.com/documentation/Hypervisor)
and [kernel hv_set_traps reference](https://developer.apple.com/documentation/kernel/1507088-hv_set_traps).

### Confirmed lifecycle hazard — unload is not proven safe

The reviewed XNU implementation of `hv_release_traps()` and `hv_release_callbacks()`
takes its internal mutex while clearing the tables/callbacks. However, the trap dispatch
macro and suspend/resume callback paths read and invoke the registered function pointers
without holding that mutex or waiting for in-flight invocations to finish. For example,
`hv_task_trap()` dispatches through the table directly; `hv_suspend()` checks the
enabled flag and then calls the suspend callback directly.

Therefore, releasing the tables/callbacks is not, by itself, a quiescence barrier. A
concurrent kernel path may already have observed a function pointer when AMDHV begins
teardown. The current `gLiveVms` check protects VM-owned resources, but it does not
prove that no trap or lifecycle callback is currently executing or about to enter the
KEXT. The same concern applies to runtime `setMode(0)`, not only system unload.

**Operational limitation:** do not treat successful `hv_release_*` calls or a zero live-VM
count as proof that unloading the KEXT is safe. Until a supported XNU-side quiescence
mechanism or a resident trampoline design is established, native-provider registration
must be considered non-unload-safe. Do not attempt to unload/reload AMDHV after enabling
`amdhv_hv` on a running system. This is a static source-level finding; no race reproduction
or hardware unload stress test has been performed.

### `kern.hv_support` discovery

Apple's XNU source defines `hv_support_available` and implements `hv_get_support()`
as its accessor. The project decodes the RIP-relative load in `hv_get_support()`, then
checks alignment, the current value, the `kern.hv_support` sysctl value, and the value
returned by `hv_get_support()` before writing. It reads both the accessor and sysctl
again after the write and restores the original value if either check fails.

The decoded pointer is checked for integer alignment and membership in XNU's x86_64
kernel/kext virtual-address range before its first dereference. The OID and
`hv_get_support()` read-back checks provide independent value witnesses before and after
the write. These checks reduce risk, but the range test does **not** prove that the target
page is mapped or writable; the decoder still depends on a small set of exact
compiler-generated x86-64 encodings. A different prologue, instruction selection, thunk,
or kernel build causes the feature to fail closed. This remains a version-sensitive
implementation detail, not a supported public API. Keep the write opt-in and retain the
fail-closed behavior.

### Fault-safe access investigation (2026-12-20)

The XNU x86_64 source declares `ml_nofault_copy()` and `ml_validate_nofault()` inside
`#ifdef XNU_KERNEL_PRIVATE` in `osfmk/i386/machine_routines.h`. The corresponding
`osfmk/i386/machine_routines.c` implementation describes `ml_validate_nofault()` as a
kernel-pmap translation check and explicitly says it does not guarantee that the
translation remains valid after the check. `ml_nofault_copy()` likewise assumes valid,
wired translations and does not guarantee they remain valid for the duration of the copy.
It is therefore not a general pinning or write-permission guarantee.

For XNU `xnu-12377.121.6`, neither symbol appears in the reviewed x86_64 KPI export lists
under `config/` (BSDKernel, IOKit, Libkern, MACFramework, Mach, Private, Unsupported, and
Kasan). A declaration in an XNU-private header is not evidence that a third-party KEXT
can link to or safely call the routine. The current investigation therefore does **not**
establish a supported fault-safe read/write primitive for AMDHV. Do not add a local
prototype, resolve the symbol dynamically, or treat a successful address-range check as
a substitute. The `kern.hv_support` pointer dereference/write remains a documented
unresolved risk; keep it opt-in and fail closed when the existing checks do not pass.

AMDHV now logs `kern.osversion` (OS build identifier) and `kern.version` (kernel version/build string)
during front-end startup before provider takeover. These values are diagnostic evidence only; they are
**not** an allowlist and do not make an unreviewed XNU build supported. See
[`XNU_COMPATIBILITY_MATRIX.md`](XNU_COMPATIBILITY_MATRIX.md) for the evidence and approval criteria.

### Follow-up required before claiming broad macOS compatibility

- Define and enforce a supported XNU build/tag range at runtime, rather than assuming
  that two reviewed tags represent every macOS release.
- Capture the running kernel build identifier and compare it against an explicit
  compatibility table before provider takeover.
- Investigate whether a documented IOKit lifecycle mechanism can keep the provider
  resident after registration. Do not add a best-effort in-KEXT reference counter and
  call it safe: it cannot close the dispatch-before-entry window in XNU.
- Test provider registration, suspend/resume, concurrent VM creation/destruction, and
  system shutdown on each supported macOS build and real AMD hardware.
