# Docs index

Start at [root README](../README.md) for build/install. Use this page to find the right doc.

## Setup / use

- [INSTALL_TO_EFI.md](INSTALL_TO_EFI.md) — manual OpenCore install, verify, rollback.
- [CLIENTS.md](CLIENTS.md) — client index + shared verification.
- [DOCKER_DESKTOP.md](DOCKER_DESKTOP.md) / [KIRI.md](KIRI.md) / [COLIMA.md](COLIMA.md) / [VIRTUALBOX.md](VIRTUALBOX.md) / [ANDROID_STUDIO.md](ANDROID_STUDIO.md) / [QEMU.md](QEMU.md) — per-client guides.

## Compatibility / status

- [CAPABILITIES.md](CAPABILITIES.md) — per-`hv_*` call answer (canonical) + `amdhv-probe`.
- [COMPATIBILITY_CHECKLIST.md](COMPATIBILITY_CHECKLIST.md) — API/SVM/client evidence and open gaps.
- [CPU_SUPPORT.md](CPU_SUPPORT.md) — Zen family coverage (capability-based).
- [XNU_COMPATIBILITY_MATRIX.md](XNU_COMPATIBILITY_MATRIX.md) — macOS/XNU capture and approval criteria.
- [APIC_PENDING.md](APIC_PENDING.md) — APIC wire format and remaining gaps.
- [SLEEP_S3.md](SLEEP_S3.md) — S3 wake behavior, diagnostics, acceptance script.

## Internals / release

- [decisions/ADR-001-kext-source-layout.md](decisions/ADR-001-kext-source-layout.md) — source layout.
- [decisions/ADR-002-host-testing-strategy.md](decisions/ADR-002-host-testing-strategy.md) — host-test strategy.
- [PROVIDER_LIFECYCLE_AUDIT.md](PROVIDER_LIFECYCLE_AUDIT.md) — provider lifecycle audit.
- [SHIPPING.md](SHIPPING.md) — release runbook.
- [CHANGELOG.md](../CHANGELOG.md) — release history.

## Status words

Used in `CAPABILITIES.md` / `COMPATIBILITY_CHECKLIST.md`:

| Word | Meaning |
| --- | --- |
| **Yes** | Implemented; tested/probed. |
| **Framework** | Handled by Hypervisor.framework (no kext trap). |
| **Opt-in** | Works with `amdhv_apic=1`. |
| **No-op** | Returns success, no VM effect. |
| **No** | Unsupported/stub (`HV_UNSUPPORTED`/`HV_ERROR`). |
| **n/a** | Not applicable to SVM/native provider. |

## Doc hygiene

- Version comes from `v*` tag (`kext/Makefile` stamps `Info.plist`).
- Date/label historical test counts; don't silently replace.
- One canonical home per fact: install → `INSTALL_TO_EFI.md`, API → `CAPABILITIES.md`, evidence/gaps → `COMPATIBILITY_CHECKLIST.md`.
