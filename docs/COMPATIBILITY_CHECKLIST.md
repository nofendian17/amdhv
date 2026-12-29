# AMD SVM ↔ Apple Hypervisor.framework compatibility checklist

Developer quick reference. AMDHV replaces AppleHV as the xnu hypervisor provider so that an
**AMD Ryzen / SVM** CPU can run unmodified Hypervisor.framework clients. This page tells you what is
actually implemented, where an API is answered, and what is deliberately not supported.

**How to use this page.** Start with [§0](#0-read-this-first) for the status vocabulary and the
version the evidence belongs to. Use [§1](#1-hypervisorframework-api-matrix) when a specific
`hv_*` call behaves unexpectedly, [§2](#2-amd-ryzen--svm-feature-matrix) for the AMD-V side,
[§4](#4-limit-register-and-open-work) for known gaps, and [§5](#5-verification-commands-and-recorded-evidence)
for the commands that reproduce each claim. The shorter, client-facing view is
[CAPABILITIES.md](CAPABILITIES.md).

## Contents

- [0. Read this first](#0-read-this-first)
- [1. Hypervisor.framework API matrix](#1-hypervisorframework-api-matrix)
- [2. AMD Ryzen / SVM feature matrix](#2-amd-ryzen--svm-feature-matrix)
- [3. Client compatibility](#3-client-compatibility)
- [4. Limit register and open work](#4-limit-register-and-open-work)
- [5. Verification commands and recorded evidence](#5-verification-commands-and-recorded-evidence)
- [Sources](#sources)

## 0. Read this first

### Verdict by layer

| Layer | Status | Meaning for a developer |
| --- | --- | --- |
| xnu provider ABI | **Source-matched; private/unstable** | The declarations and callback layout match the two reviewed XNU tags. This is not a supported or stable third-party KEXT ABI; no runtime whitelist covers all macOS builds. Dispatch/callback release is not a quiescence barrier (see the P0 lifecycle item below). |
| AMD SVM core on Ryzen | **Yes (subset)** | VMRUN/VMSAVE/VMLOAD, intercepts, NPT 4 KiB, ASID/TLB, clean bits, event injection, TSC and FPU state are real. Full AMD APM Ch.15 is **not** implemented. |
| Hypervisor.framework API used by real clients | **Yes** | VZ, QEMU HVF, VirtualBox and the Android emulator use the implemented subset. |
| Whole public Hypervisor.framework surface | **Partial** | 79 functions are probed and answered; not all are real. APIC is opt-in; PIO notifier and the exit-info page are real. All six exit-info helpers are live-verified, including INIT/SIPI/#GP publication on 2026-12-25. |
| Whole AMD APM Vol.2 Ch.15 / App.B | **No** | AVIC, SEV, NMI virtualization, SMM, nested virtualization, TSC scaling, large NPT leaves, etc. are absent. |

### Status meanings

| Status | Meaning |
| --- | --- |
| **Yes** | Real code path, covered by a host test and/or live probe. |
| **Framework** | Answered by Hypervisor.framework itself (userspace / shared page); no kext trap is involved. |
| **Opt-in** | Real handler exists but is only reachable with boot-arg `amdhv_apic=1`. |
| **No-op** | Returns success but has no VM effect; kept for compatibility. |
| **No** | Stub or unsupported; client sees `HV_UNSUPPORTED` / `HV_ERROR`. |
| **n/a** | Not applicable to the SVM/native-provider design. |

### Versions and evidence

| Item | Value |
| --- | --- |
| Validation host | AMD Ryzen 5 3600, 12 logical CPUs, macOS 15.8.3 (24H241); re-validated on macOS 26.7.3 (Tahoe, SDK 26.5) |
| Validation build | AMDHV 0.2.0, 2026-11-23 run; 0.3.3 runtime checks on 2026-11-26; **0.5.0** on 2026-11-28; **0.6.0** on 2026-12-06 (UUID `56DCF586`); **0.6.2** on 2026-12-09 (UUID `F164CD93`, Apple-parity batch: lazy fault-in, APIC wire decode, vm_create flags, idle time); **0.7.1 tree** on 2026-12-11 (hardening batch: vCPU lifetime pinning, lazy-registration quota, bounds fixes, SDK/XNU parity re-checks, Kiri + edge-case probers); **0.7.4 compatibility batch** on 2026-12-25 (UUID `C10A2BD6`: CPUID masking, exit-info publication/encoder fix, paging APIC MMIO probe; released as **0.7.5** on 2026-12-25); **0.7.5 performance-fix build** on 2026-12-27 (UUID `D4B4726B`: post-wake HLT backoff gate, lock-free TSC fast path, Docker Desktop validation; released as **0.7.6** on 2026-12-27); **0.7.6 LAPIC-NPF fast-path build** on 2026-12-28 (UUID `0A9D9262`: read-lock lazy-range pre-check before the kick-all/write-lock fault-in path, Kiri/VZ validation); **0.7.6 hot-path batch** on 2026-12-29 (UUID `60CD0F8F`: per-CPU stats, TSC_AUX skip, cached VMCS controls, batched dirty-slot writes, Kiri/VZ nginx benchmark; released as **0.7.7** on 2026-12-29); **0.7.6 diagnostic build** on 2026-12-29 (UUID `F9DA9F9B`: exit-reason counters and LAPIC MMIO offset histogram, smoke/probe and 3-run histogram) |
| Current tree | **v0.7.7** (tag `v0.7.7`, 2026-12-29; `Info.plist` fallback 0.7.7, stamped from the latest tag at build time); contains the hot-path batch, the LAPIC-NPF lazy-range pre-check (`kext/Source/policy/LazyLookup.hpp`, `lazyCoversLocked()`, `lazy_lookup_test`), the exit-reason/LAPIC-offset diagnostic counters, the Docker Desktop performance fix (`6e1b42c`, merged in `575356a`), and the 0.7.5 lifecycle/CPUID/exit-info work |
| Performance fix, 2026-12-27 (commit `6e1b42c`) | **Built, installed in EFI, rebooted and live-validated:** `make test` 25/25; loaded kext 0.7.5 UUID `D4B4726B`; `amdhv-smoke` PASS, SVM active 12/12, failure counters all 0. Docker Desktop 4.103.0: engine ready 7.505 s, daemon ready 7.493 s, `docker run -d` 0.78 s, `docker exec true` 0.18-0.32 s, 200x `/bin/true` 0.30-0.33 s, `sleep 2` exec 2.17-2.18 s. S3 wake path covered by host policy tests; live suspend/resume not re-exercised. |
| LAPIC-NPF fast path, 2026-12-28 (in v0.7.7) | **Built, installed in EFI, rebooted and live-validated:** `make test` 26/26 (adds `lazy_lookup_test`); loaded kext 0.7.6 UUID `0A9D9262` matches `build/AMDHV.kext`; symbol check 404/404; `sysctl kern.hv_support=1`; `amdhv-smoke` PASS; `amdhv-probe --matrix` 79/79; `vmInvalidExits`/`assertFailures`/`enableFailures`/`vmFpuMismatches` 0. Kiri 0.3.4 (VZ) 200x `/bin/true`: median 0.17 s over 15 settled runs vs 0.18 s baseline; `vmRuns` +3.1-3.5k vs +29.6k, `vmLapicMmioNpf` +2.3-2.6k vs +8.8k; 5 s idle `vmRuns` ~680/s vs ~59k/s. |
| Hot-path batch, 2026-12-29 (in v0.7.7) | **Built, installed in EFI, rebooted and live-validated:** `make test` 29/29 (adds `stats_test`, `tsc_aux_policy_test`, `run_field_layout_test`); loaded kext 0.7.6 UUID `60CD0F8F`; symbol check 404/404; `kern.hv_support=1`; `amdhv-smoke` PASS; `amdhv-probe --matrix` 79/79; failure counters 0. Per-CPU stats, TSC_AUX skip, cached VMCS controls, batched dirty-slot writes, constant run-output valid masks. Kiri nginx 1.26.2 `--no-cache` build: 6 runs, median 43.05 s (prior UUID `0A9D9262`: 47.23 s, inside noise); per-build median `vmExits` +1.11M vs +2.16M before. Diagnostic UUID `F9DA9F9B`: smoke/probe PASS, 3-run histogram dominated by offsets `0x080-0x0BF`, `0x300-0x33F`, `0x380-0x3BF` (~88% already handled by the opt-in in-kernel APIC); `amdhv_apic=0` default unchanged. |
| Earlier audit snapshot, 2026-12-25 (lifecycle build `3713dea`) | Host kernel `xnu-12377.161.15.701.48~2/RELEASE_X86_64` (`25G342`, Darwin 25.6.0); no public XNU tag matches it (GitHub 404). Binary-level evidence: 404/404 imports resolve, `_hv_get_support` disassembly matches the decoder; host tests 24/24. After reboot: kext `com.amdhv.AMDHV` 0.7.4 loaded (`282B1208-42E0-3593-A343-666569A58445`), `kern.hv_support=1`, `amdhv-info hv status` registered/mode 1/sysctl replaced, `amdhv-smoke` PASS, failure counters all 0. Provider headers compared with `xnu-11417.140.69` and `xnu-12377.121.6`. |
| Compatibility batch, 2026-12-25 (commit `5179156`) | **Built, installed in EFI, rebooted and live-validated:** `make test` 25/25; loaded kext 0.7.4 UUID `C10A2BD6` matches the built artifact. Live PASS: `--cpuid-mask`, `--exitinfo`, `--exitinfo-mmio`, `--exitinfo-init`, `--exitinfo-gp`, `--apic-mmio`, `--apic-mmio-paging`, `--matrix` 79/79, `--apic-inject`, `--apic-run`, `--pio-notifier`, `amdhv-smoke`; failure counters 0. Guest CPUID masking confirmed live (leaf 7.0 ECX `0xffffffe7`, Fn8000_0007 EDX `0xf7ffffff`, Fn8000_000A EDX `0x14e9`, unrelated leaves unchanged). |
| Host tests | `make test` → **29/29** (lifetime fix added `vm_target_policy_test`; API/ABI hardening added `hv_api_constants_test`/`hv_kext_abi_test`; PIO notifier added `ion_test`, exit-info added `exitinfo_test`; hardening batch added `rip_advance_test`; compatibility batch added `cpuid_policy_test` and expanded `exitinfo_test`; performance fix added post-wake HLT and lock-free TSC cases to `sleep_policy_test`/`tsc_offset_test`; LAPIC-NPF fast path added `lazy_lookup_test`; hot-path batch added `stats_test`, `tsc_aux_policy_test`, `run_field_layout_test`) |
| Kext build | `make kext tools` → release build in `build/AMDHV.kext` (stamped 0.7.7, UUID `E7532821`); loaded diagnostic build UUID `F9DA9F9B` after reboot on 2026-12-29; 404/404 imports resolve |
| Historical figures | `18 tests` / `18/18` (0.2.0), `20/20`–`22/22` (0.3–0.5), `23/23`–`24/24` (0.6 and pre-compatibility 0.7.4) in the records below belong to earlier builds |

`79 of 79` in `amdhv-probe --matrix` means **all 79 calls were probed and answered**, not that all 79
are fully implemented. The tables below make that distinction.

That surface is specifically the **macOS 15.x x86 SDK** — 78 `hv_return_t` declarations in
`Hypervisor.framework/Headers/hv*.h` plus `hv_tsc_clock`. Apple's current online documentation also
lists APIs absent from that SDK (SME/SVE register access, `hv_vm_config_*_ipa_size`,
`hv_vm_allocate`/`hv_vm_deallocate`, `hv_vcpu_get_wait_for_interrupt_time` and the three-argument
`hv_vcpu_invalidate_tlb`), most of them Apple-silicon-only. So "79 of 79" is not a claim about the
whole framework as documented today, and this page does not cover those calls.

The macOS 26.5 (Tahoe) x86 headers are unchanged from 15.4: same functions, constants and layouts.
Only the umbrella header's includes and the `API_UNAVAILABLE(ios, tvos)` annotations changed; the new
26.0 IPA-granule APIs are Apple-silicon-only.

---

## 1. Hypervisor.framework API matrix

The macOS 15.x x86 SDK exports **78 `hv_return_t` functions + `hv_tsc_clock`**. They do not map 1:1
to the 32 trap slots: registers, MSRs, VMCS fields and FP state live in shared pages, so many calls
need no trap at all. Trap slots: **28 real handlers**, **4 logging stubs** (task/thread 14/15 only;
task 8/9 became real PIO-notifier handlers).

"Answered by" values: **Framework** = userspace/shared page; **Shared page** = framework writes a
field the kext reads on the next VMRUN; **Trap** = xnu dispatches to `Frontend.cpp`; **Stub** = logged
and answered `HV_UNSUPPORTED` (mode 2 answers success for debugging only).

### 1.1 VM, address spaces, memory and clock (13)

| API | Status | Answered by | What AMDHV does on Ryzen |
| --- | --- | --- | --- |
| `hv_capability` | **Yes** | Framework | Returns `VCPUMAX=64`; `HV_CAP_ADDRSPACEMAX` also verified as `64` (direct call: `ret=0`, `value=64`). |
| `hv_vm_create` | **Yes** | Trap 0 | Requires the hypervisor entitlement (`HV_DENIED` otherwise); one VM per task; `HV_VM_ACCEL_APIC` (`1<<10`) refused unless `amdhv_apic=1`; reserved option bits are ignored, and `HV_VM_SPECIFY_MITIGATIONS` with any enable bit is `HV_UNSUPPORTED` instead of silently dropped (specifying no mitigations is accepted). |
| `hv_vm_destroy` | **Yes** | Trap 1 | Refused while a vCPU/trap still holds the VM; client sees `HV_ERROR` with a live vCPU. |
| `hv_vm_space_create` | **Yes** | Trap 2 | Up to 64 extra spaces, each with its own NPT root (`SpacePool.hpp`). |
| `hv_vm_space_destroy` | **Yes** | Trap 3 | `HV_BUSY` while a vCPU is bound; unmaps/unpins pages. |
| `hv_vm_map` | **Yes** | Trap 4 | Registers caller pages lazily (2 MiB chunks wired and installed on first guest fault, as AppleHV installs stage-2 entries); 4 KiB aligned; no single-map or total-memory cap (the SDK exposes no memory capability — only `HV_CAP_VCPUMAX`/`HV_CAP_ADDRSPACEMAX`); a chunk that cannot be wired fails from `prepare()`/allocation at fault time. SDK `UEXEC`/`MAXPROT*` flag bits are accepted and ignored. |
| `hv_vm_unmap` | **Yes** | Trap 5 | Accepts sub-page ranges and rounds to page boundaries (needed by QEMU TPM). |
| `hv_vm_protect` | **Yes** | Trap 6 | 4 KiB aligned; W/X imply R; SDK `UEXEC`/`MAXPROT*` flag bits are accepted and ignored. Adding W is refused (`HV_DENIED`) for a range the client mapped read-only: `mapDescriptorLocked()` falls back to a read-only wiring when the buffer cannot be pinned for writing, and re-adding W would let the guest write memory the client itself cannot. |
| `hv_vm_map_space` | **Yes** | Framework → kext | Same as `hv_vm_map` into a named space. |
| `hv_vm_unmap_space` | **Yes** | Framework → kext | Same as `hv_vm_unmap` from a named space. |
| `hv_vm_protect_space` | **Yes** | Framework → kext | Same as `hv_vm_protect` in a named space. |
| `hv_vm_sync_tsc` | **Yes** | Trap 7 | Stores guest TSC value; sets VMCB `tscOffset = tsc - rdtsc()` for all vCPUs. |
| `hv_tsc_clock` | **Yes** | Framework | Abstract clock (`rdtsc + adjust - base`); monotonic value returned to the client. |

### 1.2 vCPU lifecycle and scheduling (10)

| API | Status | Answered by | What AMDHV does on Ryzen |
| --- | --- | --- | --- |
| `hv_vcpu_create` | **Yes** | Trap 12 | One vCPU per thread, up to 64; second create on the same thread → `HV_ERROR`. |
| `hv_vcpu_destroy` | **Yes** | Thread trap 5 | Frees VMCB, host VMCB, bitmaps and FPU areas. |
| `hv_vcpu_set_space` | **Yes** | Thread trap 6 | Rebinds vCPU `nCR3` to the space's NPT root and flushes its ASID. |
| `hv_vcpu_run` | **Yes** | Thread trap 0 | Blocks until VM exit; 10 ms host slice. |
| `hv_vcpu_run_until` | **Yes** | Thread trap 1 | Deadline folded onto the slice; already-expired deadline returns exit 52 without entering guest. |
| `hv_vcpu_interrupt` | **Yes** | Trap 13 | Raises kick flag and sends an IPI to the CPU inside VMRUN. |
| `hv_vcpu_invalidate_tlb` | **Yes** | Thread trap 2 | Schedules ASID-aware flush for the vCPU's next entry. |
| `hv_vcpu_get_exec_time` | **Yes** | Shared page (offset 0) | Updated after every run; no trap. |
| `hv_vcpu_get_idle_time` | **Yes** | Shared page (offset 8) | Cumulative HLT idle time: the front end stamps each HLT exit and counts until the client runs the vCPU again. |
| `hv_vcpu_vmx_status` | **No** | Framework | Read-only page is zero ("no extra information") → `HV_ERROR`, as on Apple. |

### 1.3 Registers, MSRs, FP state and TSC (11)

| API | Status | Answered by | What AMDHV does on Ryzen |
| --- | --- | --- | --- |
| `hv_vcpu_read_register` | **Yes** | Shared page | GPR/segment/CR state from the framework register page. |
| `hv_vcpu_write_register` | **Yes** | Shared page | Written before the next VMRUN; DR0–DR7 go through slot flag `0x40`. |
| `hv_vcpu_read_fpstate` | **Yes** | Shared page | XSAVE area swapped by hand; `vmFpuMismatches` must stay 0. |
| `hv_vcpu_write_fpstate` | **Yes** | Shared page (flag `0x80`) | `setFpu()` applies it on the next run. |
| `hv_vcpu_enable_native_msr` | **Yes** | Thread trap 3/4 | Managed/native MSR lists plus MSR cache; TSC MSR `0x10` stays intercepted and is emulated. |
| `hv_vcpu_enable_managed_msr` | **Yes** | Thread trap 3/4 | Same path; labels corrected in section 7 item 1. |
| `hv_vcpu_set_msr_access` | **Yes** | Thread trap 10 | Toggles MSRPM read/write intercepts. |
| `hv_vcpu_read_msr` | **Yes** | Framework + MSR cache | Native MSRs read from VMCB save area or emulated table. |
| `hv_vcpu_write_msr` | **Yes** | Framework + MSR cache | `WRMSR 10h` emulated against `tscOffset` so a guest cannot move the host TSC. |
| `hv_vcpu_flush` | **No (by design)** | Framework | Returns `HV_UNSUPPORTED`; Apple documents it as deprecated/no-effect. Use `hv_vcpu_invalidate_tlb`. |
| `hv_vcpu_set_tsc_relative` | **Yes** | Shared page flag `0x100` | Guest TSC = `hv_tsc_clock() + relative`; VMCB offset = `(adjust - base) + relative` (`TscOffset.hpp`). |

### 1.4 VMCS and capability (10)

| API | Status | Answered by | What AMDHV does on Ryzen |
| --- | --- | --- | --- |
| `hv_vmx_vcpu_read_vmcs` | **Yes** | Thread trap 7 | Reads the VMCS shadow (`VmcsState.hpp`) that maps Intel encodings to VMCB fields. |
| `hv_vmx_vcpu_write_vmcs` | **Yes** | Framework → shadow | Writes are validated against advertised control words. |
| `hv_vmx_vcpu_get_cap_write_vmcs` | **Yes** | Thread trap 12 | Answers from `VmcsCaps.hpp` capability words. |
| `hv_vmx_vcpu_read_shadow_vmcs` | **Yes** | Framework | Client-side store; SVM has no shadow VMCS in hardware. |
| `hv_vmx_vcpu_write_shadow_vmcs` | **Yes** | Framework | Round-trips the client's value; no core state needed. |
| `hv_vmx_vcpu_set_shadow_access` | **No-op** | Thread trap 8 | Returns success; no shadow VMCS to configure on SVM. |
| `hv_vmx_read_capability` | **Yes** | Framework | Capability words derived from what the kext really implements. |
| `hv_vmx_get_msr_info` | **Yes** | Framework | Returns 0 for Intel-only `IA32_ARCH_CAPABILITIES`. |
| `hv_vmx_vcpu_set_apic_address` | **No-op** | Thread trap 9 | Success; TPR kept in `V_TPR`, APIC page never read. |
| `hv_vmx_vcpu_set_apic_address_space` | **No-op** | Framework | Success; same reasoning as `set_apic_address`. |

### 1.5 APIC family (33) — **opt-in**

Default VM: all APIC calls answer `HV_UNSUPPORTED`. With boot-arg `amdhv_apic=1` (set on the
validation host), `hv_vm_create(HV_VM_ACCEL_APIC)` is accepted. On the reloaded 2026-12-25
compatibility build (UUID `C10A2BD6`), `amdhv-probe --apic` reports **27 ok, 5 `HV_ERROR`** out of
32 APIC calls: the low-byte tag fix makes `hv_vcpu_apic_get_state`/`put_state` work on macOS 15.8.3,
where the state pointer's low byte used to make the old 16-bit match see `0x9003`/`0x9004` instead
of `0x0003`/`0x0004`. With no APIC event all six exit-info helpers answer `HV_ERROR`, as on Apple;
with real APIC events the 2026-12-25 probes verified `--exitinfo-mmio` (read + EOI),
`--exitinfo-init` (INIT + SIPI), `--exitinfo-gp` (#GP) and `--apic-mmio-paging` (read + EOI through
paging/DecodeAssists); see the note below.

| API | Status (default → opt-in) | Answered by | What AMDHV does |
| --- | --- | --- | --- |
| `hv_vm_lapic_set_intr` | `HV_UNSUPPORTED` → **Yes (verified 2026-11-26)** | Trap 10 `0x6a` | Decodes `vcpu` (arg word `a` low half), `vector` (`a` bits 32..39) and trigger (`b` low byte) from the framework's wire format; sets that vCPU's LAPIC IRR. The LAPIC arbiter (AMD APM Vol.2 ch.16) feeds VM-entry event injection; `--apic-inject` reaches the `0x30` handler. |
| `hv_vm_lapic_msi` | `HV_UNSUPPORTED` → **Yes (verified 2026-11-26)** | Trap 11 | Decodes `arg = (data << 32) | addr` as an MSI message (address `31:20 = 0xfee`, destination `19:12`, redirection hint bit 3, logical-mode bit 2; data `7:0` = vector) and sets IRR on the addressed LAPIC(s). Redirection hint or destination `0xff` reaches all vCPUs; logical mode matches each target's LDR/DFR (flat and cluster modes, `logicalDestMatches()`); the IOAPIC `send_ioapic_intr` RTE destination-mode bit selects the same matching. `--apic-inject` reaches the `0x60` handler. |
| `hv_vm_ioapic_assert_irq` | `HV_UNSUPPORTED` → **Yes** | Trap 10 | Real IOAPIC model (`ApicState.hpp`). |
| `hv_vm_ioapic_deassert_irq` | `HV_UNSUPPORTED` → **Yes** | Trap 10 | Real IOAPIC model. |
| `hv_vm_ioapic_pulse_irq` | `HV_UNSUPPORTED` → **Yes** | Trap 10 | Assert + deassert. |
| `hv_vm_ioapic_read` | `HV_UNSUPPORTED` → **Yes** | Trap 10 | Reads IOAPIC register. |
| `hv_vm_ioapic_write` | `HV_UNSUPPORTED` → **Yes** | Trap 10 | Writes IOAPIC register. |
| `hv_vm_ioapic_get_state` | `HV_UNSUPPORTED` → **Yes** | Trap 10 | SDK ext layout, state at `+8` (fixed from `+4`). |
| `hv_vm_ioapic_put_state` | `HV_UNSUPPORTED` → **Yes** | Trap 10 | SDK ext layout, state at `+8`. |
| `hv_vm_send_ioapic_intr` | `HV_UNSUPPORTED` → **Yes (verified 2026-11-26)** | Trap 10 `0x73` | Decodes the IOAPIC redirection table entry Apple passes in arg word `a`: vector `7:0`, mask bit `16`, destination `63:56`. Unmasked entries set IRR on the addressed LAPIC (`0xff` = all vCPUs); `--apic-inject` reaches the `0x50` handler. |
| `hv_vm_atpic_assert_irq` | `HV_UNSUPPORTED` → **Yes** | Trap 10 | Real 8259A model. |
| `hv_vm_atpic_deassert_irq` | `HV_UNSUPPORTED` → **Yes** | Trap 10 | Real 8259A model. |
| `hv_vm_atpic_port_read` | `HV_UNSUPPORTED` → **Yes** | Trap 10 | Reads PIC port/mask. |
| `hv_vm_atpic_port_write` | `HV_UNSUPPORTED` → **Yes** | Trap 10 | Writes PIC port/mask. |
| `hv_vm_atpic_get_state` | `HV_UNSUPPORTED` → **Yes** | Trap 10 | SDK 8259A state layout. |
| `hv_vm_atpic_put_state` | `HV_UNSUPPORTED` → **Yes** | Trap 10 | SDK 8259A state layout. |
| `hv_vm_set_apic_bus_freq` | `HV_UNSUPPORTED` → **Yes (stored)** | Trap 10 | Value (16 MHz–2 GHz window in arg `a`, else `b`) recorded on the VM; no APIC timer runs yet, so it has no timing effect. |
| `hv_vcpu_inject_extint` | `HV_UNSUPPORTED` → **Partial** | Thread trap 13 | The encoding carries no vector (word 0 is 0). With `amdhv_apic=1` the pending 8259A vector is delivered into the LAPIC IRR; otherwise accepted as a no-op. |
| `hv_vcpu_apic_read` | `HV_UNSUPPORTED` → **Yes** | Thread trap 13 | Bit-stream decoded live (sub-op byte, arg16 offset at bits 8–23, result pointer at bit 72): returns the modelled register via `readReg()`. |
| `hv_vcpu_apic_write` | `HV_UNSUPPORTED` → **Yes** | Thread trap 13 | Same encoding; the 32-bit value sits at bits 40–71 crossing w0/w1. Writes apply via `writeReg()`; `no_side_effect` reports read-only/unknown offsets. |
| `hv_vcpu_apic_get_state` | `HV_UNSUPPORTED` → **Yes (0.3.3)** | Thread trap 13 | Real LAPIC state, SDK layout, `copyout` from a kernel buffer; verified after the 2026-11-26 reboot. |
| `hv_vcpu_apic_put_state` | `HV_UNSUPPORTED` → **Yes (0.3.3)** | Thread trap 13 | Real LAPIC state, `copyin` into a kernel buffer; same tag fix, verified after the reboot. |
| `hv_vcpu_exit_info` | **Yes (framework page)** | Framework | Reads `HV_VM_EXITINFO_*` from ro page `+0x20`; the front end clears it every run and publishes it only when the in-kernel APIC handles a matching event. |
| `hv_vcpu_exit_init_ap` | **Yes (live 2026-12-25)** | Framework | ICR INIT write publishes code 2 and the target bitmap at `+0x48` (qword union, not `+0x28`); `--exitinfo-init` returned bitmap `0x1000`. |
| `hv_vcpu_exit_startup_ap` | **Yes (live 2026-12-25)** | Framework | ICR SIPI write publishes code 3, target bitmap at `+0x48` and startup RIP at `+0x50`; `--exitinfo-init` returned bitmap `0x1000` and RIP `0x8000`. |
| `hv_vcpu_exit_ioapic_eoi` | **Yes (live 2026-12-25)** | Framework | LAPIC/IOAPIC EOI write publishes code 4 and the vector at `+0x48`; `--exitinfo-mmio` and `--apic-mmio-paging` both returned `vec=0x30`. |
| `hv_vcpu_exit_apic_access_read` | **Yes (live 2026-12-25)** | Framework | In-kernel APIC MMIO read publishes code 7 and the 32-bit value at `+0x48`; `--exitinfo-mmio` returned `0x10000` and `--apic-mmio-paging` returned `0x55`. |
| `hv_vcpu_exit_inject_excp` | **Yes (live 2026-12-25)** | Framework | A write rejected by `writeReg()` publishes code 5, #GP vector 13 at `+0x48`, `valid=1` at `+0x49`, error code 0 at `+0x4c`, restart 0 at `+0x50`; `--exitinfo-gp` confirmed all fields. |
| `hv_vcpu_apic_lsc_enter_r32` | `HV_UNSUPPORTED` → **No-op** | Thread trap 13 | Decoded and accepted; no deeper effect. |
| `hv_vcpu_apic_lsc_enter_imm32` | `HV_UNSUPPORTED` → **No-op** | Thread trap 13 | Decoded and accepted; no deeper effect. |
| `hv_vcpu_apic_lsc_invalidate` | `HV_UNSUPPORTED` → **No-op** | Thread trap 13 | Decoded and accepted; no deeper effect. |
| `hv_vcpu_apic_ctrl` | `HV_UNSUPPORTED` → **Yes (stored)** | Thread trap 13 | ctrls (arg16) stored in `apic_controls`; `HV_APIC_CTRL_IOAPIC_EOI` converts EOI handling into a run exit. `NO_TIMER` is inherent (no timer runs); `EOI_ICR_TPR`/`GUEST_IDLE` MSR paths are not modelled. |
| `hv_vcpu_apic_trigger_lvt` | `HV_UNSUPPORTED` → **Yes** | Thread trap 13 | flavor arg16 must be TIMER (1), else `HV_BAD_ARGUMENT`; raises the LVT timer vector into IRR when unmasked/fixed. |

Note: the six exit-info helpers are **not** traps — the framework decodes a payload the provider writes
into the vCPU's read-only page. The wire layout was recovered from the framework's own helpers
(code at `+0x20`; `+0x48` is an event-dependent union: qword target bitmap for INIT/SIPI, dword read
value for `APIC_ACCESS_READ`, byte vector for EOI/`INJECT_EXCP`; `+0x49` is `valid` only for
`INJECT_EXCP`; error code `+0x4c`; startup RIP/restart `+0x50`). The older notes that put the bitmap
at `+0x28` were wrong. `amdhv_exitinfo_encode()` in `AMDHVShared.h` now writes that layout, and
`tests/exitinfo_test.cpp` covers the empty default, every event builder and the wire offsets
(including preserving a read value such as `0x10100` whose second byte is nonzero). With no APIC
event all six helpers still answer `HV_ERROR`, as on Apple; ordinary LAPIC/IOAPIC writes and reads
publish no event, and a rejected write publishes `INJECT_EXCP`. `amdhv-probe --exitinfo-mmio`
drives a real guest MOV through the IOAPIC window (CS/DS limit raised to 4 GiB, `66 67 89 05` /
`66 67 8B 05` encodings); on the reloaded 2026-12-25 kext (UUID `C10A2BD6`) it returned code 7
value `0x10000` (the default masked IOAPIC RTE) and code 4 value `0x30`. The same boot passed
`--exitinfo` (all six `HV_ERROR`, code 0), `--exitinfo-init` (code 2 bitmap `0x1000`; code 3
bitmap `0x1000`, RIP `0x8000`), `--exitinfo-gp` (code 5, vector `0xd`, `valid=1`, error 0,
restart 0) and `--apic-mmio-paging` (code 7 value `0x55` at RIP `0x1006`; code 4 vector `0x30` at
RIP `0x1016`). Two older bugs fixed on the way:
`decodeMmio()` now accepts `0x67` (32-bit address prefix) with an 8-byte fetch buffer, and
`VmShared::guestBytes()` adds the intra-page offset that `Npt::lookup()` strips.

### 1.6 PIO notifier (2)

| API | Status | Answered by | What AMDHV does |
| --- | --- | --- | --- |
| `hv_vm_add_pio_notifier` | **Yes (verified 2026-11-26)** | Task 8 | Decodes the five-word block (addr/size/value/port name/flags) and forwards it to xnu's `hv_io_notifier_grp_add()` on the VM's group. A matching guest `OUT` sends an `hv_ion_message_t` and the exit is suppressed. The client must hold a **send right** on the port. |
| `hv_vm_remove_pio_notifier` | **Yes (verified 2026-11-26)** | Task 9 | Same block forwarded to `hv_io_notifier_grp_remove()`; a missing entry answers `HV_ERROR`. |

### 1.7 Notes for API developers

| Topic | Note |
| --- | --- |
| Entitlements | Apple requires `com.apple.security.hypervisor`. AMDHV checks it (and the legacy `com.apple.vm.hypervisor`) in `hv_vm_create` and returns `HV_DENIED` otherwise. The repo tools are signed with the entitlement. |
| `hv_vm_destroy` | Client-visible answer with a live vCPU is `HV_ERROR`, not `HV_BUSY`; call after the last `hv_vcpu_destroy`. |
| Limits | 64 vCPUs (65th → `HV_ERROR`), 64 address spaces (65th → `HV_NO_RESOURCES`). No memory-size cap, as in AppleHV. |
| `HV_CAP_ADDRSPACEMAX` | Verified directly on this host: success, value 64. It is framework-side, not a kext trap. |
| Shared-page helpers | Register/MSR/VMCS/FP queries do not reach the kernel; look at `Frontend.cpp` flag bits (`0x01` slots, `0x04` MSRs, `0x40` DRs, `0x80` FP, `0x100` TSC). |
| Conflicting TSC writers | **Fixed in tree:** `hv_vm_sync_tsc` clears the pending relative flag in each vCPU's rw slice and bumps a VM-wide sync generation. Each vCPU records the generation its VMCB has applied, so a sync that lands before, during or between runs reaches that vCPU on its next run and wins over a stale relative request. `tsc_offset_test` covers the decision. |

---

## 2. AMD Ryzen / SVM feature matrix

### 2.1 Enablement and host state

| Feature | Status | Implementation / developer note |
| --- | --- | --- |
| AMD vendor + SVM CPUID (`8000_0001:ECX[2]`) | **Yes** | `SVM.cpp::probeThisCpu()`. |
| BIOS SVM enabled (`VM_CR.SVMDIS` clear) | **Yes** | `cpuUsable()` refuses a CPU with `SVMDIS`; locked `VM_CR` is reported, never fought. APM §15.30.1: `SVMDIS=1` makes EFER.SVME writes MBZ; `LOCK=1` silently ignores writes to `SVMDIS` (set on this host). |
| `EFER.SVME` on every usable CPU | **Yes** | `enableAction()` / `disableAction()`; `ensureThisCpu()` repairs drift before each VMRUN and reads EFER back after the WRMSR — a CPU that did not take SVME is not counted active (APM §15.30.1) and VMRUN is refused with `-4`. APM §15.4: VMRUN/VMLOAD/VMSAVE/CLGI/STGI #UD when SVME=0. |
| `VM_HSAVE_PA` | **Yes** | `allocHostSave()`: 4 KiB, contiguous, 4 KiB-aligned, below 2^52; `kIOMemoryMapperNone` avoids the boot-time mapper wait. Matches APM §15.30.4 (4 KB block, low 12 bits zero, below max physical address). |
| Late CPUs | **Yes** | `rescan()` enables CPUs that come online after kext start. |
| Self-test | **Yes** | `verifyAll()`; `amdhv-info selftest` → `12 of 12 CPUs ok`. |
| NPT + NRIPS required | **Yes** | VM creation refuses a CPU without both. |
| 64 vCPUs / 64 logical CPUs | **Yes / Partial** | `AMDHV_MAX_VCPUS_PER_VM=64` (Apple API); `AMDHV_MAX_CPUS=64`. The kick IPI uses a 64-bit CPU mask (`mp_cpus_call`), so CPUs 64+ cannot be targeted; raising the limit without replacing that mechanism would silently drop `hv_vcpu_interrupt`. `hv_api_constants_test` pins both limits. |
| GIF discipline | **Yes** | `SvmRun.S`: `CLGI` … `STGI` around VMSAVE/VMLOAD/VMRUN. |
| Host interrupts during VMRUN | **Yes** | `STI` before VMRUN with `V_INTR_MASKING`; `CLI` after exit. |
| S3/S4 with live guest | **Partial** | S3 verified twice on 2026-12-06: Normal Sleep, `sleepEvents`/`wakeEvents` +1, `amdhv-smoke` PASS, failure counters 0. With the suspend-wait fix (`VmRun` blocks inside `hv_vcpu_run` while suspended instead of returning an error the framework treats as fatal), a live Virtualization.framework guest survives S3 — same pid after wake, no crash reports. S4 not tested (`hibernatemode 0`). See `docs/SLEEP_S3.md`. |

### 2.2 VMCB, memory and guest state

| Feature | Status | Implementation / developer note |
| --- | --- | --- |
| VMCB layout (App.B) | **Yes** | `VMCB.hpp` static_asserts: intercept words `000/004/008/00C`, clean `0xC0`, nRIP `0xC8`, insn bytes `0xD0`. Verified against APM rev. 3.46 Table B-1/B-2 (`000/004/008/00C/010/03C/040/048/050/070/078/080/0A8/0B0/0C0/0C8/0D0/268`). |
| VMCB clean bits | **Yes** | `CleanBits.hpp`; only enabled when CPUID reports `VMCB_CLEAN`. `INT_CTL` and `CR2` stay dirty. APM §15.15.3: bit 11 = AVIC, bit 12 = CET; `kAllCleanMask=0x0FFF` marks AVIC clean (unused here) and leaves CET untouched. |
| Always-on intercepts | **Yes** | INTR, NMI, SMI, INIT, CPUID, INVD, SHUTDOWN, I/O, MSR, VMRUN, VMMCALL, VMLOAD, VMSAVE, STGI, CLGI, SKINIT. |
| Client-driven intercepts | **Yes** | HLT, INVLPG, RDPMC, RDTSC(P), PAUSE, MWAIT, MONITOR, WBINVD, CR0/3/4/8, MOV-DR, exception bitmap (the host keeps #DB/#AC/#MC), interrupt window. |
| PAUSE filter | **Yes** | Count 3000, threshold 128, only when CPUID `PauseFilter`/`PauseThresh` are present. |
| I/O / MSR permission maps | **Yes** | 12 KiB / 8 KiB all-ones; every port/MSR exits to the client; native MSRs clear their bits. |
| `V_INTR_MASKING`, `V_TPR`, `V_IRQ` | **Yes** | TPR shadow with CR8 exit path; interrupt-window injection. |
| Event injection / re-injection | **Yes** | `eventInj` + `eventInjErr`; external interrupt and NMI exits re-injected. VMX type 6 (#BP/#OF) maps to SVM type 3 (INT3/INTO trap, APM §15.20); type 5 (ICEBP) keeps the INTn skip because AMD has no privileged-software-exception type. `nextRip` is set for software-generated events. |
| ASID + TLB | **Yes** | One ASID per vCPU; `TLB_FLUSH_BY_ASID` only when translations can be stale; `TLB_FLUSH_ALL` fallback. |
| Nested paging | **Yes (4 KiB only, 4/5-level)** | 4-level default; 5-level NPT selected when host `CR4.LA57` is active. `US`/`NX`, permissions AND across levels. |
| NPF exit info | **Yes** | `EXITINFO2` always holds the faulting GPA. APM §15.25.7 defines `EXITINFO1[32]` as a fault on the final translation and `[33]` as a guest page-table walk; `VmxMap.hpp` uses those for VMX qualification bits 7/8 while always reporting the GPA. Instruction length comes from VMCB `0xD0` (APM §15.8.4) because `nRIP` is zero for NPF (§15.7.1). APM Table 15-3 confirms MOV DRx has no bit-63 validity flag — reading GPR from bits 3:0 without checking it is correct. |
| Guest state save/restore | **Yes** | `VMSAVE host → VMLOAD guest → VMRUN → VMSAVE guest → VMLOAD host`. |
| Guest EFER, PAT, DR6/DR7, DR0–DR3, `TSC_AUX` | **Yes** | DR0–DR3 manually saved/restored around VMRUN (`VmRun.cpp`); `TSC_AUX` swapped because VMRUN does not. |
| x87/SSE/AVX + XCR0 | **Yes** | XSAVE areas swapped by hand; PKU/OSPKE masked on CPUID leaf 7 subleaf 0 because macOS never enables PKRU. |
| Guest CPUID feature exposure | **Yes (host-tested + live 2026-12-25)** | `CpuidPolicy.hpp` filters the client's CPUID answer on re-entry: leaf 7.0 ECX clears PKU (`bit 3`)/OSPKE (`bit 4`); Fn8000_0007 EDX clears `TscRateMsr` (`bit 27`); Fn8000_000A EDX intersects with AMDHV's SVM whitelist (`NP`, `NRIPS`, `VMCB_CLEAN`, `FLUSH_BY_ASID`, `DECODE_ASSISTS`, `PAUSE_FILTER`, `PAUSE_THRESH`) and hides `LBRV`, `SVML`, `TSCRATE`, `AVIC`, `vVMSAVE/VMLOAD`, `VGIF` and reserved bits. Other leaves/subleaves pass through unchanged. `cpuid_policy_test` covers the masks; live `--cpuid-mask` confirmed leaf 7.0 ECX `0xffffffe7`, leaf 7.1 unchanged, Fn8000_0007 EDX `0xf7ffffff`, Fn8000_000A EDX `0x14e9`, and Fn8000_0008 unchanged. |
| Guest TSC offset / `WRMSR 10h` | **Yes** | `VMCB.tscOffset`; `WRMSR 10h` emulated so the guest cannot write the host TSC. `hv_vm_sync_tsc` is applied immediately before VMRUN through a seqlock, and host TSC loss across sleep is folded into the offset so guest TSC stays monotonic. |
| `SPEC_CTRL` / `PRED_CMD` | **Yes** | `SPEC_CTRL` (0x48) uses VMCB save `0x2E0` when the host swaps it in hardware, otherwise a manual swap around VMRUN; `PRED_CMD` (0x49) runs IBPB on the host and predictors are flushed on a VM switch. |
| NRIPS / `VMEXIT_INVALID` diagnostics | **Yes** | NRIPS required at creation; `dumpVmcb()` prints the rejected state. |
| Run deadline / kick | **Yes** | 10 ms slice + client deadline; `hv_vcpu_interrupt` sends an IPI into VMRUN. |

### 2.3 AMD features not implemented

These are gaps against the **specification**, not against the clients in section 3. None of them is
reachable through the calls VZ/QEMU/VirtualBox/Android make on this host.

| APM section | Feature | Status | Why / developer note |
| --- | --- | --- | --- |
| 15.15/15.16 | TLB flush 0x07 (non-global) | **No** | Only `0x01`/`0x03` emitted; per-vCPU ASID makes it unnecessary. |
| 15.21 | NMI virtualization | **No** | No `V_NMI` control; physical NMI exits go to the client. |
| 15.22/15.32 | SMM, SMM key | **No** | SMI is intercepted; no in-kernel SMM state machine and no HVF API for one. |
| 15.23/15.38 | LBR virtualization, IBS | **No** | Host LBRV bit is hidden from the guest by the Fn8000_000A whitelist; no LBR virtualization code; IBS not probed. |
| 15.24 | DEV / device exclusion | **n/a** | HVF has no IOMMU surface; devices live in the client. |
| 15.25 | GMET, shadow stacks, INVLPGB, vector-5 intercepts | **No** | No CPUID probe or VMCB control write. |
| 15.27/15.28/15.31 | SKINIT, #SX, SVM key | **No** | Intercept reported to client; no secure loader. |
| 15.29 | AVIC / x2AVIC | **No** | Host AVIC bit is hidden from the guest by the Fn8000_000A whitelist. The in-kernel APIC path is opt-in, but AVIC itself is not enabled. |
| 15.30 | `TscRateMsr` / TSC scaling | **No** | Guest TSC uses offset only. `TscRateMsr` (`Fn8000_0007:EDX[27]`) is now cleared on the guest CPUID answer so guests do not program the ratio MSR; the core still has no TSC scaling. |
| 15.33 | Nested virtualization (VGIF, vVMSAVE/VMLOAD) | **No** | Host keeps CLGI/STGI; no nested VMRUN path. |
| 15.34–15.36 | SEV / SEV-ES / SEV-SNP | **No** | No CPUID `8000_001F`, key management, GHCB or RMP handling; Apple exposes no API. |
| NPT | 2 MiB / 1 GiB leaves, execute-only, A/D bits | **No** | `encodeLeaf()` never sets PS; not advertised in capability words. |
| 2.2 | `TSCRATE`, `LBRV`, `SVML`, `VGIF`, `vVMSAVE/VMLOAD` | **No** | Still probed in `AMDHVInfo.svmFeatures` for diagnostics, but removed from the guest's Fn8000_000A EDX answer by the SVM whitelist; no enabling code path. |

---

## 3. Client compatibility

| Client | Needs | Status | Evidence |
| --- | --- | --- | --- |
| Docker Desktop (VZ) | vm_create, map, vCPU, `run_until`, VMCS reads, interrupt | **Yes** | engine starts; containers serve traffic. |
| Kiri (VZ) | same | **Yes** | Linux/amd64 containers run; revalidated on 0.7.4, 2026-12-25 with Kiri 0.3.4 (`KIRI_GUEST_OK`, guest 6.18.58, no PKU/OSPKE flags). |
| colima `--vm-type vz` | same | **Yes** | 4 vCPU / 8 GiB VM starts; `docker run hello-world` succeeds. |
| VirtualBox 7.2.22 | VMX controls, NPT, event injection, TPR shadow | **Yes** | Windows 10 boots to desktop; Lubuntu live reaches installer. |
| Android emulator 37.3.10 | VMX controls, NPT, FPU/XSAVE | **Yes** | Android 17 AVD boots; ADB/input/network work. |
| QEMU `-accel hvf` (Linux guest) | VMX controls, NPT | **Yes** | Lubuntu boots with `tsc=reliable` on 11.1.3; revalidated on 0.7.4, 2026-12-25 with QEMU 11.1.4 + CirrOS 0.6.1 (2 vCPU, reached `cirros login:`). |
| QEMU 11.1.3 `-accel hvf` (Windows guest) | OVMF timing, Win11 installer gates | **Verified** | Windows 10/11 reach Setup; press CD boot key; Win11 needs `LabConfig` (HVF refuses SMM). |

Single-host observations, not a support promise. See `docs/CLIENTS.md`.

---

## 4. Limit register and open work

| Priority | Item | Status | Developer note |
| --- | --- | --- | --- |
| P0 | XNU provider dispatch quiescence / unload | **Open — static source finding** | In `hv_support_kext.c` for both reviewed XNU tags, trap dispatch and suspend/resume callbacks dereference registered function pointers without holding `hv_support_lck_mtx`; release functions take the mutex but do not wait for in-flight dispatch. `gLiveVms == 0` therefore does not prove quiescence. Runtime `setMode(0)` and KEXT unload are not established safe. Do not unload/reload after provider takeover; a supported resident-provider or XNU-side quiescence design is required. No race reproduction or hardware stress test has been run. |
| P0 | `waitForSystemMapper` at boot | **Done** | All physical allocations pass `kIOMemoryMapperNone`. |
| P0 | APIC get/put-state tag | **Done** | Decode the tag from the low byte of word 0. Host test covers the observed `0x9004` encoding; `amdhv-probe --apic` answers `ok` for both calls on the post-reboot validation build. |
| P0 | Direct LAPIC injection (`0x6a`/`0x73`, MSI trap 11) | **Done, verified 2026-11-26** | The two task-trap-10 opcodes were reversed: `0x6a` was a no-op and `0x73` read the vector from an opaque framework cookie; MSI was a separate no-op. Decoders live in `ApicState.hpp` with host tests in `apic_test.cpp` (a mutation of the destination shift fails the test); the new LAPIC APIC ID is the vCPU id so IOAPIC/MSI destinations route correctly. `amdhv-probe --apic-inject` went from `MISSED` on the old kext (UUID `E359D76F`) to all three handlers reached on the installed build (UUID `A5468CB4`). A separate two-vCPU probe confirmed `lapic_set_intr(1, 0x30)` and MSI with physical destination 1 set IRR only on vCPU 1, while `send_ioapic_intr(0xff…)` and MSI with the redirection hint set it on both. Logical destinations match LDR/DFR in both flat and cluster modes (`logicalDestMatches()`/`logicalDestBitmap()` in `ApicState.hpp`, host-tested in `apic_test.cpp`); guest ICR INIT/SIPI in logical mode resolves its target bitmap the same way instead of falling through unserved. |
| P0 | EFER.SVME readback after WRMSR | **Partly verified on 0.3.3** | `enableAction()` and `ensureThisCpu()` read EFER back; a CPU that ignored SVME (APM §15.30.1 MBZ while `SVMDIS=1`) is not counted active and guest entry returns `kIOReturnNotReady`. A post-reboot `amdhv-info selftest` confirmed SVME and `VM_HSAVE_PA` on 12/12 CPUs (`enableFailures = 0`), but a CPU silently ignoring the SVME write cannot be forced on this host. |
| P0 | `setSpace` / `spaceDestroy` race | **Partly verified on 0.3.3** | `setSpace()` now holds `fRw` read across the root lookup and the `fSpace`/`nestedCr3` bind, so `spaceDestroy()` (write lock) can no longer free the NPT root between them. A post-reboot probe confirmed `HV_BUSY` while bound and success after unbind; the concurrent race itself was not forced. |
| P0 | `tVmDestroy` double-free / traps on a dying VM | **Partly verified on 0.3.3** | Destroy is claimed under `vm->lock` (second destroy gets `HV_BUSY`); `tVmSyncTsc` and `tVcpuInterrupt` now `vmPin()`/`vmUnpin()` like the other per-VM traps. A post-reboot probe confirmed destroy with a live vCPU is refused (`HV_ERROR`) and a second destroy is refused; the concurrent trap/destroy interleaving was not forced. |
| P0 | Host-save teardown vs. live vCPU | **Loaded 0.3.3, path untested** | `hv::stop()` reports failure when live VMs exist, and `AMDHV::stop()` skips `disableAll()` then; `disableAll()` also sets a `gStopping` gate checked by `ensureThisCpu()`/`activeOnAllUsable()` before freeing host save pages. |
| P0 | Sleep/wake with live VM | **Done (S3 verified)** | Suspend state set before rendezvous; sleep epoch re-read immediately before VMRUN (a full suspend+resume while the thread is frozen no longer leaves stale clean bits); sleep flag is now atomic. Real S3 verified twice on 2026-12-06, including a cycle with a live Virtualization.framework guest: `VmRun` waits out the suspend inside `hv_vcpu_run` (polling the suspended flag, honouring kicks) instead of returning `kIOReturnNotReady` — which the framework treated as fatal (SIGILL, guest died at suspend) — and the guest resumed with its pid unchanged. `cancelSuspend()` handles `kIOMessageSystemWillNotSleep` (a guarded no-op when nothing was torn down). XNU balances a post-`WillSleep` cancel to root-domain priority clients with `SystemHasPoweredOn`, i.e. the proven `resume()`; five demand-sleep cancel attempts on 2026-12-06 (assertion on the `sleepEvents` flip, at +30 s, at +33 s) each landed either before `WillSleep` (veto, counters untouched) or after the point of no return (real S3) — no guest crash, no invalid exits in any of them. |
| P0 | CPU count vs. kick IPI | **Fixed by reverting the limit** | `AMDHV_MAX_CPUS` is 64: `mp_cpus_call` uses a 64-bit CPU mask, so 256 would silently drop `hv_vcpu_interrupt` on CPU 64+. `hv_api_constants_test` pins it. |
| P1 | STI shadow next to VMRUN | **Loaded 0.3.3, path untested** | `SvmRun.S` sets host `IF` right after `CLGI`, so the one-instruction STI shadow is consumed before `VMRUN` and cannot leak into the guest's `INTERRUPT_SHADOW` on an early #VMEXIT. |
| P1 | NMI-window shortcut drops TPR/CR2 | **Loaded 0.3.3, path untested** | TPR and CR2 page-register writes are applied before the NMI-window early return, not after the dirty bits were cleared. |
| P1 | `tVmCreate` error mapping | **Loaded 0.3.3, path untested** | `vmCreate()` returns its `IOReturn` via an out-param and `tVmCreate()` maps it with `hvFromIo()`; unsupported hardware no longer reports `HV_NO_RESOURCES`. |
| P1 | `managedOff` on failure | **Loaded 0.3.3, path untested** | The managed-MSR list, ro byte and cache are only mutated when the core accepted the disable. |
| P1 | `rescan` during suspend | **Loaded 0.3.3, path untested** | Host-save pages are allocated for CPUs that come online while suspended; only the enable rendezvous is gated on `!gSuspended`. |
| P1 | `enableAll` after partial enable | **Loaded 0.3.3, path untested** | A partial enable is retried for CPUs still off; the stats counter records the delta instead of recounting. |
| P2 | TSC sync vs. concurrent run | **Verified on 0.3.3** | A dedicated `vm->tscLock`, a VM-wide sync generation and a per-vCPU applied generation serialise `tVmSyncTsc` with `vcpuRun`'s flags snapshot and VMCB offset write. A sync wins whether it lands before, during or between runs; lock order stays `vm->lock → tscLock → fLock` with no inverse path. `tsc_offset_test` covers the decision; a post-reboot probe with a pre-existing vCPU confirmed the VMCB offset changes from 0 to the sync value. |
| P2 | In-kernel APIC MMIO decode | **Yes (paging path live-validated 2026-12-25)** | With DecodeAssists the faulting instruction bytes come from VMCB `0xD1` and are independent of guest paging, so the APIC shortcut also runs when CR0.PG is set. Without DecodeAssists and with paging on, the NPF goes to the userspace VMM because guest linear RIP is not a guest physical address (`guestBytesLocked()` needs the physical one). `amdhv-probe --apic-mmio-paging` (32-bit PSE identity map, LAPIC TPR read then IOAPIC EOI write) passed live on the reloaded kext: code 7/value `0x55` at RIP `0x1006`, then code 4/vector `0x30` at RIP `0x1016`. `--apic-mmio` also passed (`EAX=0x55` at RIP `0x1008`). |
| P2 | Latent `find()` UAF | **Closed** | The VM registry lookup was never called and did not own a reference, so it could retain a VM whose refcount had already reached zero. Removed instead of giving the registry another owner. |
| P1 | Intel-only MSRs enabled native | **Verified on 0.3.3** | `mustIntercept()` keeps every MSR the AMD core does not model intercepted (`K_UNKNOWN`), covering `0xDA0`, `0xDC0..0xDDF`, `0x680..0x6DF`, so a forwarded request cannot clear the MSRPM bits and make a Zen guest #GP. `msr_map_test` covers the rule. On this macOS 15.8.3 SDK the framework itself rejects those indices with `HV_BAD_ARGUMENT` before the trap, so the guard is defensive for the calls that do reach the kext. |
| P2 | Untranslated SVM exits | **Partly fixed** | SMI `0x62` now maps to VMX reason 6 (`OTHER_SMI`), no longer `AMDHV_EXIT_UNHANDLED`; `vmx_map_test` covers it. Other untranslated intercepts still fall back to UNHANDLED with RIP unchanged. NPF no longer reports `instrLen = 0`: APM §15.7.1 makes `nRIP` zero for NPF, so the length now comes from VMCB `0xD0` (APM §15.8.4); `vmx_map_test` and `vmcs_state_test` cover it. |
| P2 | Software-exception injection type | **Done** | Per APM §15.20 Table 15-11, Intel VMX type 6 (#BP/#OF) maps to SVM type 3 (INT3/INTO trap + DPL check) with a `nextRIP` skip; type 5 (ICEBP, no SVM equivalent) keeps the INTn skip. `vmcs_state_test` covers both encodings. |
| P2 | NPT reach on Zen 4/5 | **Partial** | 5-level NPT support is implemented and selected from host `CR4.LA57` (4-level default). 5-level runtime validation on an LA57 host is still pending. Host `EFER.NXE` is now checked at VM creation (APM §15.25.8) and a VM is refused if execute permissions could not be enforced. |
| P0 | Guest `WRMSR 10h` cannot move host TSC | **Done** | MSRPM intercept kept; access emulated against `tscOffset`. |
| P1 | VMCB clean bits | **Done** | No full state reload after every VMRUN. |
| P1 | Per-vCPU ASID + `FLUSH_BY_ASID` | **Done** | `amdhv_asid=0` restores flush-every-entry for A/B. |
| P1 | DecodeAssists | **Done (partial)** | GPR for CR/DR exit, GPA for NPF; INTn/INVLPG assists unused. |
| P1 | PAUSE filter threshold | **Done** | 3000 / 128, CPUID-gated. |
| P1 | 2 MiB NPT leaves | **Deferred** | Needs physically contiguous 2 MiB windows; anonymous user memory rarely provides them. |
| P2 | `hv_vm_space_*` family | **Done** | 64 spaces, real NPT roots, `HV_BUSY` while bound. |
| P2 | Memory-map caps vs AppleHV | **Closed by removal** | AMDHV previously imposed a 16 GiB single-map cap, a per-VM 75%-of-`max_mem` wired-memory cap, a backing-count cap and a host-wide wired budget. None exist in AppleHV: `hv_capability` enumerates only `HV_CAP_VCPUMAX`/`HV_CAP_ADDRSPACEMAX` and the `hv_vm_map` contract requires only alignment and a single VM region, so all four caps were removed. Failure now comes naturally from `prepare()`/descriptor/table allocation (`HV_NO_RESOURCES`). Registration is also lazy as on AppleHV: `hv_vm_map` records 2 MiB chunks without wiring, and a chunk is prepared and installed on the first guest fault inside it (`faultInLazyGpa()` in the VmRun NPF path), so untouched guest RAM costs the host nothing and a VM larger than free RAM can still boot. |
| P2 | PIO notifier | **Done, verified 2026-11-26** | Each VM owns an xnu `hv_ion_grp_t` (freed with the VM); task traps 8/9 add/remove entries, and an `OUT` exit matching an entry fires `hv_io_notifier_grp_fire()` and steps over the instruction. `amdhv-probe --pio-notifier` receives `addr=0x3f8 size=1 value=0x42` and ends at the following HLT. VZ still uses I/O exits; only an IN still goes to the client. |
| P2 | Full APIC semantics | **Mostly done** | read/write/ctrl/trigger_lvt decoded live and implemented for opt-in VMs; `inject_extint` delivers the 8259A pending vector (the encoding carries no vector); LSC sub-ops stay accepted no-ops (no AMD equivalent); no APIC timer runs, so `HV_APIC_CTRL_NO_TIMER` behavior is inherent and `set_apic_bus_freq` only records the value. |
| P2 | `hv_vcpu_flush` | **Closed by design** | Apple deprecated it; use `hv_vcpu_invalidate_tlb`. |
| P3 | AVIC, VGIF, LBRV, SVML, TSC scaling, large NPT leaves | **Open** | Would change the model; not reachable from current clients. The unsupported SVM/TSC-rate CPUID bits are now hidden from guests, so a guest should not attempt them. |

The 0.3.3 rows were recorded after the 2026-11-26 reboots (UUID `642B927D`); older recorded builds
stamped 0.3.2 predate the `v0.3.3` tag. Rows marked "Loaded 0.3.3, path untested" contain fixes
that were present in that kext but whose specific code path had not been exercised on hardware. The
current tree is **v0.7.7** (released 2026-12-29; the hot-path batch and diagnostic counters were
built and validated while stamped 0.7.6; the performance fix was built and validated while stamped
0.7.5; the compatibility batch was built and validated while stamped 0.7.4). The latest hardware
re-validation was the hot-path batch on 2026-12-29 (loaded kext UUID `60CD0F8F`, diagnostic UUID
`F9DA9F9B`; `make test` 29/29, `amdhv-smoke` PASS, `amdhv-probe --matrix` 79/79, failure counters
0; Kiri/VZ nginx 1.26.2 `--no-cache` build median 43.05 s, per-build `vmExits` +1.11M vs +2.16M
before). Earlier, the LAPIC-NPF fast path was validated on 2026-12-28 (loaded kext UUID `0A9D9262`,
`make test` 26/26, smoke/probe PASS; Kiri/VZ 200x `/bin/true` median 0.17 s vs 0.18 s baseline,
per-run `vmRuns` +3,103-3,525 vs +29,638 and idle `vmLapicMmioNpf` ~484/s vs ~25,425/s), and the
Docker Desktop performance fix was validated on 2026-12-27 (loaded kext UUID `D4B4726B`, `make
test` 25/25, `amdhv-smoke` PASS, failure counters 0, engine ready 7.505 s and sub-second container
operations; see [§5](#5-verification-commands-and-recorded-evidence)). The latest full
compatibility-probe re-validation remains the 2026-12-25 compatibility batch (loaded kext UUID
`C10A2BD6`, live CPUID/exit-info/paging probes and Kiri/QEMU client retests passed).
Those runs re-ran the standard suite plus the new probes, not each individual 0.3.3 path below, so
read those labels as the build the evidence belongs to rather than as the current version.

Acceptance for any change: host test + `amdhv-probe` (if API surface changes) + one client run +
`amdhv-info stats` with `vmInvalidExits = 0` and `assertFailures = 0`.

---

## 5. Verification commands and recorded evidence

| Command | Purpose |
| --- | --- |
| `make test` | 29 host tests; runs anywhere. |
| `make kext tools` | builds `AMDHV.kext`, `amdhv-info`, `amdhv-smoke`, `amdhv-probe`. |
| `sudo build/amdhv-info selftest` | verifies `EFER.SVME` / `VM_HSAVE_PA` on every CPU. |
| `sudo build/amdhv-info stats` | `enableFailures`, `vmInvalidExits`, `assertFailures`, `vmFpuMismatches` must stay 0. |
| `build/amdhv-smoke` | end-to-end public-API VMM. |
| `build/amdhv-probe --matrix` | all 79 x86 API answers; compare with `docs/CAPABILITIES.md`. |
| `build/amdhv-probe --apic-inject` | guest reaches `0x1200` via `hv_vm_lapic_set_intr`, `0x1250` via `hv_vm_send_ioapic_intr`, and `0x1260` via `hv_vm_lapic_msi`; all three must say `handler reached`. |
| `build/amdhv-probe --pio-notifier` | add/remove return `ok`, the guest's `OUT` is suppressed (`RIP 0x1006`), and the Mach message carries `addr=3f8 size=1 value=42`. |
| `build/amdhv-probe --exitinfo` | with no APIC event all six exit helpers answer `HV_ERROR`, as on Apple. |
| `build/amdhv-probe --exitinfo-mmio` | a real guest IOAPIC MMIO read publishes code 7 (default masked RTE value `0x10000`) and an EOI write publishes code 4 (`vec=0x30`); both helpers must return `ok`. Live-validated 2026-12-25. Host `exitinfo_test` also covers a read value `0x10100` whose second byte is nonzero. |
| `build/amdhv-probe --exitinfo-init` | ICR INIT/SIPI publishes codes 2/3, bitmap at `+0x48` (live `0x1000`) and SIPI RIP `0x8000`. Live-validated 2026-12-25. |
| `build/amdhv-probe --exitinfo-gp` | read-only APR write publishes code 5/#GP vector 13 with `valid=1`, err 0, restart 0. Live-validated 2026-12-25. |
| `build/amdhv-probe --apic-mmio-paging` | 32-bit paged guest reads LAPIC TPR (code 7, `0x55`, RIP `0x1006`) and writes IOAPIC EOI (code 4, `vec=0x30`, RIP `0x1016`) through DecodeAssists. Live-validated 2026-12-25. |
| `build/amdhv-probe --cpuid-mask` | guest CPUID filtering: leaf 7.0 ECX `0xffffffe7`, leaf 7.1 unchanged, Fn8000_0007 EDX `0xf7ffffff`, Fn8000_000A EDX `0x14e9`, Fn8000_0008 unchanged. Live-validated 2026-12-25. |
| `sysctl kern.hv_support` | must print 1 after registration. |

A kext change needs a reboot; the running kext cannot be replaced in place.

| Recorded run | Result | Note |
| --- | --- | --- |
| Post-reboot 2026-11-22 | `amdhv-smoke` PASS, `amdhv-probe` matches matrix | no `waitForSystemMapper` warning; counters clean. |
| Snapshot 2026-11-25 (loaded kext 0.3.1) | `make test` 20/20, `make kext tools` OK (393 symbols), `amdhv-info selftest` 12/12, `amdhv-smoke` PASS, `amdhv-probe --matrix` 79/79, all failure counters 0 | `amdhv_apic=1` is set; `--apic` 25 ok / 2 unsupported / 5 error. The 0.3.2 kext with the APIC tag fix is built but not loaded yet. |
| Reboot 2026-11-26 (validation build of this tree, stamped 0.3.2) | `sysctl kern.hv_support=1`, SVM active on 12/12 CPUs, `amdhv-smoke` PASS, `amdhv-probe --matrix` 79/79, `--apic` 27 ok / 5 `HV_ERROR`, targeted sync check PASS, extra API checks PASS, `amdhv-info selftest` 12/12, `vmInvalidExits=0`, `assertFailures=0` | Boot args unchanged. `amdhv-probe` reports `set_tsc_relative` wired; a separate probe syncing TSC with a vCPU already created saw its VMCB offset go from 0 to the sync value. Extra checks confirmed space destroy while bound is refused, a second `hv_vm_destroy` is refused, managed/native MSR and TPR/CR2 round-trips work; unknown MSRs are rejected by the framework with `HV_BAD_ARGUMENT`. |
| Reboot 2026-11-26 (direct injection build, UUID `DDE9FE2A`) | `make test` 20/20, `make kext tools` clean (393 symbols), `--apic-inject` both handlers reached, `--apic-run` handler reached, `--matrix` 79/79, `--apic` 31 ok / 5 `HV_ERROR`, `amdhv-smoke` PASS, `enableFailures=0`, `assertFailures=0`, `vmInvalidExits=0`, `vmFpuMismatches=0` | The previous kext (UUID `E359D76F`) failed `--apic-inject` with `MISSED` on both legs, which is the reproduction of the reversed opcode bug. Boot args unchanged; EFI kext installed with `scripts/install-to-efi.sh '/Volumes/EFI 1'`. |
| Reboot 2026-11-26 (MSI build, UUID `A5468CB4`) | `make test` 20/20, `make kext tools` clean, `--apic-inject` all three handlers reached, `--apic-run` handler reached, `--matrix` 79/79, `--apic` 31 ok / 5 `HV_ERROR`, `amdhv-smoke` PASS, all four failure counters 0 | The previous kext answered `lapic_msi` with `ok` but the guest stayed at the entry HLT (`MISSED`). A two-vCPU probe confirmed physical MSI destination 1 and the redirection hint route to the expected vCPUs. |
| Reboot 2026-11-26 (PIO notifier build, UUID `6A912009`) | `make test` 21/21, `make kext tools` clean (398 symbols), `--pio-notifier` add/remove `ok`, `OUT` suppressed, message `addr=3f8 size=1 value=42`, `--matrix` 79/79 with both notifier calls `ok`, `--apic-inject` and `--apic-run` still pass, `amdhv-smoke` PASS, all four failure counters 0 | The previous kext returned `HV_UNSUPPORTED` (with only a receive right) or `HV_ERROR` (after a send right was added) and never fired. The client needs a send right; a receive right alone is rejected by xnu's `ipc_typed_port_copyin_send`. |
| Reboot 2026-11-26 (exit-info build, UUID `642B927D`) | `make test` 22/22, `make kext tools` clean, `--exitinfo` all six helpers `HV_ERROR` with no event, `--exitinfo-mmio` code 7 + value `0x10100` and code 4 + vector `0x30`, `--matrix` 79/79, `--apic` 31 ok / 5 `HV_ERROR`, `--apic-inject`, `--apic-run` and `--pio-notifier` still pass, `amdhv-smoke` PASS, all four failure counters 0 | Wire discovery used temporary debug builds and guest-controlled `AL`; the final build publishes real APIC events through `amdhv_exitinfo_encode()` and clears the page every run. INIT/SIPI and #GP publication remains unprobed live. |
| macOS 26.7.3 (Tahoe, SDK 26.5), 2026-11-28 | `make test` 22/22, `amdhv-smoke` PASS, `amdhv-probe --matrix` 79/79, `amdhv-info selftest` 12/12, `kern.hv_support=1`, loaded kext 0.5.0 | No x86_64 API change from SDK 15.4. After the CLT upgrade, stale clang 17 test binaries could not find their ASan runtime; `Makefile` now detects a compiler change and rebuilds them automatically. |
| VZ guest, 32 min, 6 vCPU / 4 GiB | 35,985,555 VM runs, 36,748,682 exits, 30.5M NPF exits | `vmInvalidExits = 0`, `assertFailures = 0`; EPT-violation path is the hot path. |
| Limitation validation 2026-11-23 (0.2.0) | 64 vCPUs, 64 spaces, 16 GiB map cap, 2 concurrent VMs | unsigned process created a VM; PIO/APIC/extint answered `HV_UNSUPPORTED`. |
| S3 cycle 2026-12-05 23:30 | host entered S3 for 24 s, then a PCIe PME woke it | `Sleep ... 24 secs`; `DarkWake ... due to GPP0 PT21 PT23` (PT23 = RTL8125 LAN); `DarkWake to FullWake ... due to HID Activity`. The kext counters were read on a later boot, so they were back at 0. |
| S3 cycle 2026-12-06 01:51:55 (kext 0.5.1) | **PASS** — 7 s in Normal Sleep, `sleepEvents` 1 -> 2, `wakeEvents` 1 -> 2, `assertFailures` 0, `vmInvalidExits` 0, `amdhv-smoke` PASS | `sleep_abs_time` 1961930535431 -> 2299251229562. Woken by `GPP0 PT21 PT23` (RTL8125), promoted to full wake by `caffeinate -u`. Two earlier attempts the same night never reached S3 (`DarkWake from Invalid`) because HID activity during `darkwakelinger`'s ~15 s hold called `requestFullWake`; `scripts/sleep-test.sh` now settles before reading. A VZ guest that was running died with SIGILL at the suspend. See `docs/SLEEP_S3.md`. |
| S3 cycle 2026-12-06 02:13 (kext 0.5.1, suspend-wait fix, UUID `5B9823A3`) | **PASS with live guest** — Normal Sleep, `sleepEvents` 0 -> 1, `wakeEvents` 0 -> 1, `assertFailures` 0, `vmInvalidExits` 0, `amdhv-smoke` PASS | `sleep_abs_time` 0 -> 334199907883 (`--settle 45`). Virtualization.framework guest (pid 1191) kept running across S3: same pid after wake, no new crash reports, `vmRuns` still increasing seconds after wake. An attempt at 02:10 with `--settle 25` aborted during `darkwakelinger` (`DarkWake from Invalid`, counters untouched, `WillSleep` never delivered); 45 s passes reliably. See `docs/SLEEP_S3.md`. |
| S3 cancel attempts 2026-12-06 02:29-02:32 (kext 0.5.1, suspend-wait fix) | **No cancel-after-WillSleep reachable via demand sleep; guest unharmed in all attempts** | `PreventSystemSleep` assertion on the `sleepEvents` flip and at +33 s arrived too late (real S3 cycles, `sleepEvents`/`wakeEvents` +1 each, 4 total for the boot); at +30 s it vetoed before `WillSleep` (counters untouched). Per XNU, post-`WillSleep` cancel balances via `SystemHasPoweredOn` to root-domain priority clients (`tellChangeUp`), and `WillNotSleep` only fires when nothing was torn down (`cancelSuspend()` no-ops). `vmInvalidExits`/`assertFailures` stayed 0; no new crash reports (latest still 01:52, pre-reboot); boot time unchanged. See `docs/SLEEP_S3.md`. |
| Post-reboot 2026-12-06 02:58 (v0.6.0, UUID `56DCF586`) | `make test` 23/23, `make kext` clean (404 symbols), `amdhv-info selftest` 12/12, `amdhv-smoke` PASS, `kern.hv_support=1` | First run of the `suspendWait()`-extraction build: one full S3 cycle with a live guest (pid 1174) PASS — Normal Sleep, `sleepEvents`/`wakeEvents` 0 -> 1, same pid after wake, no new crash reports. See `docs/SLEEP_S3.md`. |
| Post-reboot 2026-12-09 (v0.6.2, UUID `F164CD93`) | `make test` 23/23, `make kext` clean (403 symbols), `amdhv-smoke` PASS, `--matrix` 79/79, `--idle` PASS, `--apic-inject` 3/3 handlers, Kiri/VZ container run PASS, `vmInvalidExits`/`assertFailures`/`vmFpuMismatches` 0 | Apple-parity batch: memory caps removed, lazy fault-in registration, `hv_vm_create` flag validation, real idle time, thread-13 wire decode (apic_read/write round-trips), DFR cluster destinations, RDPMC create flag, stored bus frequency. |
| Earlier post-reboot 2026-12-25 (v0.7.4 lifecycle build, UUID `282B1208`) | `make test` 24/24, `make kext tools` clean, symbol check 404/404, `kern.hv_support=1`, `amdhv-info hv status` registered/mode 1/sysctl replaced, `amdhv-smoke` PASS, `enableFailures`/`assertFailures`/`vmInvalidExits`/`vmFpuMismatches` 0 | Runtime validation after reboot on kernel `25G342` (`xnu-12377.161.15.701.48~2`); host tests added `endbr64` decoder coverage and trap-type ABI checks; lifecycle controls serialized by `gLifecycleLock`. |
| Client retest 2026-12-25 (v0.7.4, UUID `C10A2BD6`) | Kiri 0.3.4 (VZ) fresh container PASS; QEMU 11.1.4 `-accel hvf` + CirrOS 0.6.1 PASS to login (2 vCPU); failure counters 0 | Kiri's 12-vCPU VM booted on 0.7.4 (`VM 1`); `vmRuns`/`vmExits` grew, `vmCreates` unchanged during container run, `--cpuid-mask` effect visible as no `pku`/`ospke` in guest flags. VirtualBox/Android/Docker Desktop/colima unavailable; `kiri raw run` excluded (data.img locked by daemon VM). |
| Post-reboot 2026-12-29 (v0.7.6 hot-path batch, UUID `60CD0F8F` / diagnostic `F9DA9F9B`) | `make test` 29/29; kext symbol check 404/404; `sysctl kern.hv_support=1`; `amdhv-smoke` PASS; `amdhv-probe --matrix` 79/79; `vmInvalidExits`/`assertFailures`/`enableFailures`/`vmFpuMismatches` 0 | Kiri nginx 1.26.2 `--no-cache` build 6 runs median 43.05 s; per-build median `vmExits` +1.11M vs +2.16M before. Diagnostic 3-run histogram: offsets `0x080-0x0BF`, `0x300-0x33F`, `0x380-0x3BF` dominate (~88% already handled by the opt-in in-kernel APIC handler; `amdhv_apic=0` default keeps userspace APIC model). `vmMapFailures=1` is the smoke test's expected refused-map check. |
| Post-reboot 2026-12-28 (v0.7.6 LAPIC-NPF fast path, UUID `0A9D9262`) | `make test` 26/26; kext symbol check 404/404; `sysctl kern.hv_support=1`; loaded UUID matches `build/AMDHV.kext`; `amdhv-smoke` PASS; `amdhv-probe --matrix` 79/79; `vmInvalidExits`/`assertFailures`/`enableFailures`/`vmFpuMismatches` 0 | Kiri 0.3.4 (VZ) 200x `/bin/true` median 0.17 s vs 0.18 s baseline; per-run `vmRuns` +3,103-3,525 vs +29,638, `vmLapicMmioNpf` +2,312-2,633 vs +8,849; 5 s idle `vmLapicMmioNpf` ~484/s vs ~25,425/s. `vmMapFailures=1` is the smoke test's expected refused-map check. |
| Compatibility post-reboot 2026-12-25 (v0.7.4, commit `5179156`, UUID `C10A2BD6`) | `make test` 25/25; `amdhv-smoke` PASS; `--matrix` 79/79; `--exitinfo` all six `HV_ERROR`/code 0; `--exitinfo-mmio` code 7 value `0x10000`, code 4 vec `0x30`; `--exitinfo-init` code 2 bitmap `0x1000`, code 3 bitmap `0x1000`/RIP `0x8000`; `--exitinfo-gp` code 5 vec `0xd` valid 1 err 0 restart 0; `--apic-mmio` EAX `0x55` RIP `0x1008`; `--apic-mmio-paging` code 7 value `0x55` RIP `0x1006`, code 4 vec `0x30` RIP `0x1016`; `--cpuid-mask` PASS (leaf 7.0 `0xffffffe7`, Fn8000_0007 `0xf7ffffff`, Fn8000_000A `0x14e9`); `--apic-inject` 3/3; `--apic-run` RIP `0x1200`; `--pio-notifier` ok; failure counters 0 | Loaded kext UUID matches `build/AMDHV.kext` (0.7.4); `--apic` had the expected five `HV_ERROR` answers from the event-specific exit helpers it probes. Host-only phase earlier the same day: 25/25 including new `cpuid_policy_test` and expanded `exitinfo_test`. Probe source updated for `--cpuid-mask` and unreal-mode `--apic-mmio`. |

Open issues and their root-cause notes (thread-trap labels, `waitForSystemMapper`, QEMU boot key,
host RTC, TSC write hazard, ASID/clean-bit/space ABI checks, S3 procedure) are kept in the git
history of this file and in `docs/CLIENTS.md`, `docs/QEMU.md`, `docs/APIC_PENDING.md`.

---

## Sources

- Apple, *Hypervisor.framework*: <https://developer.apple.com/documentation/hypervisor>
  (machine-readable: <https://developer.apple.com/tutorials/data/documentation/hypervisor.json>).
- Apple, *Intel-based Mac*: <https://developer.apple.com/documentation/hypervisor/intel-based-mac>.
- Apple, `HV_VM_ACCEL_APIC`: <https://developer.apple.com/documentation/hypervisor/hv_vm_accel_apic>;
  value `1<<10` and `hv_vcpu_flush` deprecation from the macOS 15.5 SDK headers
  `hv_types.h` and `hv.h`.
- Apple, *Virtualization*: <https://developer.apple.com/documentation/virtualization>.
- Apple, xnu `hv_support_kext.h` and `hv_support_kext.c` (reviewed tags): <https://github.com/apple-oss-distributions/xnu/blob/xnu-11417.140.69/osfmk/kern/hv_support_kext.h>, <https://github.com/apple-oss-distributions/xnu/blob/xnu-11417.140.69/osfmk/kern/hv_support_kext.c>, <https://github.com/apple-oss-distributions/xnu/blob/xnu-12377.121.6/osfmk/kern/hv_support_kext.h>, <https://github.com/apple-oss-distributions/xnu/blob/xnu-12377.121.6/osfmk/kern/hv_support_kext.c>. The ABI is source-matched only; release functions do not establish dispatch quiescence.
  Forward check: identical ABI at <https://github.com/apple-oss-distributions/xnu/blob/xnu-12377.121.6/osfmk/kern/hv_support_kext.h>;
  that tag only changes `IKOT_UNKNOWN` → `IOT_ANY` in `hv_io_notifier.c`, which AMDHV does not call.
- AMD, *AMD64 APM Vol.2*, pub. 24593, rev. 3.46 (Oct 2026), Ch.15 + App.B:
  <https://docs.amd.com/go/en-US/24593_3.46_APM_Vol2>. Sections checked against this tree:
  15.4 (enabling), 15.8 (DecodeAssists), 15.15 (clean bits), 15.20 (event injection),
  15.25 (nested paging), 15.30 (SVM MSRs), App. B (VMCB layout), App. C (exit codes).
- VMCB cross-checks: Linux `arch/x86/include/asm/svm.h`, FreeBSD `sys/amd64/vmm/amd/vmcb.h`.
- QEMU HVF on x86: <https://www.qemu.org/docs/master/system/introduction.html>,
  `accel/hvf/hvf-all.c`, `target/i386/hvf/hvf.c`.
- This repository: `docs/CAPABILITIES.md`, `docs/CLIENTS.md`, `docs/APIC_PENDING.md`,
  `kext/Source/core/Frontend.cpp`, `kext/Source/svm/VMCB.hpp`, `kext/Source/memory/Npt.hpp`,
  `kext/Source/vmcs/VmcsState.hpp`, `kext/Source/vmcs/VmcsCaps.hpp`.

## Related

- [README](../README.md) — build, install and boot-args.
- [CAPABILITIES.md](CAPABILITIES.md) — the shorter, probe-oriented API view.
- [CLIENTS.md](CLIENTS.md) — client index and verification method.
- [SHIPPING.md](SHIPPING.md) — release gates and rollback.
- [docs index](README.md) — the full documentation map.
