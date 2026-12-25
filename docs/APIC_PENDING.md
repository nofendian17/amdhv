# APIC implementation status and wire format

This page records what the in-kernel APIC path does today, the wire format recovered from live
probes, and the gaps that remain. It exists so the next change can be checked in one reboot instead
of one reboot per unknown.

**Status:** the APIC path is opt-in (`amdhv_apic=1`). A default VM answers `HV_UNSUPPORTED` for the
APIC family (`read`/`write`/`ctrl`/`trigger_lvt` gate on the accel flag). `hv_vcpu_apic_read`/`write`
are real register accesses on opt-in VMs — the thread-13 encoding was decoded live on 2026-12-09
(see below) and round-trips were verified (LDR, TPR). The implemented calls are
listed below. See [COMPATIBILITY_CHECKLIST.md §1.5](COMPATIBILITY_CHECKLIST.md#15-apic-family-33--opt-in)
for the per-call matrix.

The compatibility batch (commit `5179156`, UUID `C10A2BD6`; tested as a 0.7.4 build, released as
`v0.7.5` on 2026-12-25) is **installed and live-validated** on 2026-12-25: `make test` passes 25
tests, and the reloaded kext passed the CPUID-mask probe, the exit-info probes (`--exitinfo`,
`--exitinfo-mmio`, `--exitinfo-init`, `--exitinfo-gp`), `--apic-mmio`, `--apic-mmio-paging`,
`--matrix` 79/79, `--apic-inject`, `--apic-run`, `--pio-notifier` and `amdhv-smoke`.

## Contents

- [Verified on live boots](#verified-on-live-boots)
- [Decoded thread-13 wire format](#decoded-thread-13-wire-format)
- [Exit-info publication and wire format](#exit-info-publication-and-wire-format)
- [Still open](#still-open)
- [Why no more reboot was requested](#why-no-more-reboot-was-requested)
- [Final verification](#final-verification-historical-kext-fcf902db-f14e-3cf5-8c51-ac966d9f7499-03x)

## Verified on live boots

| Item | Result |
| --- | --- |
| `hv_vm_create(HV_VM_ACCEL_APIC)` with `amdhv_apic=1` | `ok` |
| Task trap 10 op codes | `0x6a`–`0x7a` mapped; AT-PIC/IOAPIC/LAPIC state, IRQ, MSI, bus frequency |
| Task trap 11 | `hv_vm_lapic_msi` = `(data << 32) | addr` |
| `hv_ioapic_state_ext_t` layout | `version(4) + pad(4) + state(272)` → state at `+8`, **not** `+4` |
| `hv_apic_state_ext_t` layout | state at `+8`; `hv_atpic_state_ext_t` state at `+4` |
| Guest interrupt delivery | `--apic-run`: IRQ0 → vector `0x30`, guest exits at handler RIP `0x1200` |
| SMAP panic | caused by `memcpy` to a user pointer in get_state; fixed with `copyout`/`copyin` via a kernel buffer |
| Failures after last reboot | `vmInvalidExits`, `assertFailures`, `enableFailures`, `vmFpuMismatches` = 0 |
| Full probe | `79 of 79`, `amdhv-smoke` `PASS`, `make test` 18/18 (at the time; the tree now runs 25 host tests) |
| `apic_read`/`write` wire decode (2026-12-09) | bit-stream layout below; LDR/TPR round-trips verified live (`write 0xD0=0x80123456` → `read 0xD0=0x80123456`) |
| Compatibility batch (2026-12-25, 0.7.4, UUID `C10A2BD6`) | `make test` 25/25; `--cpuid-mask` PASS (leaf 7.0 ECX `0xffffffe7`, Fn8000_0007 EDX `0xf7ffffff`, Fn8000_000A EDX `0x14e9`, other leaves/subleaves unchanged); `--exitinfo` six helpers `HV_ERROR`/code 0, `--exitinfo-mmio` code 7 value `0x10000` + code 4 vec `0x30`, `--exitinfo-init` code 2 bitmap `0x1000` then code 3 RIP `0x8000`, `--exitinfo-gp` code 5 vec `0xd` valid 1 err 0 restart 0, `--apic-mmio-paging` code 7 value `0x55` then code 4 vec `0x30`, `--apic-mmio` EAX `0x55` at RIP `0x1008`; failure counters 0 |

## Decoded thread-13 wire format

Pointer words are shifted left 8; low byte is a tag:

Pointer words are shifted left 8; low byte is a tag. Read/write/ctrl/trigger_lvt pack their
argument into the same stream (decoded live 2026-12-09 by logging the raw words for calls with
distinct known values): byte 0 = sub-op, bytes 1–2 = arg16 (APIC offset / ctrls / LVT flavor),
bits 40–71 = the 32-bit value (`apic_write` only, crossing w0/w1), result pointer at bit 72
(`w1 >> 8`). Matching a 16-bit tag conflates arg16's low byte with the tag and breaks every
offset except 0x80 — that was the earlier decoder's bug.

| Tag | Call | Notes |
| --- | --- | --- |
| `0` | `hv_vcpu_inject_extint` | no vector supplied (all words zero) |
| `1` (`0x8001` at offset 0x80) | `hv_vcpu_apic_read` | arg16 = offset; result pointer = `w1 >> 8` |
| `2` (`0x8002` at offset 0x80) | `hv_vcpu_apic_write` | arg16 = offset; value at bits 40–71; bool pointer = `w1 >> 8` |
| `0xe003` | `hv_vcpu_apic_put_state` | pointer = `w0 >> 8`; ext state at `+8` |
| `0xe004` | `hv_vcpu_apic_get_state` | same |
| `6` | `hv_vcpu_apic_ctrl` | ctrls in arg16 (bits 8–15) |
| `7` | `hv_vcpu_apic_trigger_lvt` | flavor in arg16 (1 = TIMER) |
| `5` | LSC enter / invalidate | no-op (no AMD equivalent) |

Captured `apic_write` words (offset 0x80): value `0x11223344` → `w0=0x2233440000008002`,
`w1&0xFF=0x11`; value `0xAABBCCDD` → `w0=0xbbccdd0000008002`, `w1&0xFF=0xaa`. I.e. the value's
top byte lands in `w1`'s low byte and the result pointer starts at bit 72. `apic_ctrl` with
`IOAPIC_EOI|NO_TIMER` (0xC) → `w0=0xc06`; `trigger_lvt(TIMER)` → `w0=0x107`.

Conclusion (updated): the offset/value **are** present as plain fields once the bit-stream
layout is known. `hv_vcpu_apic_read`/`write` are implemented for real on opt-in VMs (gated on
the accel flag, `HV_UNSUPPORTED` on default VMs), with `no_side_effect` reported from the
register model's applied/not-applied result.
`get_state`/`put_state` use the stable SDK struct layout and are implemented for real.

## Exit-info publication and wire format

The framework's six exit-info helpers (`hv_vcpu_exit_info` plus the five event-specific helpers)
decode one record from the vCPU read-only page. The provider publishes it instead of leaving a
stale or pre-seeded value. Current behavior:

| Event | Code | Payload |
| --- | --- | --- |
| No event (ordinary LAPIC/IOAPIC read or write, HLT, ...) | `0` | cleared record; all six helpers answer `HV_ERROR` |
| ICR INIT write | `2` (`INIT_AP`) | target vCPU bitmap (`uint64`) |
| ICR SIPI write | `3` (`STARTUP_AP`) | target vCPU bitmap and startup RIP (`vector << 12`) |
| LAPIC `0x0B0` EOI or IOAPIC EOI window (`IOREGSEL=0x10`, `IOWIN=0x10`) | `4` (`IOAPIC_EOI`) | retired vector in the low byte |
| APIC MMIO read served in-kernel | `7` (`APIC_ACCESS_READ`) | 32-bit read value |
| APIC write rejected by `writeReg()` (read-only/unknown offset) | `5` (`INJECT_EXCP`) | vector 13 (#GP), `valid=1`, error code 0, restart flag 0 |

Wire offsets recovered from the framework's helpers:

- `+0x20`: exit-info code (32-bit).
- `+0x48`: an event-dependent union — a 64-bit target bitmap for INIT/SIPI, a 32-bit read value
  for `APIC_ACCESS_READ`, or a byte vector for EOI/`INJECT_EXCP`.
- `+0x49`: `valid` byte, used only by `INJECT_EXCP` (do not write it for other events).
- `+0x4c`: error code (32-bit, `INJECT_EXCP`).
- `+0x50`: startup RIP (64-bit); for `INJECT_EXCP` the low byte is the restart flag.

Earlier notes here and in the checklist put the INIT/SIPI bitmap at `+0x28`; that was wrong and
has been corrected. The old encoder also wrote `ro[0x49]=valid` for every event, which truncated
read values whose second byte was nonzero (for example `0x10100` became `0x10000`). Both are fixed
in `AMDHVShared.h` and covered by `tests/exitinfo_test.cpp`, together with `ApicExitInfo.hpp`'s
empty-default and event builders. The fixed encoder was live-validated on 2026-12-25:
`--exitinfo` returned `HV_ERROR`/code 0 for all six helpers with no event; `--exitinfo-mmio`
returned code 7 with value `0x10000` (the default masked IOAPIC RTE) and code 4 with vector
`0x30`; `--exitinfo-init` returned code 2 with bitmap `0x1000`, then code 3 with bitmap `0x1000`
and startup RIP `0x8000`; `--exitinfo-gp` returned code 5 with vector `0xd`, `valid=1`, error 0,
restart 0. The host test additionally covers a read value (`0x10100`) whose second byte is nonzero.

## Still open

1. **Remaining APIC gaps.** The build accepts all 32 APIC calls; `apic_read`/`write` are real
   (see above). Still open: LSC sub-ops are accepted no-ops (no AMD equivalent);
   `inject_extint` delivers only the 8259A model's pending vector on opt-in VMs (the encoding
   carries no vector, and Apple's stored-vector model is not replicated); no APIC timer runs,
   so `hv_vm_set_apic_bus_freq` only records the value and `HV_APIC_CTRL_NO_TIMER` behavior is
   inherent; `apic_ctrl`'s `EOI_ICR_TPR`/`GUEST_IDLE` MSR paths are not modelled. Confirm with
   `amdhv-probe --apic` showing no `HV_ERROR` besides the five event-specific
   `hv_vcpu_exit_*` helpers it probes.
2. **Exit-info live validation is complete for this batch.** The six `hv_vcpu_exit_*` helpers
   are framework decoders, not provider traps; the provider publishes the payload at the ro-page
   offsets above. Host tests cover the cleared default, INIT/SIPI/EOI/APIC-read/`INJECT_EXCP`
   builders and the corrected wire encoder. On 2026-12-25 the reloaded 0.7.4 kext (UUID
   `C10A2BD6`) passed `--exitinfo` (all six `HV_ERROR`, code 0), `--exitinfo-mmio` (code 7 value
   `0x10000`, code 4 vector `0x30`), `--exitinfo-init` (code 2 bitmap `0x1000`; code 3 bitmap
   `0x1000`, RIP `0x8000`) and `--exitinfo-gp` (code 5, vector `0xd`, `valid=1`, error 0,
   restart 0).
3. **Guest-visible LAPIC/IOAPIC MMIO is a safety net; paging path live-validated.**
   `kext/Source/arch/ApicMmio.hpp` and `tests/apic_mmio_test.cpp` decode absolute MOV forms for the
   LAPIC (`0xFEE00000`) and IOAPIC IOREGSEL/IOWIN (`0xFEC00000`/`+0x10`). With `DecodeAssists`, the
   faulting instruction bytes come from VMCB `0xD1` and work with guest paging enabled; without it,
   the fallback reads guest memory only when paging is off. The NPF path serves only when the
   decoded address equals the faulting GPA. On 2026-12-25 the `--apic-mmio` probe (real mode with
   CS/DS limits raised to 4 GiB) passed with `EAX=0x55` at RIP `0x1008`, and the paging-enabled
   probe (`--apic-mmio-paging`, 32-bit PSE identity map plus DecodeAssists) passed with a LAPIC TPR
   read publishing code 7/value `0x55` at RIP `0x1006`, then an IOAPIC EOI write publishing code
   4/vector `0x30` at RIP `0x1016`. Both probes exercise the in-kernel path.
4. The APIC work is merged into `main` (PR #6 / `release/v0.3.0`); the live gaps above still mean
    this is not claimed as full compatibility.

## Why no more reboot was requested

The last debug builds each needed a reboot to learn one more pointer level. All that information is
now consolidated here and in the tree, so the next reboot is for one combined verification, not for
another discovery step.

## Final verification (historical kext `FCF902DB-F14E-3CF5-8C51-AC966D9F7499`, 0.3.x)

- UUID of the loaded kext matches the built kext exactly.
- `amdhv-probe --apic`: 31 calls answer `ok`; only the five event-specific `hv_vcpu_exit_*` helpers answer `HV_ERROR`.
- `amdhv-probe --apic-run`: still exits at `RIP 0x1200` (guest interrupt delivered).
- `amdhv-probe`: `79 of 79`, `hv_vm_create(HV_VM_ACCEL_APIC)` `ok`, 64/64 vCPU, deadline exit 52.
- `amdhv-smoke`: `PASS`; `make test`: 18/18 at the time (tree now: 25 host tests).
- All failure counters (`vmInvalidExits`, `assertFailures`, `enableFailures`, `vmFpuMismatches`) are 0.
- EOI and I/O APIC MMIO changes are in this build; the guest APIC pages are mapped by Apple's
  framework, so the NPF fallback is not exercised by the current probes.

## Related

- [COMPATIBILITY_CHECKLIST.md](COMPATIBILITY_CHECKLIST.md#15-apic-family-33--opt-in) — per-call APIC
  status in the full API matrix.
- [CAPABILITIES.md](CAPABILITIES.md) — the probe-oriented API view.
- [SHIPPING.md](SHIPPING.md) — why APIC stays opt-in in a release.
- [docs index](README.md) — the full documentation map.
