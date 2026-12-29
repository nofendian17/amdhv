# Docker Desktop on AMDHV

Docker Desktop 4.100.0 runs its LinuxKit VM through macOS **Virtualization.framework** on this
host. `/Applications/Docker.app` carries `com.apple.security.virtualization`, so its `hv_vmx_*`
calls go through AMDHV (`amdhv_hv=1`, `kern.hv_support=1`).

**Not an officially supported client.** Verified on the reference host: the engine starts and an
nginx container answered HTTP 200 (`nginx/1.31.9`).

**Before you start:** AMDHV is loaded and `kern.hv_support` reads `1`; see
[CLIENTS.md § Before starting any client](CLIENTS.md#before-starting-any-client). Start Docker
Desktop **after** boot.

## 1. Check AMDHV is up

```bash
codesign -d --entitlements - /Applications/Docker.app 2>&1 | grep virtualization
sysctl kern.hv_support                 # must be 1
sudo build/amdhv-info  # SVM must be "active on" every CPU
```

Start Docker Desktop **after** boot. See the [README Install section](../README.md#quick-start) if
`kern.hv_support` is 0.

## 2. Use the right Docker CLI

On this machine `docker` in PATH resolved to `~/.kiri/bin/docker` (Kiri's CLI). That produced
`docker-credential-desktop: executable file not found`. Use Docker Desktop's CLI explicitly:

```bash
~/.docker/bin/docker info --format '{{.ServerVersion}}'
```

Or put it first in PATH for the session:

```bash
export PATH="$HOME/.docker/bin:$PATH"
```

## 3. End-to-end check

```bash
~/.docker/bin/docker run --rm -d -p 8080:80 --name amdhv-nginx nginx
curl -sI http://localhost:8080 | head -1     # HTTP/1.1 200 OK
~/.docker/bin/docker rm -f amdhv-nginx
```

## 4. Verify it runs through AMDHV

```bash
sudo build/amdhv-info stats  # vmCreates/vmRuns/vmExits grow while the VM runs;
                           # vmInvalidExits, assertFailures and vmFpuMismatches must stay 0
```

## 5. Performance regression check (v0.7.6)

Docker Desktop startup and container operations were re-measured on the reference host (Ryzen 5
3600, 12 vCPU / 8192 MiB VM, Docker Desktop 4.103.0, Server 29.10.2, guest `7.0.14-linuxkit`) on
2026-12-27 with the representative performance-fix build (stamped 0.7.5, UUID `D4B4726B`):

| Metric | v0.7.2 baseline | v0.7.6 performance fix |
| --- | ---: | ---: |
| Engine ready | 10.37 s | **7.51 s** |
| Docker daemon ready | 10.33 s | **7.49 s** |
| `docker run -d` | 0.90 s | **0.78 s** |
| `docker exec true` | — | **0.18-0.32 s** |
| 200x `/bin/true` in guest | 0.344 s | **0.30-0.33 s** |
| `docker exec ... sleep 2` | 2.39 s | **2.17-2.18 s** |
| Guest idle loadavg | 0.1-0.5 | **0.05** |
| VZ idle CPU | — | **~3.9%** |

The regression after v0.7.2 came from the HLT STI-shadow backoff sleeping on rapid shadowed HLT
returns during normal operation, plus the VM-wide `tscLock` on the normal run path. v0.7.6 gates
the backoff to post-suspend wakes (`sleepEpoch != 0`) and skips `tscLock` when host TSC loss is
unchanged. See [CHANGELOG.md](../CHANGELOG.md).

## 6. Hot-path batch check (v0.7.7)

The v0.7.7 hot-path batch (per-CPU stats, TSC_AUX swap skip, cached VMCS controls, batched
dirty-slot writes, LAPIC-NPF lazy coverage check) was measured on the same Kiri VZ guest with an
nginx 1.26.2 source rebuild (`docker buildx build --no-cache`, 3 configure/make passes):

| Metric (per build) | Prior UUID `0A9D9262` | v0.7.7 hot-path batch (`60CD0F8F`) |
| --- | ---: | ---: |
| Wall median | 47.23 s | **43.05 s** (range 40.63-83.02 s; 83 s outlier) |
| `vmExits` | ~2.16M | **~1.11M** |
| `vmRuns` | ~676k | **~618k** |
| `vmNptFaults` | ~484k | **~447k** |
| `vmLapicMmioNpf` | ~635k | **~427k** |

The wall-clock difference sits inside run-to-run noise; the exit-path reduction is the measured
gain. The diagnostic build (`F9DA9F9B`) shows the remaining LAPIC MMIO NPF exits come from EOI/TPR,
ICR/LVT and timer-init offsets that the in-kernel APIC handler already covers, but that handler
stays opt-in (`amdhv_apic=1` plus a client requesting `HV_VM_ACCEL_APIC`). With the default
`amdhv_apic=0`, VZ keeps its userspace APIC model; the default is unchanged. See
[CHANGELOG.md](../CHANGELOG.md).

## Troubleshooting

| symptom | cause and fix |
|---|---|
| "stuck starting the engine" | check `sysctl kern.hv_support` and AMDHV boot-args; the LinuxKit guest must boot before the engine comes up |
| `docker-credential-desktop: executable file not found` | `docker` in PATH is Kiri's CLI; use `~/.docker/bin/docker` or fix PATH |
| `kern.hv_support` reads 0 | AMDHV not loaded: check Kernel → Add in `config.plist`, boot-args `amdhv_enable_svm=1 amdhv_hv=1`, and `sudo build/amdhv-info log` |

## Related

- [CLIENTS.md](CLIENTS.md) — client index and the shared verification method.
- [KIRI.md](KIRI.md) / [COLIMA.md](COLIMA.md) — the other Virtualization.framework Docker runtimes.
- [CAPABILITIES.md](CAPABILITIES.md) — what each `hv_*` call answers.
- [docs index](README.md) — the full documentation map.
