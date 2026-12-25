# Docker with Kiri on AMDHV

[Kiri](https://github.com/libracoder/kiri) is a lightweight Rust container runtime that serves the
Docker Engine API. On macOS it boots a minimal Linux VM through Apple's
`Virtualization.framework` (`VZVirtualMachine`); on an AMD Hackintosh that framework needs AMDHV's
`Hypervisor.framework` backing (`amdhv_hv=1` and `kern.hv_support=1`).

Two things make the VZ path different from QEMU:

- Kiri links against `Virtualization.framework`, not `Hypervisor.framework` directly. The app needs
  the `com.apple.security.virtualization` code-signing entitlement, which official notarized
  `Kiri.app` releases already carry.
- No Rosetta is involved on Intel: `linux/amd64` images run natively in the x86_64 guest.

**Not an officially supported client.** The steps below are an observation from the reference host,
not a support promise. **Before you start:** AMDHV is loaded and `kern.hv_support` reads `1`; see
[CLIENTS.md § Before starting any client](CLIENTS.md#before-starting-any-client). Start the Kiri VM
**after** boot.

## 1. Install

Download and install `Kiri-<version>-x86_64.dmg` from [runkiri.com/releases](https://runkiri.com/releases/) or [GitHub Releases](https://github.com/libracoder/kiri/releases).

Verify the virtualization entitlement on both the app bundle and inner binary:

```bash
codesign -d --entitlements - /Applications/Kiri.app 2>&1 | grep virtual
codesign -d --entitlements - /Applications/Kiri.app/Contents/MacOS/kiri 2>&1 | grep virtual
# both must show: com.apple.security.virtualization
```

First launch configures the `kiri` Docker context pointing to `unix://$HOME/.kiri/run/docker.sock` and installs the background daemon (`~/Library/LaunchAgents/com.kiri.daemon.plist`).

## 2. Check AMDHV is up

Kiri calls `VZVirtualMachineConfiguration` and `VZVirtualMachine::startWithCompletionHandler` as soon as the first container request arrives (or via the menu bar / window Start button).

```bash
sysctl kern.hv_support       # must print 1 (the kext sets it at boot)
sudo build/amdhv-info  # SVM must be "active on" every CPU
```

If `kern.hv_support` is 0, the kext is not loaded or the boot-args are missing — see the [README](../README.md#quick-start) Install section first.

## 3. Start Kiri and run a container

```bash
kiri start                                 # boot the VM (or click Start in the Kiri window)
docker --context kiri run --rm alpine echo hello
```

The `kiri` CLI wrapper always targets Kiri regardless of the active Docker context:

```bash
kiri run --rm alpine echo hello
kiri compose up -d
```

The Kiri VM powers off automatically after 60 seconds idle (`VM asleep: idle`) and wakes on the next request.

## 4. Verify it runs through AMDHV

```bash
sudo build/amdhv-info stats  # vmCreates/vmRuns/vmExits grow while the Kiri VM runs;
                           # vmInvalidExits, assertFailures and vmFpuMismatches must stay 0
tail -n 20 ~/.kiri/daemon.log                    # shows "VM booted ms=... cpus=... memory_mib=..."
docker --context kiri run --rm alpine echo hello # end-to-end test
```

## 5. Daily use

| command | what it does |
|---|---|
| `kiri start` / `kiri stop` | start or stop the Kiri VM |
| `kiri ps` / `kiri images` | list containers and images (same as `docker --context kiri ps`) |
| `kiri compose up -d` | start a Compose project on the Kiri context |
| `kiri import` | import existing images, volumes, and containers from Colima/Docker Desktop/OrbStack |
| `kiri settings` | configure VM CPU/RAM (`~/.kiri/vm.json`) or edit directly (`KIRI_CPUS`, `KIRI_MEMORY_MIB`) |

Default VM resources on Intel start at 4096 MiB RAM (`4096` in `~/.kiri/vm.json`); adjust CPU and memory in the Kiri window or `~/.kiri/vm.json` before starting the VM.

## Troubleshooting

| symptom | cause and fix |
|---|---|
| `kiri start` hangs or fails immediately | AMDHV not up: verify `sysctl kern.hv_support` returns `1` and `sudo build/amdhv-info` shows SVM active |
| `the VM did not start within 30 s` in `~/.kiri/daemon.log` | check `sudo build/amdhv-info stats` and `log -f` while triggering `kiri start` to see if `VMRUN` faults (`#VC` / nested page table faults) |
| `codesign` check shows no entitlement | only run official signed/notarized Kiri builds, or sign a custom build with `crates/kiri/kiri.entitlements` |
| `amd64` image fails on Intel | Kiri x86_64 guest runs `amd64` images natively; verify the Kiri app version matches the CPU (`x86_64` vs `arm64`) |
| `kern.hv_support` reads 0 | AMDHV not loaded: check Kernel → Add in `config.plist`, boot-args `amdhv_enable_svm=1 amdhv_hv=1`, and `sudo build/amdhv-info log` |

## Related

- [CLIENTS.md](CLIENTS.md) — client index and the shared verification method.
- [DOCKER_DESKTOP.md](DOCKER_DESKTOP.md) / [COLIMA.md](COLIMA.md) — the other Virtualization.framework Docker runtimes.
- [CAPABILITIES.md](CAPABILITIES.md) — what each `hv_*` call answers.
- [docs index](README.md) — the full documentation map.