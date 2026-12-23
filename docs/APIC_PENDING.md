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

## Contents

- [Verified on live boots](#verified-on-live-boots)
- [Decoded thread-13 wire format](#decoded-thread-13-wire-format)
- [Still open](#still-open)
- [Why no more reboot was requested](#why-no-more-reboot-was-requested)
- [Final verification](#final-verification-kext-fcf902db-f14e-3cf5-8c51-ac966d9f7499)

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
| Full probe | `79 of 79`, `amdhv-smoke` `PASS`, `make test` 18/18 (at the time; the current tree runs 23) |
| `apic_read`/`write` wire decode (2026-12-09) | bit-stream layout below; LDR/TPR round-trips verified live (`write 0xD0=0x80123456` → `read 0xD0=0x80123456`) |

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

## Still open

1. **Remaining APIC gaps.** The build accepts all 32 APIC calls; `apic_read`/`write` are real
   (see above). Still open: LSC sub-ops are accepted no-ops (no AMD equivalent);
   `inject_extint` delivers only the 8259A model's pending vector on opt-in VMs (the encoding
   carries no vector, and Apple's stored-vector model is not replicated); no APIC timer runs,
   so `hv_vm_set_apic_bus_freq` only records the value and `HV_APIC_CTRL_NO_TIMER` behavior is
   inherent; `apic_ctrl`'s `EOI_ICR_TPR`/`GUEST_IDLE` MSR paths are not modelled. Confirm with
   `amdhv-probe --apic` showing no `HV_ERROR` besides the five `exit_*` helpers.
2. **Five `hv_vcpu_exit_*` helpers** answer `HV_ERROR` and never reach a trap, even with
   `HV_VM_ACCEL_APIC`. They are a framework-to-client notification mechanism, not a provider call:
   the provider would have to synthesize the matching APIC exit first, and the kernel never exposes
   an API for that. A dyld interpose shim in the client process is the only remaining avenue; that is
   a separate userspace project and is explicitly out of scope here. Do not add kext stubs for them —
   the calls never arrive.
3. **No guest-visible LAPIC MMIO emulation** — APIC register access is only through the API model;
   `kext/Source/arch/ApicMmio.hpp` + `tests/apic_mmio_test.cpp` decode the two absolute MOV forms a guest uses
   for absolute APIC accesses. The NPF path now uses that decoder, but only emulates when the decoded
   address equals the faulting GPA; the instruction is read from guest memory through
   `VmShared::guestBytes()`. Both the LAPIC page (`0xFEE00000`) and the I/O APIC IOREGSEL/IOWIN
   pair (`0xFEC00000`/`+0x10`) are wired to the models. EOI writes to LAPIC `0x0B0` clear the
   highest ISR bit (host-tested), so an injected interrupt can be retired by a guest EOI.
   Live check: with `amdhv_apic=1`, the guest MOV to `0xFEE00080` completes and the following HLT
   exits at `RIP 0x1007`. EAX reads `0x160`, not the modelled TPR `0x55`: Apple's framework maps the
   LAPIC page itself in an APIC-accelerated VM, so the NPF fallback did not fire. Treat the NPF path
   as a safety net, not the primary APIC access route.
4. The APIC work is merged into `main` (PR #6 / `release/v0.3.0`); the live gaps above still mean
    this is not claimed as full compatibility.

## Why no more reboot was requested

The last debug builds each needed a reboot to learn one more pointer level. All that information is
now consolidated here and in the tree, so the next reboot is for one combined verification, not for
another discovery step.

## Final verification (kext `FCF902DB-F14E-3CF5-8C51-AC966D9F7499`)

- UUID of the loaded kext matches the built kext exactly.
- `amdhv-probe --apic`: 31 calls answer `ok`; only the five `hv_vcpu_exit_*` helpers answer `HV_ERROR`.
- `amdhv-probe --apic-run`: still exits at `RIP 0x1200` (guest interrupt delivered).
- `amdhv-probe`: `79 of 79`, `hv_vm_create(HV_VM_ACCEL_APIC)` `ok`, 64/64 vCPU, deadline exit 52.
- `amdhv-smoke`: `PASS`; `make test`: 18/18.
- All failure counters (`vmInvalidExits`, `assertFailures`, `enableFailures`, `vmFpuMismatches`) are 0.
- EOI and I/O APIC MMIO changes are in this build; the guest APIC pages are mapped by Apple's
  framework, so the NPF fallback is not exercised by the current probes.

## Related

- [COMPATIBILITY_CHECKLIST.md](COMPATIBILITY_CHECKLIST.md#15-apic-family-33--opt-in) — per-call APIC
  status in the full API matrix.
- [CAPABILITIES.md](CAPABILITIES.md) — the probe-oriented API view.
- [SHIPPING.md](SHIPPING.md) — why APIC stays opt-in in a release.
- [docs index](README.md) — the full documentation map.
