# Shipping AMDHV (release runbook)

This runbook applies the shipping-and-launch checklist to a kernel extension. AMDHV is not a web
service: there is no canary fleet or health endpoint. The equivalents are boot-args (feature flags),
`amd-info` counters (monitoring), and a known-good EFI (rollback). **Nothing here is a deployment
action by itself** — each stage needs a human decision.

## Contents

- [1. Current state](#1-current-state-evidence-not-intent)
- [2. Feature flags](#2-feature-flags-boot-args)
- [3. Staged rollout](#3-staged-rollout)
- [4. Monitoring and observability](#4-monitoring-and-observability)
- [5. Rollback plan](#5-rollback-plan)
- [6. Pre-launch sign-off](#6-pre-launch-sign-off)
- [7. Client retest history](#7-client-retest-history-2026-11-23-kext-fcf902db-030)

## 1. Current state (evidence, not intent)

| Gate | Evidence | Status |
| --- | --- | --- |
| Host tests | `make test`: 22/22 (`host_test` … `exitinfo_test`) | Green |
| Kext build | `make kext`, `check-kext-symbols`: 398/398 symbols resolve | Green |
| Public API probe | `hvf-probe`: 79 of 79 functions observed; `--matrix`: 79 of 79 | Green |
| APIC surface | `--apic`: 27 `ok` / 32 + 4 setup/teardown `ok`, 5 `HV_ERROR`; `--apic-inject` reaches all three handlers | Green (last recorded 2026-11-26) |
| PIO notifier | `--pio-notifier`: add/remove `ok`, `OUT` suppressed, Mach message `addr=3f8 size=1 value=42` | Green (last recorded 2026-11-26) |
| Exit info | `--exitinfo`: all six `HV_ERROR` with no event; `--exitinfo-mmio`: code 7 + `0x10100`, code 4 + `vec=0x30` | Green (INIT/SIPI/#GP pending) |
| Guest delivery | `--apic-run`: IRQ0 → vector `0x30`, exit at `RIP 0x1200` | Green (last recorded 2026-11-26) |
| Smoke | `hvf-smoke`: `PASS` | Green |
| Host sanity | `amd-info info`: SVM active 12/12, 32768 ASIDs; `selftest`: 12 of 12 CPUs ok | Green |
| Failure counters | `vmInvalidExits`, `assertFailures`, `enableFailures`, `vmFpuMismatches` = 0 | Green |
| Repository state | `v0.5.0` tag at `c90e6c6`; `HEAD` carries the macOS 26 validation and compiler-stamp commits after it. GitHub release assets are not verifiable from the repo. | **Check before publishing** |
| Client re-test | Recorded 2026-11-23 on the 0.3.0 kext (§7); the 2026-11-28 0.5.0 run covered tests, probe and selftest, not clients | **Partial** |

The `v*` tag is the source of truth for the version. `kext/Makefile` writes it into the built
`Info.plist`; the value committed in `kext/Info.plist` is only a fallback for source archives
(`git archive` has no `.git`). Tagging needs no manual version edit.

## 2. Feature flags (boot-args)

| Flag | Default | Purpose | Owner / expiry |
| --- | --- | --- | --- |
| `amdhv_enable_svm=1`, `amdhv_hv=1` | off | Required to run at all | Permanent config |
| `amdhv_apic=1` | **off** | Opt in to `hv_vm_create(HV_VM_ACCEL_APIC)` and the in-kernel APIC path | Keep opt-in until APIC semantics are complete; no target date |
| `amdhv_tpr_shadow=0` | offered | Hide TPR shadow from guests | Debug only |
| `amdhv_asid=0` | on | Disable per-vCPU ASIDs, full flushes | Debug only |
| `amdhv_hv_sysctl=0` | set to 1 | Leave `kern.hv_support` alone | Debug only |
| `amdhv_selftest=1` | off | Verify SVM after enable and wake | Diagnostics |
| `amdhv_fpu_check=1` | off | Compare host FPU state after every exit | Diagnostics |
| `amdhv_loglevel=N` / `amdhv_iolog=N` | info | Kernel log levels | Diagnostics |
| `-amdhv_off` | absent | Kill switch: kext loads but does nothing | Emergency, permanent |

The full, user-facing table is in the [README boot-args section](../README.md#boot-args). Rule:
ship code with `amdhv_apic=0` (default). The APIC path is a beta gate, not a default rollout. Test
both states in CI terms: the full probe runs with the default VM, `--apic*` runs with the flag on.

## 3. Staged rollout

The steps are version-agnostic. Let `<tag>` be the release tag you are shipping; the current tree is
`v0.5.0`.

1. **Merge and tag.** Merge the release PR into `main`, confirm `git describe --tags --abbrev=0`
   shows the intended `v*` tag, and check that `CHANGELOG.md` has a matching section. The kext
   version is stamped from the tag by `kext/Makefile`; do not edit it by hand. Push the tag.
2. **Baseline deploy (flag off).** Build the kext (`make kext tools`) and install it to OpenCore
   with only the two required boot-args. Verify `hvf-smoke`, `hvf-probe --matrix`, `amd-info
   selftest`, the failure counters, and the clients you can run (VZ/Kiri, VirtualBox, Android, QEMU
   Linux). This is the production gate.
3. **Beta gate (flag on).** On a small set of test hosts add `amdhv_apic=1`, then run `--apic`,
   `--apic-run` and `--apic-mmio`. Monitor for one boot cycle and one guest session.
4. **Publish.** Only if baseline and beta are green. Keep `amdhv_apic` opt-in; "full rollout" means
   users can run `<tag>`, not that every host enables APIC.

Advance criteria: all failure counters remain 0, no new panic log, `hvf-smoke` PASS, probe 79/79.
Hold/investigate on any nonzero counter or a client regression. Roll back on a kernel panic or a
counter spiking above zero.

## 4. Monitoring and observability

- `amd-info stats`: `vmInvalidExits`, `assertFailures`, `enableFailures`, `vmFpuMismatches` must be 0.
- `amd-info log` / panic log: no new AMDHV frames after a guest run.
- `amd-info info`: SVM active on all logical CPUs after boot and after wake.
- Sleep/wake remains a documented untested path: check `sleepEvents` / `wakeEvents` only after a
  real S3 run; do not claim it from the code fix alone.

## 5. Rollback plan

**Triggers**: kernel panic; any failure counter > 0; a client that previously worked fails to boot;
S3 wake regression.

1. Immediate kill switch: remove `amdhv_apic=1` from `boot-args` (one reboot), or add `-amdhv_off`
   to disable the kext entirely (one reboot).
2. Kext rollback: install the previous release kext from the GitHub release, or rebuild it with
   `git checkout <previous-tag> && make kext && ./scripts/install-to-efi.sh <EFI>`. The installer
   keeps `config.plist.amdhv-backup`; keep a copy of the previous `AMDHV.kext` before replacing it.
3. Verify: `kmutil showloaded | grep AMDHV`, `amd-info selftest`, `hvf-smoke`, counters.

Time to rollback: flag change < 5 min including reboot; kext replacement < 15 min including reboot.
No data migration is involved — guest disks belong to the clients, not AMDHV.

## 6. Pre-launch sign-off

- [ ] Release PR merged into `main`; the `v*` tag is verified and GitHub release notes match `CHANGELOG.md`
- [ ] Baseline clients re-tested on the release build with APIC off
- [ ] Beta hosts tested with `amdhv_apic=1`
- [ ] Failure counters still 0 after one hour of real guest use
- [ ] Previous release kext and config backup verified present
- [ ] Documentation updated: README boot-args table, CAPABILITIES, COMPATIBILITY_CHECKLIST, APIC_PENDING

## 7. Client retest history (2026-11-23, kext `FCF902DB`, 0.3.0)

| Client | Result | Evidence |
| --- | --- | --- |
| VZ via Kiri | **Pass** | `kiri daemon` + `com.apple.Virtualization.VirtualMachine` running; 4 containers healthy; `kiri exec fg-proxy …` printed `Linux 6.18.58 x86_64`; `kiri run --rm alpine:latest …` printed `RUN_GUEST_OK`. `vmExits` advanced by ~250k across the two runs, `vmInvalidExits` stayed 0. |
| `kiri raw run` | **Excluded** | Failed before VM creation with `Invalid virtual machine configuration. The storage device attachment is invalid` (`vmCreates` unchanged) — a local Kiri config problem, not an AMDHV result. |
| VirtualBox | **Blocked** | `/usr/local/bin/VBoxManage` wrapper exists but `/Applications/VirtualBox.app` is gone. |
| QEMU `-accel hvf` | **Blocked** | No `qemu-system-x86_64` anywhere on this host. |
| Android emulator | **Blocked** | No emulator binary/AVD installed. |

`kern.hv_support=1`; failure counters remain 0; no new AMDHV panic since this boot (the only
recent panic file is the older SMAP one from 17:16, already fixed and documented).

## Related

- [README](../README.md) — build, install and boot-args.
- [COMPATIBILITY_CHECKLIST.md](COMPATIBILITY_CHECKLIST.md) — detailed evidence behind the gates.
- [INSTALL_TO_EFI.md](INSTALL_TO_EFI.md) — install and rollback steps.
- [CHANGELOG.md](../CHANGELOG.md) — release notes.
- [docs index](README.md) — the full documentation map.
