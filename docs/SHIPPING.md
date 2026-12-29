# Shipping AMDHV (release runbook)

This runbook applies the shipping-and-launch checklist to a kernel extension. AMDHV is not a web
service: there is no canary fleet or health endpoint. The equivalents are boot-args (feature flags),
`amdhv-info` counters (monitoring), and a known-good EFI (rollback). **Nothing here is a deployment
action by itself** — each stage needs a human decision.

## Contents

- [1. Current state](#1-current-state-evidence-not-intent)
- [2. Feature flags](#2-feature-flags-boot-args)
- [3. Staged rollout](#3-staged-rollout)
- [4. Monitoring and observability](#4-monitoring-and-observability)
- [5. Rollback plan](#5-rollback-plan)
- [6. Pre-launch sign-off](#6-pre-launch-sign-off)
- [7. Client retest history](#7-client-retest-history)

## 1. Current state (evidence, not intent)

| Gate | Evidence | Status |
| --- | --- | --- |
| Host tests | `make test`: 29/29 (includes `stats_test`, `tsc_aux_policy_test`, `run_field_layout_test`, `lazy_lookup_test`, `cpuid_policy_test`, expanded `exitinfo_test`, post-wake HLT and lock-free TSC cases) | Green |
| Kext build | Release build in `build/AMDHV.kext` (stamped 0.7.7, UUID `E7532821`); loaded hot-path/diagnostic builds (stamped 0.7.6, UUIDs `60CD0F8F` / `F9DA9F9B`) after the 2026-12-29 reboot; 404/404 imports resolve | Green |
| Public API probe | `amdhv-probe`: 79 of 79 functions observed; `--matrix`: 79 of 79 | Green |
| APIC surface | `--apic`: 27 `ok` / 32 + 4 setup/teardown `ok`, plus 5 expected `HV_ERROR` answers from the event-specific exit helpers it probes; `--apic-inject` reaches all three handlers; `--apic-run` reaches RIP `0x1200` | Green (verified 2026-12-25) |
| PIO notifier | `--pio-notifier`: add/remove `ok`, `OUT` suppressed, Mach message `addr=3f8 size=1 value=42` | Green (verified 2026-12-25) |
| Exit info | Live 2026-12-25: `--exitinfo` all six `HV_ERROR` with no event; `--exitinfo-mmio` code 7 + value `0x10000`, code 4 + `vec=0x30`; `--exitinfo-init` code 2 bitmap `0x1000`, code 3 bitmap `0x1000`/RIP `0x8000`; `--exitinfo-gp` code 5/vector `0xd`/valid 1/err 0/restart 0; `--apic-mmio-paging` code 7 `0x55`/RIP `0x1006` then code 4 `0x30`/RIP `0x1016` | Green |
| Guest CPUID filtering | Live 2026-12-25 `--cpuid-mask`: leaf 7.0 ECX `0xffffffe7`, Fn8000_0007 EDX `0xf7ffffff`, Fn8000_000A EDX `0x14e9`, unrelated leaves unchanged; `cpuid_policy_test` host coverage | Green |
| Guest delivery | `--apic-run`: IRQ0 → vector `0x30`, exit at `RIP 0x1200` | Green (verified 2026-12-25) |
| Smoke | `amdhv-smoke`: `PASS` | Green (verified 2026-12-29) |
| Host sanity | `amdhv-info info`: SVM active 12/12, 32768 ASIDs; `selftest`: 12 of 12 CPUs ok | Green (verified 2026-12-27) |
| Failure counters | `vmInvalidExits`, `assertFailures`, `enableFailures`, `vmFpuMismatches` = 0 after the 2026-12-29 hot-path validation | Green |
| Repository state | Tag `v0.7.7` (2026-12-29) marks the hot-path batch and diagnostic counters; the Release workflow builds the GitHub release assets from that tag. | **Release prepared** |
| Client re-test | 2026-11-23 0.3.0 (§7); 2026-11-28 0.5.0 covered tests/probe/selftest; 2026-12-06 0.6.0 added a live VZ guest across S3; **2026-12-27 Docker Desktop 4.103.0 (VZ) PASS on the performance fix**; **2026-12-28 Kiri 0.3.4 (VZ) LAPIC-NPF fast-path benchmark PASS**; **2026-12-29 Kiri 0.3.4 (VZ) hot-path nginx benchmark PASS**; 2026-12-25 0.7.4 retest: Kiri 0.3.4 (VZ) and QEMU 11.1.4 `-accel hvf` (CirrOS) PASS (§7) | **Partial** — VirtualBox, Android and colima unavailable; `kiri raw run` excluded (local disk lock) |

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

The steps are version-agnostic. Let `<tag>` be the release tag you are shipping (latest: `v0.7.7`).

1. **Merge and tag.** Merge the release PR into `main`, confirm `git describe --tags --abbrev=0`
   shows the intended `v*` tag, and check that `CHANGELOG.md` has a matching section. The kext
   version is stamped from the tag by `kext/Makefile`; do not edit it by hand. Push the tag.
2. **Baseline deploy (flag off).** Build the kext (`make kext tools`) and install it to OpenCore
   with only the two required boot-args. Verify `amdhv-smoke`, `amdhv-probe --matrix`, `amdhv-info
   selftest`, the failure counters, and the clients you can run (VZ/Kiri, VirtualBox, Android, QEMU
   Linux). This is the production gate.
3. **Beta gate (flag on).** On a small set of test hosts add `amdhv_apic=1`, then run `--apic`,
   `--apic-run`, `--apic-mmio`, `--apic-mmio-paging`, `--exitinfo`, `--exitinfo-mmio`,
   `--exitinfo-init` and `--exitinfo-gp`. Monitor for one boot cycle and one guest session. All
   listed probes were live-validated on the 2026-12-25 reloaded kext (UUID `C10A2BD6`).
4. **Publish.** Only if baseline and beta are green. Keep `amdhv_apic` opt-in; "full rollout" means
   users can run `<tag>`, not that every host enables APIC.

Advance criteria: all failure counters remain 0, no new panic log, `amdhv-smoke` PASS, probe 79/79.
Hold/investigate on any nonzero counter or a client regression. Roll back on a kernel panic or a
counter spiking above zero.

## 4. Monitoring and observability

- `amdhv-info stats`: `vmInvalidExits`, `assertFailures`, `enableFailures`, `vmFpuMismatches` must be 0.
- `amdhv-info log` / panic log: no new AMDHV frames after a guest run.
- `amdhv-info info`: SVM active on all logical CPUs after boot and after wake.
- Sleep/wake: S3 is verified with a live guest (see COMPATIBILITY_CHECKLIST.md); check
  `sleepEvents` / `wakeEvents` after any S3 run. S4/hibernation remains untested.

## 5. Rollback plan

**Triggers**: kernel panic; any failure counter > 0; a client that previously worked fails to boot;
S3 wake regression.

1. Immediate kill switch: remove `amdhv_apic=1` from `boot-args` (one reboot), or add `-amdhv_off`
   to disable the kext entirely (one reboot).
2. Kext rollback: install the previous release kext from the GitHub release, or rebuild it with
   `git checkout <previous-tag> && make kext && ./scripts/install-to-efi.sh <EFI>`. The installer
   keeps `config.plist.amdhv-backup`; keep a copy of the previous `AMDHV.kext` before replacing it.
3. Verify: `kmutil showloaded | grep AMDHV`, `amdhv-info selftest`, `amdhv-smoke`, counters.

Time to rollback: flag change < 5 min including reboot; kext replacement < 15 min including reboot.
No data migration is involved — guest disks belong to the clients, not AMDHV.

## 6. Pre-launch sign-off

- [ ] Release PR merged into `main`; the `v*` tag is verified and GitHub release notes match `CHANGELOG.md`
- [ ] Baseline clients re-tested on the release build with APIC off
- [ ] Beta hosts tested with `amdhv_apic=1`
- [ ] Failure counters still 0 after one hour of real guest use
- [ ] Previous release kext and config backup verified present
- [ ] Documentation updated: README boot-args table, CAPABILITIES, COMPATIBILITY_CHECKLIST, APIC_PENDING

## 7. Client retest history

### 2026-12-29 — AMDHV 0.7.6 hot-path build (UUID `60CD0F8F`, diagnostic `F9DA9F9B`)

The kext validated in this run was stamped `0.7.6` (UUID `60CD0F8F`); `v0.7.7` releases that code
with the updated version stamp. The diagnostic build `F9DA9F9B` adds exit-reason and LAPIC MMIO
offset counters on top of the same hot path.

| Client | Result | Evidence |
| --- | --- | --- |
| Kiri 0.3.4 (VZ) | **Pass** | nginx 1.26.2 source rebuild (`docker buildx build --no-cache`, 3 configure/make passes): 6 runs on `60CD0F8F`, median 43.05 s (range 40.63-83.02 s, one outlier); per-build median `vmExits` +1.11M vs +2.16M on `0A9D9262`. Diagnostic `F9DA9F9B`: 3 runs 34.98-38.09 s, `amdhv-smoke` PASS, `amdhv-probe --matrix` 79/79, failure counters 0. LAPIC NPF histogram: `0x080-0x0BF`, `0x300-0x33F`, `0x380-0x3BF` dominate (~88% already handled by the opt-in in-kernel APIC handler). |
| Docker Desktop 4.103.0 (VZ) | **Not re-tested** | Last live pass was the 2026-12-27 performance fix (below); this batch changes the run path and counters only. |
| QEMU 11.1.4 `-accel hvf` | **Not re-tested** | Last live pass was the 2026-12-25 compatibility build (below). |
| S3 wake | **Policy tests only** | Live suspend/resume was last exercised on 2026-12-06; this run did not suspend the host. |

### 2026-12-27 — AMDHV 0.7.5 performance-fix build (UUID `D4B4726B`)

The kext validated in this run was stamped `0.7.5` (UUID `D4B4726B`); `v0.7.6` releases that code
with the updated version stamp. The run validated the HLT backoff gate and lock-free TSC fast path.

| Client | Result | Evidence |
| --- | --- | --- |
| Docker Desktop 4.103.0 (VZ) | **Pass** | Server 29.10.2, guest `7.0.14-linuxkit`; engine `linux/virtualization-framework` ready after 7.505 s (hypervisor process up 1.177 s), daemon ready after 7.493 s. `docker run -d` 0.78 s, `docker exec true` 0.18-0.32 s, 200x `/bin/true` 0.30-0.33 s, `docker exec ... sleep 2` 2.17-2.18 s. Guest loadavg idle 0.05, VZ CPU idle ~3.9%. `amdhv-smoke` PASS, SVM active 12/12, `vmInvalidExits`/`assertFailures`/`enableFailures`/`vmFpuMismatches` all 0. |
| Kiri 0.3.4 / QEMU 11.1.4 | **Not re-tested** | Last live pass was the 2026-12-25 compatibility build (below); the performance fix changes sleep policy and TSC locking only. |
| S3 wake | **Policy tests only** | Post-wake HLT backoff and sync-generation tests pass; live suspend/resume was not re-exercised in this run. |

### 2026-12-25 — AMDHV 0.7.4 compatibility build (UUID `C10A2BD6`)

The kext validated in this run was stamped `0.7.4` (UUID `C10A2BD6`); `v0.7.5` releases that
validated code with the updated version stamp.

| Client | Result | Evidence |
| --- | --- | --- |
| Kiri 0.3.4 (VZ) | **Pass** | Kiri's 12-vCPU VZ VM booted after the 2026-12-25 reboot on 0.7.4 (`VM 1`, all 12 vCPUs created at 25.5 s). Fresh `kiri run --rm alpine:latest` printed `KIRI_GUEST_OK`, `Linux 6.18.58 x86_64`; guest CPU flags contained neither `pku` nor `ospke`. `vmCreates` stayed unchanged, `vmRuns`/`vmExits` grew, failure counters 0. |
| QEMU 11.1.4 `-accel hvf` | **Pass** | CirrOS 0.6.1 (2 vCPU, 512 MiB, virtio disk, snapshot) booted Linux 5.15.0-48 to `cirros login:` on ttyS0; no kernel panic. `vmCreates` 31 -> 33, failure counters 0. The Alpine 3.22 virt ISO reached the kernel banner but its serial console did not reach a login prompt before timeout, so CirrOS is the recorded guest. |
| `kiri raw run` | **Excluded** | Still fails before VM creation with `data disk .../Kiri/vm/data.img is still locked by a stopping VM` while the Kiri daemon VM is running (`vmCreates` unchanged); local Kiri disk lock, not an AMDHV result. |
| VirtualBox | **Blocked** | `/usr/local/bin/VBoxManage` wrapper exists but `/Applications/VirtualBox.app` is gone. |
| Android emulator | **Blocked** | No emulator binary/AVD installed. |
| Docker Desktop / colima | **Blocked** | Not installed on this host. |

### 2026-11-23 — AMDHV 0.3.0 (UUID `FCF902DB`)

| Client | Result | Evidence |
| --- | --- | --- |
| VZ via Kiri | **Pass** | `kiri daemon` + `com.apple.Virtualization.VirtualMachine` running; 4 containers healthy; `kiri exec fg-proxy …` printed `Linux 6.18.58 x86_64`; `kiri run --rm alpine:latest …` printed `RUN_GUEST_OK`. `vmExits` advanced by ~250k across the two runs, `vmInvalidExits` stayed 0. |
| `kiri raw run` | **Excluded** | Failed before VM creation with `Invalid virtual machine configuration. The storage device attachment is invalid` (`vmCreates` unchanged) — a local Kiri config problem, not an AMDHV result. |
| VirtualBox | **Blocked** | `/usr/local/bin/VBoxManage` wrapper exists but `/Applications/VirtualBox.app` is gone. |
| QEMU `-accel hvf` | **Blocked** | No `qemu-system-x86_64` anywhere on this host. |
| Android emulator | **Blocked** | No emulator binary/AVD installed. |

For the 2026-11-23 run: `kern.hv_support=1`; failure counters remained 0; the only recent panic
file was the older SMAP one from 17:16, already fixed and documented.

## Related

- [README](../README.md) — build, install and boot-args.
- [COMPATIBILITY_CHECKLIST.md](COMPATIBILITY_CHECKLIST.md) — detailed evidence behind the gates.
- [INSTALL_TO_EFI.md](INSTALL_TO_EFI.md) — install and rollback steps.
- [CHANGELOG.md](../CHANGELOG.md) — release notes.
- [docs index](README.md) — the full documentation map.
