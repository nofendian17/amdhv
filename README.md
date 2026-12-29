# AMDHV

Kernel extension that lets **Hypervisor.framework** run on a **Hackintosh with an AMD CPU** (Docker/VZ, VirtualBox, Android emulator, QEMU/HVF).

AMDHV registers with XNU **in place of AppleHV** at boot, then maps Intel-flavoured HVF calls to AMD-V (SVM) `VMRUN`/VMCB/NPT. Native mode only (no shim, no client patches). Ported/simplified from RyzenHV.

> **Experimental.** Test on a USB stick with its own OpenCore EFI first. Keep a working EFI **without** this kext. A kernel bug = panic.

**Latest release:** v0.7.7 ([CHANGELOG](CHANGELOG.md)) · **Docs index:** [docs/README.md](docs/README.md)

## Quick start

**Requirements:** AMD SVM enabled in BIOS, OpenCore, Xcode CLT (`xcode-select --install`), and an HVF client.

```bash
make test          # host tests
make kext tools    # build/AMDHV.kext, build/amdhv-info, build/amdhv-smoke, build/amdhv-probe
```

Install into OpenCore (adds required boot-args, keeps `config.plist.amdhv-backup`):

```bash
./scripts/install-to-efi.sh /Volumes/EFI
# reboot
sysctl kern.hv_support        # must be 1
sudo build/amdhv-info           # SVM active on every CPU
sudo build/amdhv-info selftest  # SVM state OK on every CPU
```

Manual install/rollback: [docs/INSTALL_TO_EFI.md](docs/INSTALL_TO_EFI.md).

## Run a VM

Start the client **after boot** (`kern.hv_support=1`). Per-client guide: [docs/CLIENTS.md](docs/CLIENTS.md).

| Client | Guide | Observed (this host) |
| --- | --- | --- |
| Docker Desktop 4.100.0 (VZ) | [docs/DOCKER_DESKTOP.md](docs/DOCKER_DESKTOP.md) | Engine works; containers serve traffic |
| Kiri 0.2.2 / 0.3.4 (VZ) | [docs/KIRI.md](docs/KIRI.md) | Linux/amd64; Docker API works; 0.3.4 retested on 0.7.4 |
| colima 0.10.3 (`--vm-type vz`) | [docs/COLIMA.md](docs/COLIMA.md) | VM starts; `docker run hello-world` OK |
| VirtualBox 7.2.22 | [docs/VIRTUALBOX.md](docs/VIRTUALBOX.md) | Windows 10 (4 vCPU/8 GiB) boots |
| Android Studio emulator 37.3.10 | [docs/ANDROID_STUDIO.md](docs/ANDROID_STUDIO.md) | Android 17 boots; ADB/input/network OK |
| QEMU 11.1.3 / 11.1.4 (`-accel hvf`) | [docs/QEMU.md](docs/QEMU.md) | Win10/11 reach Setup; Linux boots (`tsc=reliable`); 11.1.4 + CirrOS reached login |

*Single-host observations, not official support.* Live API surface: `build/amdhv-probe` / [docs/CAPABILITIES.md](docs/CAPABILITIES.md). Latest retest: Kiri 0.3.4 (VZ) nginx rebuild benchmark on 2026-12-29 (hot-path batch), QEMU 11.1.4 on 2026-12-25; see [docs/CLIENTS.md](docs/CLIENTS.md).

**Notes**
- **Windows on QEMU:** press key at OVMF CD prompt or it falls to PXE/empty disk. Windows 11 needs `LabConfig` bypass (HVF does not support SMM). See [docs/QEMU.md](docs/QEMU.md).
- **Parallels Desktop:** not supported (client-side `AuthenticAMD` CPU check before any `hv_*` call; no shim/patching in AMDHV).

## Boot-args

Only these are needed (what `install-to-efi.sh` adds):

```text
amdhv_enable_svm=1 amdhv_hv=1
```

| Boot-arg | Effect |
|---|---|
| `amdhv_enable_svm=1` | **required** — enable SVM |
| `amdhv_hv=1` | **required** — register HVF trap tables |
| `amdhv_hv_sysctl=0` | keep `kern.hv_support` unchanged (default: set to 1) |
| `amdhv_tpr_shadow=0` | hide TPR shadow (default: offered) |
| `amdhv_apic=1` | opt-in in-kernel APIC path (default: off) |
| `amdhv_asid=0` | disable per-vCPU ASIDs (default: on) |
| `amdhv_selftest=1` | verify SVM state after enable/wake |
| `amdhv_fpu_check=1` | compare host FPU state after every VM exit (slow) |
| `amdhv_loglevel=N` / `amdhv_iolog=N` | log levels (`amdhv-info level N`) |
| `-amdhv_off` | emergency: load kext but do nothing |

## Troubleshooting

```bash
sysctl kern.hv_support          # 1?
sudo build/amdhv-info stats       # vmCreates/vmRuns/vmExits grow; vmInvalidExits/assertFailures/vmFpuMismatches stay 0
sudo build/amdhv-info log -f      # live kernel log
```

If a RyzenHV kext is installed, remove it first (conflicts over SVM/provider registration).

## Limits / status

- Up to **64 vCPUs per VM**; **1 VM per process** (up to 16 concurrent VMs). Hosts >64 logical CPUs: SVM enabled on first 64 only.
- `hv_vm_map` is lazy (wired on first guest fault), 4 KiB NPT leaves only.
- `hv_vm_create` requires Hypervisor entitlement (`HV_DENIED` without it).
- Sleep/wake with a running VM: validated on test host (S3). S4/hibernate untested. See [docs/SLEEP_S3.md](docs/SLEEP_S3.md).
- Verified: Zen 2 (Ryzen 5 3600, Sequoia) + macOS 26.7.3/Tahoe with the 0.7.4 compatibility batch (2026-12-25: smoke/probes and Kiri/QEMU retests). Re-test with `amdhv-smoke` / `amdhv-probe`. See [docs/CPU_SUPPORT.md](docs/CPU_SUPPORT.md).

## Source layout

```text
kext/Source/   core/ svm/ memory/ vmcs/ arch/ policy/ diag/
include/       kext⇄tools ABI, log ring, VMCS field rules
tools/         amdhv-info, amdhv-smoke, amdhv-probe
tests/         host tests
scripts/       install, checks, sleep test
docs/          guides, compatibility, ADRs
```

ADRs: [001 source layout](docs/decisions/ADR-001-kext-source-layout.md), [002 host testing](docs/decisions/ADR-002-host-testing-strategy.md).

MIT license (`LICENSE`). Ported from RyzenHV (MIT) — keep that copyright when redistributing.
