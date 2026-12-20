# AMDHV documentation

Developer index. Start with the root [README](../README.md) for what AMDHV is, requirements,
build and install, then follow the page that matches your task.

All commands are shown relative to the repo root. Build output lives in `build/`.

## New to the project

- [Root README](../README.md) — overview, requirements, build, install, boot-args, limits.
- [CPU_SUPPORT.md](CPU_SUPPORT.md) — Zen family coverage (capability-based) mapped to the
  InstLatx64 AuthenticAMD CPUID reference.
- [INSTALL_TO_EFI.md](INSTALL_TO_EFI.md) — manual OpenCore install, verification and rollback.
- [COMPATIBILITY_CHECKLIST.md](COMPATIBILITY_CHECKLIST.md) — what the kext implements today, with
  evidence and the open-work register.
- [XNU_COMPATIBILITY_MATRIX.md](XNU_COMPATIBILITY_MATRIX.md) — exact macOS/XNU identity capture,
  source-review evidence and per-build approval criteria.
- [PROVIDER_LIFECYCLE_AUDIT.md](PROVIDER_LIFECYCLE_AUDIT.md) — trap/callback takeover, dispatch,
  unregister and teardown race findings.

## Run a VM client

- [CLIENTS.md](CLIENTS.md) — client index, shared verification method and common pitfalls.
- [DOCKER_DESKTOP.md](DOCKER_DESKTOP.md) — Docker Desktop (Virtualization.framework).
- [KIRI.md](KIRI.md) — Kiri (Virtualization.framework).
- [COLIMA.md](COLIMA.md) — colima `--vm-type vz` (Virtualization.framework).
- [VIRTUALBOX.md](VIRTUALBOX.md) — VirtualBox (Hypervisor.framework).
- [ANDROID_STUDIO.md](ANDROID_STUDIO.md) — Android Studio emulator (Hypervisor.framework).
- [QEMU.md](QEMU.md) — QEMU `-accel hvf`, including Windows 10/11.

## Understand the implementation

- [CAPABILITIES.md](CAPABILITIES.md) — what each public Hypervisor.framework call answers, and the
  live probe command that prints it.
- [COMPATIBILITY_CHECKLIST.md](COMPATIBILITY_CHECKLIST.md) — the long form: API-by-API status, AMD
  SVM feature matrix, client results, limits and open work.
- [APIC_PENDING.md](APIC_PENDING.md) — APIC wire format recovered from live probes and the gaps that
  remain.
- [decisions/ADR-001-kext-source-layout.md](decisions/ADR-001-kext-source-layout.md) — why the kext
  sources are grouped the way they are.
- [decisions/ADR-002-host-testing-strategy.md](decisions/ADR-002-host-testing-strategy.md) — why
  host-testable logic is header-only and how coverage is measured.

## Release and operations

- [SHIPPING.md](SHIPPING.md) — release runbook: feature flags, staged rollout, monitoring, rollback.
- [SLEEP_S3.md](SLEEP_S3.md) — why the host wakes from S3, the wake source, and the counter acceptance run.
- [CHANGELOG.md](../CHANGELOG.md) — what changed in each release.

## Status vocabulary

`COMPATIBILITY_CHECKLIST.md` and `CAPABILITIES.md` use the same words:

| Word | Meaning |
| --- | --- |
| **Yes** | Real code path, covered by a host test and/or a live probe. |
| **Framework** | Answered by Hypervisor.framework itself; no kext trap. |
| **Opt-in** | Real handler, reachable only with `amdhv_apic=1`. |
| **No-op** | Returns success but has no VM effect; kept for compatibility. |
| **No** | Stub or unsupported; the client sees `HV_UNSUPPORTED` / `HV_ERROR`. |
| **n/a** | Not applicable to the SVM/native-provider design. |

## Keeping docs current

- The version comes from the `v*` tag, not a hand-edited number; `kext/Makefile` stamps it into the
  built `Info.plist`.
- Test counts and symbol counts belong to a specific build. When you update them, date the change or
  mark the older figure as historical instead of silently replacing it.
- Prefer one canonical home per fact: install steps in `INSTALL_TO_EFI.md`, API answers in
  `CAPABILITIES.md`, evidence and open work in `COMPATIBILITY_CHECKLIST.md`.
