# Client guide index

AMDHV registers in place of AppleHV, so any x86 client that uses Hypervisor.framework — directly
(`hv_vm_create`) or through Virtualization.framework (`VZVirtualMachine`) — reaches the kext.
This page is the entry point for the per-client guides, the shared verification method, and the
pitfalls that are not client-specific.

**None of these clients is officially supported by this project.** The results below are
observations from one host (AMD Ryzen 5 3600 / Zen 2) with the listed client versions and the kext
version noted in each guide. Treat them as examples, not a compatibility guarantee.

## Pick a client

| If you want… | Backend | Guide |
| --- | --- | --- |
| Docker Desktop's LinuxKit engine | Virtualization.framework | [DOCKER_DESKTOP.md](DOCKER_DESKTOP.md) |
| a lightweight Docker runtime | Virtualization.framework | [KIRI.md](KIRI.md) |
| a CLI-managed Docker VM | Virtualization.framework | [COLIMA.md](COLIMA.md) |
| a Windows/Linux desktop VM | Hypervisor.framework | [VIRTUALBOX.md](VIRTUALBOX.md) |
| an Android emulator | Hypervisor.framework | [ANDROID_STUDIO.md](ANDROID_STUDIO.md) |
| a general QEMU VM (Windows 10/11) | Hypervisor.framework | [QEMU.md](QEMU.md) |

Observed results for the tested versions:

| client | backend | observed result |
| --- | --- | --- |
| Docker Desktop 4.100.0 | VZ | engine starts; containers serve traffic |
| Kiri 0.2.2 | VZ | Linux/amd64 runs natively; Docker API works |
| colima 0.10.3 | VZ | 4 vCPU/8 GiB VM starts; `docker run hello-world` succeeds |
| VirtualBox 7.2.22 | HVF | Windows 10 (64-bit) boots to desktop |
| Android Studio emulator 37.3.10 | HVF | Android 17 AVD boots; ADB, input and network work |
| QEMU 11.1.3 (`-accel hvf`) | HVF | Windows 10/11 reach Setup; Linux boots with `tsc=reliable` |

**Latest retest — 2026-12-29, AMDHV hot-path batch (0.7.6 stamps, UUIDs `60CD0F8F` / diagnostic
`F9DA9F9B`):** **Kiri 0.3.4** (VZ) passed a 6-run nginx 1.26.2 `--no-cache` rebuild benchmark
(median 43.05 s, per-build `vmExits` halved vs UUID `0A9D9262`); smoke and `--matrix` 79/79 passed
with failure counters 0. Earlier, **2026-12-25, AMDHV 0.7.4 (UUID `C10A2BD6`):** **Kiri 0.3.4**
(VZ) and **QEMU 11.1.4 `-accel hvf`** passed. Kiri's fresh `alpine:latest` container printed
`KIRI_GUEST_OK` (guest Linux 6.18.58, CPU flags without `pku`/`ospke`); QEMU's CirrOS 0.6.1 guest
(2 vCPU) reached `cirros login:`. VirtualBox, Android, Docker Desktop and colima were unavailable
on this host; see [SHIPPING.md §7](SHIPPING.md#7-client-retest-history) for the full matrix and
exclusions.

For the low-level API surface, see [CAPABILITIES.md](CAPABILITIES.md), or run `build/amdhv-probe`
on a live machine.

## Before starting any client

Commands below use `build/amdhv-info` relative to the repo root. If you run them from elsewhere, use
the absolute path to the `build/amdhv-info` binary.

```bash
sysctl kern.hv_support                 # must be 1
sudo build/amdhv-info                    # SVM must be "active on" every CPU
sudo build/amdhv-info selftest           # optional: verify SVM on every CPU
```

Start the VM client **after** boot. If `kern.hv_support` is 0, fix the kext/boot-args first — see
the [README Quick start section](../README.md#quick-start).

## How to confirm a client really uses AMDHV

`build/amdhv-info stats` is the shared check. `vmCreates`, `vmRuns` and `vmExits` grow while a guest
runs; `vmInvalidExits`, `assertFailures` and `vmFpuMismatches` should stay at zero. For a stronger
check, suspend/pause the client's VM process: `vmExits` stops increasing, and resumes when the VM
runs again. That method was used to confirm the VirtualBox and Android results, since a visible
window alone proves nothing.

## Not supported: Parallels Desktop

Parallels Desktop 26.5.0 is **not supported** on AMD hosts. `prl_vm_app` checks the CPUID vendor and
rejects `AuthenticAMD` before it reaches Hypervisor.framework:

```
Unsupported CPU vendor 0x68747541 0x69746e65 0x444d4163
CPU features initialization failed. CPU is unsupported. Vendor AuthenticAMD
→ PRL_ERR_VM_POWER_ON_FAILED
```

Evidence that this happens before AMDHV is involved: `vmCreates` in `amdhv-info stats` does not change
when a Parallels VM starts, and no Parallels PID appears in the kernel log. UTM, Kiri and VirtualBox
work through the same kext, so the kext is not the blocker.

The former RyzenHV project bypassed this check by patching the Parallels binary in memory. AMDHV is
native-mode only — no shim and no client patches — so that workaround is out of scope. Use a client
from the table above instead.

## Common pitfalls

- Two hypervisor providers cannot coexist: remove a RyzenHV kext from `EFI/OC/Kexts` and its
  Kernel → Add entry before installing AMDHV.
- Sleep/wake with a running VM works on the validation host (v0.6.0: a live
  Virtualization.framework guest survives S3 — see [SLEEP_S3.md](SLEEP_S3.md)).
  S4/hibernate is untested.
- A custom or Homebrew QEMU build may lack `com.apple.security.hypervisor`; MacPorts QEMU already
  has it and needs no signing step. VZ clients instead need `com.apple.security.virtualization`.
- The `docker` in PATH may point at Kiri's CLI; use `~/.docker/bin/docker` or an explicit
  `--context` for a specific runtime.

## Related

- [README](../README.md) — build, install and boot-args.
- [INSTALL_TO_EFI.md](INSTALL_TO_EFI.md) — manual install and rollback.
- [CAPABILITIES.md](CAPABILITIES.md) — what each `hv_*` call answers.
- [COMPATIBILITY_CHECKLIST.md](COMPATIBILITY_CHECKLIST.md) — evidence and open-work register.
- [docs index](README.md) — the full documentation map.
