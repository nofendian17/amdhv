# Changelog

All notable changes to AMDHV are documented here. Format follows Keep a Changelog; versions follow
semantic versioning. The `v*` git tag is the release version: `kext/Makefile` stamps it into the
built `Info.plist`. The value committed in `kext/Info.plist` is only a fallback for source archives
made with `git archive`, which have no tag metadata.

## [0.7.7] — 2026-12-29

### Added

- **Exit-reason and continuation counters:** `AMDHVStats` gains `vmInternalContinues`,
  `vmNptGuardDrops`, and per-exit-reason counters (`vmExitCpuid`, `vmExitMsr`, `vmExitIoio`,
  `vmExitHlt`, `vmExitIntr`, `vmExitVmcall`, `vmExitCr`, `vmExitOther`), printed by
  `amdhv-info stats`. They separate exits served inside the kext from exits returned to the client.
- **LAPIC MMIO offset histogram:** `vmLapicMmioBucket[64]` records LAPIC MMIO NPF faults in 64-byte
  buckets (`offset >> 6`); `amdhv-info stats` prints only nonzero buckets. `AMDHVStats` grows from
  37 to 111 `uint64_t` fields; host tests assert the new ABI size.

### Performance

- **Per-CPU stats counters:** `AMDHV_STAT_INC`/`AMDHV_STAT_ADD` now bump cacheline-aligned per-CPU
  blocks (`kext/Source/diag/Stats.hpp`) instead of one shared `AMDHVStats`. `getStats()` aggregates
  them. Removes the cross-CPU cacheline bounce on every guest exit. `vmEventInjLast` stays on the
  global base so its last-value semantics survive aggregation.
- **TSC_AUX swap skip:** the pre-run WRMSR of `IA32_TSC_AUX` is skipped when the host value already
  equals the guest shadow (`kext/Source/policy/TscAuxPolicy.hpp`). macOS leaves TSC_AUX at 0 and the
  guest starts at 0, so the common case costs no WRMSR.
- **Cached VMCS controls and direct run-field readback:** `VmcsState` caches the control words and
  shadow slot indices it re-reads per exit (`applyControls`, `tprShadowActive`, `recordExit`), and
  `readRunFields()` fills the 55-field run output straight from the VMCB instead of 55 `read()`
  calls. `runEx()` now holds `fLock` once across the whole set-regs / writes / run / get-regs /
  read-fields sequence.
- **Front-end run path:** `vcpuRun` reads only RSP/RIP/RFLAGS from the core (`getControlRegs`) and
  takes the GPRs from the shared page; dirty VMCS slots are scanned with `__builtin_ctzll` and
  written in batches of 8 (`vmcsWriteMany`) under one lock; the processor-controls word (0x4002) is
  cached on the vCPU for the NMI-window check; the post-run output writes the valid-bit masks as two
  constants (`kRunOutputValid0/1`) instead of 55 read-modify-writes, and `fpuToPage` copies the FPU
  area straight into the shared page (`getFpuArea`) without the 3 KiB intermediate.
- **NPF lazy fast path:** `faultInLazyGpa()` is only entered when the GPA is inside a lazy region
  (`lazyCoversLocked`, checked under the existing NPT read lock), so the LAPIC-MMIO storm no longer
  takes the write lock and kicks every vCPU.

### Measured

- Reference workload: nginx 1.26.2 source build (`./configure && make -j4`) inside the Kiri VZ
  guest, `docker buildx build --no-cache` on builder `kiri`, 6 runs on kext UUID `60CD0F8F`.
  Wall-clock median **43.05 s** (range 40.63-83.02 s; the 83 s run is an outlier). The prior
  measurement on UUID `0A9D9262` (NPF fix only) was a median **47.23 s** total / **28.78 s** compile
  layer, so the quick-win batch sits inside run-to-run noise and is kept for the exit-path work it
  removes, not for a wall-clock win.
- Per-build counter medians on `60CD0F8F`: `vmRuns` +617,792, `vmExits` +1,105,648,
  `vmNptFaults` +446,818, `vmLapicMmioNpf` +426,864, `vmHltShadowReturns` +130,415. Versus the
  `0A9D9262` build (`vmRuns` +675,806, `vmExits` +2,158,850, `vmNptFaults` +484,141) the exit count
  roughly halved. `enableFailures`, `assertFailures`, `vmInvalidExits`, and `vmFpuMismatches` stayed
  0 (`vmMapFailures` unchanged at its expected baseline of 1).
- Diagnostic build `F9DA9F9B` (same hot path plus the new counters), 3 nginx rebuild runs: wall
  **34.98-38.09 s**, `vmExits` 1.69-2.08 M/run. Exit breakdown: `vmExitIntr` 822k-1.19M (host
  interrupts continued in-kernel), `vmLapicMmioNpf` 666k-756k, `vmExitHlt` 179k-200k.
  `vmInternalContinues` matched `vmExitIntr` almost exactly. LAPIC NPF buckets were dominated by
  offsets `0x080-0x0BF` (~232k/run, EOI/TPR), `0x300-0x33F` (~242k/run, ICR/LVT timer), and
  `0x380-0x3BF` (~210k/run, timer init/current). About 88% cumulative LAPIC NPF hits already exist
  in the in-kernel APIC handler, which is gated on `fApicAccel` (`amdhv_apic=1` **and** the client
  requesting `HV_VM_ACCEL_APIC`). The default `amdhv_apic=0` keeps VZ's APIC model in userspace;
  serving those offsets in-kernel without opt-in would desynchronize APIC state, so the default
  stays unchanged.

### Tests

- `make test`: 29/29 (adds `stats_test`, `tsc_aux_policy_test`, `run_field_layout_test`).
  `run_field_layout_test` cross-checks the front end's run-field slot table and valid masks against
  `HvSlots.hpp` and `AMDHVShared.h`, so a slot renumber fails the build instead of silently serving
  stale exit data. Kext build is clean under `-Wall -Wextra` (fixed a `-Wshadow` local name in
  `Stats.hpp`); only the SDK linker deployment-version warnings remain.
- Live 2026-12-29 validation on UUID `60CD0F8F` (0.7.6 stamp): `amdhv-smoke` PASS,
  `amdhv-probe --matrix` 79/79, symbol check 404/404, `sysctl kern.hv_support=1`.
- Diagnostic build UUID `F9DA9F9B` loaded after the 2026-12-29 reboot: `amdhv-smoke` PASS,
  `amdhv-probe --matrix` 79/79; `enableFailures`, `assertFailures`, `vmInvalidExits`,
  `vmFpuMismatches` all 0.

## [0.7.6] — 2026-12-27

### Fixed

- **Docker Desktop / Virtualization.framework performance regression:** gate the HLT STI-shadow
  backoff (`IOSleep(1)`) to post-suspend wakes (`sleepEpoch != 0`), restoring sleep-free normal boot
  and idle exits while keeping the S3 wake-storm guard. On the reference host Docker engine startup
  dropped from ~31 s to ~7.5 s and 200 shell forks from ~2.6-5 s to ~0.30 s.
- **Lock-free normal run path:** skip the VM-wide `tscLock` when host TSC loss is unchanged; take it
  only for relative TSC writes and re-check the sync generation.

### Tests

- Added TDD coverage in `tests/sleep_policy_test.cpp` and `tests/tsc_offset_test.cpp` for the
  post-wake HLT backoff policy and the lock-free TSC fold check.
- `make test`: 25/25. Live 2026-12-27 validation on the 0.7.5-stamped representative build (UUID
  `D4B4726B`): `amdhv-smoke` PASS, failure counters 0, SVM active 12/12; Docker Desktop 4.103.0
  engine ready in 7.51 s, daemon ready in 7.49 s, `docker run -d` 0.78 s, `docker exec true`
  0.18-0.32 s, 200x `/bin/true` 0.30-0.33 s, and `docker exec ... sleep 2` 2.17-2.18 s. The S3
  wake path is covered by host policy tests; live suspend/resume was not re-exercised in this
  validation. `v0.7.6` ships the validated code with the release version stamp. See
  [docs/SHIPPING.md](docs/SHIPPING.md).

## [0.7.5] — 2026-12-25

### Fixed

- **Provider lifecycle serialization:** runtime `setMode()`, `setSysctl()` and `stop()` transitions
  now hold `gLifecycleLock` across their multi-step checks/updates; `kern.hv_support` pointer state
  stays consistent on restore/rollback. XNU provider dispatch quiescence, failed-takeover rollback
  and safe unload remain open (resident-only).
- **XNU provider compatibility:** `hv_get_support` decoding accepts an optional `endbr64` prefix;
  `hv_trap_type_t` values are mirrored and covered by host tests.
- **Guest CPUID masking:** guest CPUID answers hide unsupported PKU/OSPKE, `TscRateMsr`, and SVM
  features not implemented by AMDHV (`LBRV`, `SVML`, `TSCRATE`, `AVIC`, `vVMSAVE/VMLOAD`, `VGIF`
  and reserved bits).
- **Exit-info publication:** clear the vCPU read-only exit-info record every run, publish only for
  matching in-kernel APIC events, and encode the `+0x48` union/`+0x49` `valid` byte correctly (also
  preserving read values whose second byte is nonzero).

### Added

- Host coverage: `cpuid_policy_test`, expanded `exitinfo_test` (empty defaults, event builders and
  corrected wire layout), and extra `hv_kext_abi_test`/`hv_support_decode_test` cases.
- Probe modes `--cpuid-mask`, `--exitinfo-init`, `--exitinfo-gp` and `--apic-mmio-paging`;
  `--apic-mmio` now runs with unreal-mode segment limits.

### Tests

- `make test`: 25/25. Live 2026-12-25 validation on the compatibility build (stamped 0.7.4, UUID
  `C10A2BD6`): `amdhv-smoke` PASS, `--matrix` 79/79, CPUID/exit-info/paging probes pass, and Kiri
  0.3.4 (VZ) plus QEMU 11.1.4 `-accel hvf` (CirrOS) client retests pass with failure counters 0.
  `v0.7.5` ships that validated code with the release version stamp. See
  [docs/SHIPPING.md](docs/SHIPPING.md).

## [0.7.4] — 2026-12-24

### Fixed

- **S3 wake reliability:** hardened suspend/wake ordering, parked vCPUs across suspend, repaired host
  TSC/commpage timing after wake, and handled SVM interrupt-shadow HLT exits without wake storms or
  blocked event delivery.
- Improved startup and trap logging diagnostics while reducing default ring-buffer noise.

### Added

- Host-side regressions for sleep policy, wake TSC offsets, VMCS interruptibility, and HLT-shadow
  handling.
- Consistently named command-line tools `amdhv-info`, `amdhv-probe`, and `amdhv-smoke`.

## [0.7.3] — 2026-12-20

### Fixed

- **SVM lifecycle race hardening:** serialized CPU lifecycle transitions with the rescan/lifecycle
  lock, guarded enable paths against suspend/stop, published suspend state during in-flight enable,
  used an explicit resume enable token, and preserved `gWantEnabled` when suspend preempts an
  in-flight `enableAll()` so `resume()`/`cancelSuspend()` can restore SVM.
- **Conservative VM capability contract across usable CPUs:** intersected common SVM features, exposed
  the minimum common ASID capacity, and tracked the minimum guest-physical address width across CPUs
  allowed to execute guests. Late CPUs below the published contract are rejected from the usable SVM
  set instead of weakening VM assumptions.
- **NPT guest-physical width bounds:** applied CPUID `8000_0008` guest-physical width (with AMD
  fallback semantics) to NPT/GPA limits, failed closed on invalid/unknown widths, and validated
  5-level guest GPA width handling.
- **`hv_support` accessor decode hardening:** made RIP-relative decode arithmetic overflow-safe,
  rejected null/unaligned/unknown decode targets, and validated decoded pointers against an explicit
  XNU kernel/kext virtual-address range before use.
- **Provider lifecycle safety:** documented XNU hv_support provider ABI/lifecycle limits and refused
  unsafe runtime unregister/stop while the provider is registered (XNU provides no provider-dispatch
  quiescence barrier).

### Added

- Kernel identity diagnostics before HV provider takeover (`kern.osversion` and `kern.version`
  logging).
- Evidence-based XNU compatibility matrix and provider lifecycle audit docs.
- Developer-facing Zen CPU support map (`docs/CPU_SUPPORT.md`) referencing InstLatx64 AuthenticAMD
  CPUID tables.

### Tests

- Added signed/unaligned/range coverage for `hv_support_decode_test`.
- Added NPT GPA width/5-level width coverage in `npt_test`.

## [0.7.2] — 2026-12-20
### Fixed
- **Pre-XSAVE SVM CPU compatibility:** the FPU state path now gates XSAVE/XRSTOR/XGETBV/XSETBV on
  `CPUID.1:ECX.XSAVE && OSXSAVE`. CPUs without XSAVE (e.g. K10/Fam12/Bobcat SVM+NP+NRIPS cores)
  use a legacy 512-byte `FXSAVE`/`FXRSTOR` image instead of faulting on `xgetbv`/`xsave`. The
  existing XSAVE/XCR0 sizing path (including Zen lazy AVX-512) is unchanged for XSAVE-capable CPUs.
- FXSAVE guest images initialize `FCW=0x037F` and default MXCSR; guest MXCSR is validated against
  the host `MXCSR_MASK` (default `0xFFBF` when zero) before `FXRSTOR`/`XRSTOR` accepts state.
- `xsaveBytes()` returns the 512-byte legacy FPU image size when XSAVE/OSXSAVE is unavailable.
- **vCPU bootstrap lifetime hardening:** thread-trap vCPU pointers are validated against a
  `gTargetLock`-protected live registry before dereferencing `vm/id`; registry registration is
  fail-closed on capacity exhaustion, and destroyed vCPU objects are reclaimed after unregister.

### Tests
- Added FXSAVE init/round-trip and MXCSR-mask validation coverage in `fpu_state_test`
  (`make test`: 24/24).

## [0.7.1] — 2026-12-11

### Fixed

- **vCPU lifetime in thread traps:** thread traps now pin their vCPU (and the VM) for the whole
  call, and `hv_vcpu_destroy`/task teardown mark it dying, kick any run, and wait for the last pin
  before freeing — closing a use-after-free when a task exits or a VM is destroyed while another
  thread is inside `hv_vcpu_run`. `hv_vcpu_destroy` also re-validates that the caller still owns
  the exact vCPU in its slot, once.
- **Lazy-registration quota:** per-VM cap on retained chunk descriptors
  (32768 chunks = 64 GiB); past it `hv_vm_map` returns
  `HV_NO_RESOURCES` instead of growing kernel heap without bound.
- `HV_VMX_CAP_PREEMPTION_TIMER` (capability index 32) is now named and served explicitly from
  its info slot at info+0xB0 (still 0: no guest-programmable preemption timer; run deadlines are
  enforced host-side). Indices 17–31 and 33+ keep returning `HV_BAD_ARGUMENT`.
- Guest RIP stepping now goes through one saturating helper (`RipAdvance.hpp`): instruction
  lengths clamp to 15 and the addition cannot wrap, in the MSR step-over, the APIC-MMIO serve,
  and VM-entry event injection.
- `guestBytesLocked` bounds its copy by the chunk the GPA belongs to instead of reading past
  the chunk end in the descriptor.
- APIC sub-ops serialize on the VM lock like the run-path feed and `tIntCtl`.
- The `fOwner` invariant is enforced: only the owning task may `hv_vm_map` into its VM or join
  it with a vCPU.
- Log reentrancy guard now covers CPUs past `AMDHV_MAX_CPUS` (was: unguarded spinlock).
- `fpu::initArea` never writes outside the caller's buffer; `apic::decodeState` refuses
  truncated blobs by length.
- Tools: `hvf-smoke`/`hvf-probe` check `mmap`/`pthread_create`/`waitpid` results; `hvf-probe`
  refuses to re-exec via `argv[0]`; `amd-info` clamps the kernel log chunk length, validates
  `hv` numeric arguments, and checks output counts.
- `scripts/install-to-efi.sh` stages and validates the kext and `config.plist` before swapping
  anything, with a timestamped backup per run; `check-kext-symbols.sh` fails instead of silently
  passing when it cannot check (override: `AMDHV_SKIP_SYMBOL_CHECK=1`).
- Release workflow runs `make test` and static analysis, verifies the built kext version against
  the tag, and ships `hvf-probe`.

### Tests

- New `rip_advance_test`; `fpu_state_test`, `apic_test`, and `vm_target_policy_test` cover the
  bounds/length/pin rules above (`make test`: 24/24).

## [0.7.0] — 2026-12-09

### Added

- **Lazy guest-memory registration** like AppleHV: `hv_vm_map` records 2 MiB chunks without wiring;
  a chunk is prepared and installed on first guest touch. Untouched guest RAM costs the host nothing.
- **Real `hv_vcpu_get_idle_time`** (cumulative HLT time), `hvf-probe --idle` live check.
- **Thread-trap-13 wire decode**: `hv_vcpu_apic_read`/`write` are real LAPIC register accesses on
  opt-in VMs (round-trip verified), `apic_ctrl` flags stored (`IOAPIC_EOI` becomes a run exit),
  `trigger_lvt(TIMER)` raises the timer interrupt, logical destinations match LDR/DFR in flat and
  cluster modes (MSI, IOAPIC RTE, guest ICR INIT/SIPI).
- **`HV_VCPU_ACCEL_RDPMC`** honoured at creation (default: RDPMC exiting on).
- `hv_vm_set_apic_bus_freq` value recorded on the VM.

### Changed (breaking on the 0.x line)

- Artificial memory caps removed: no 16 GiB single-map limit, no per-VM or host-wide wired-memory
  percentage cap. Maps fail only from actual wiring/allocation failure, as in AppleHV.
- `hv_vm_create` with `HV_VM_SPECIFY_MITIGATIONS` plus any enable bit now returns
  `HV_UNSUPPORTED` instead of silently dropping the request (specifying no mitigations is accepted;
  reserved bits are ignored).
- On default (non-accel) VMs, `hv_vcpu_apic_read`/`write`, `hv_vcpu_apic_ctrl` and
  `hv_vcpu_apic_trigger_lvt` now return `HV_UNSUPPORTED` instead of success no-ops, matching the
  documented opt-in (HV_VM_ACCEL_APIC) gating.

### Fixed

- Lazy fault-in no longer eats a pending event injection: the event is restored (or re-injected
  from `exitIntInfo` when delivery itself faulted) before the guest retries the access.
- Logical-destination bitmap uses each LAPIC's APIC ID as the bit position, not the internal
  slot index (the two allocators can diverge under concurrent vCPU creation).
- LAPIC version register resets to `0x50014` (was 0) and timer register offsets corrected per SDM
  (0x380 initial count, 0x390 current read-only, 0x3E0 divide); `inject_extint` consumes the
  delivered 8259A request line instead of redelivering it on every call.

## [0.6.2] — 2026-12-06

### Fixed

- **APIC MMIO INIT/SIPI ICR decode:** delivery mode 5 is treated as INIT and 6 as SIPI (not 3 as INIT). Destination is derived from ICR high/shorthand/self/broadcast instead of the ICR low vector byte; SIPI vector is used only for startup RIP.
- **LAPIC register semantics:** EOI (0x0B0) no longer reads back as ESR; ESR is mapped at 0x280. Writes to read-only APR/ISR/TMR/IRR are ignored while EOI write behavior is preserved.
- **8259A PIC priority/latch:** pending IRQ selection uses the lowest-numbered IRQ (fixed priority). A masked IRQ assert latches IRR; IMR continues to gate delivery.
- **INIT/SIPI logical-destination handling:** unresolved logical-destination INIT/SIPI is surfaced and not consumed as a normal MMIO write (falls through instead of publishing a wrong target). ESR write-update behavior is modeled.
- **Self-test status:** `sSelfTest()` returns `kIOReturnNotReady` when `runSelfTest()` fails while still returning ok/total counts.

### Tests

- Extended `tests/apic_test.cpp` with regressions for PIC priority/masked-latch state and LAPIC EOI/ESR offset + read-only register writes (`make test`: 23/23).

## [0.6.1] — 2026-12-06

### Fixed

- **Managed MSR read failure:** `managedOn()` now checks the `MSR_READ` result after
  `NATIVE_ENABLE`. On read failure it rolls back with `NATIVE_DISABLE` and returns the error;
  the managed-list entry is published only after both operations succeed. A rollback failure is
  logged.
- **Managed MSR trap argument width:** `tEnableManaged()` / `tDisableManaged()` reject a 64-bit
  trap index above `UINT32_MAX` via `amdhv::hv::managedMsrIndex()` (no truncation to a valid
  index). `tSetMsrAccess()` extracts the low-word index explicitly to match its
  `(access << 32) | index` packing.
- **Debug-register sync:** `tSyncSpecial()` propagates `vmcsRead()` errors (same pattern as
  `tReadSlot()`), stages DR0-DR3/DR6/DR7 values locally, and sets `kRoSynced` / commits the
  shared page only after all reads succeed.

### Hardening

- **NPT `mapRange()` argument validation:** validates `mapped`/`segment`/`owner` before
  dereference, validates `perm` with `normalizePerm()`, rejects out-of-limit or wrapped GPA
  ranges up front (`size > kGpaLimit - gpa`), and rejects segment physical addresses outside the
  NPT address mask as `BAD_SEGMENT`. The public `VmShared::map()` path already validates ranges;
  this is internal defensive hardening.
- Host regression/boundary tests added in `tests/msr_map_test.cpp` and `tests/npt_test.cpp`
  (`make test`: 23/23).

## [0.6.0] — 2026-12-06

### Added
- Live guests survive host sleep. `hv_vcpu_run` now waits out an in-progress suspend instead of
  returning `kIOReturnNotReady`, which the framework treats as fatal (a running guest died with
  SIGILL at the suspend). The wait drops the per-vCPU lock and still honours kicks so
  destroy/interrupt stay responsive; `kIOMessageSystemWillNotSleep` is handled through the same
  re-enable path as resume. The wait decision lives in `suspendWait()` (`SleepPolicy.hpp`) with host
  unit tests. Verified on hardware: repeated real S3 cycles with a live Virtualization.framework
  guest, no crash reports, `vmInvalidExits`/`assertFailures` stay 0.
- `scripts/sleep-test.sh`: one-cycle S3 acceptance tool (dry run by default; `--settle`, `--down-lan`).

### Changed
- Hypervisor.framework SDK alignment: `hv_vm_create()` requires the hypervisor entitlement and
  returns `HV_DENIED`; `HV_DENIED`/`HV_FAULT` are named and `kIOReturnInternalError` maps to
  `HV_FAULT`; the SDK's `UEXEC`/`MAXPROT*` memory flags are accepted and ignored instead of
  rejected with `HV_BAD_ARGUMENT`.

### Fixed
- VM trap lifetime: traps re-resolve the task's current VM under lock instead of trusting the raw
  `hv_task_target` captured at trap entry, and teardown marks the VM dying and waits for in-flight
  traps before freeing it (`VmTargetPolicy.hpp`, host-tested).

### Documentation
- `docs/SLEEP_S3.md`: measured S3 behaviour on the validation host — wake-source mapping
  (`GPP0 PT21 PT23` = RTL8125 LAN), the `darkwakelinger` abort window, and the verified runs.

## [0.5.1] — 2026-12-05

### Fixed
- SVM/VMCB audit fixes against the Linux/KVM/QEMU SVM reference: intercept DB/AC/MC, decode the
  NPF GPA, sync CPL into the guest, and keep the guest TSC monotonic across sleep; apply a pending
  TSC sync before every VMRUN and virtualize SPEC_CTRL/PRED_CMD; use the selective CR0 write
  intercept so CLTS no longer exits; add `guestBytesLocked()` for the VMRUN APIC decode path.
- Software-exception types were swapped in both directions: `#BP` is now reported as VMX type 6
  (software exception, not privileged type 5) in `translateExit()`, and VMX type 6 is injected as
  SVM type 3 (INT3/INTO trap) instead of type 5 in `eventInjFromVmx()`.
- `hv_vm_protect()` refuses to add `PERM_W` (`HV_DENIED`) to a read-only wired backing, instead of
  handing the guest write access to memory the client itself cannot write.
- Per-VM limits now cap live backings (256K), mapped bytes (75% of `max_mem`) and NPT table pages,
  so one client cannot pin all host memory or grow the nested page tables without bound. Sparse
  ranges are walked via `nextMapped()`/`missingTables()` instead of probing every page, and the
  unused registry `find()` (a latent use-after-free with no callers) is removed. Verified on
  hardware 2026-12-05: refusal exactly at the predicted table-page cap, and budget credited back
  after `hv_vm_unmap`.
- Declared the `com.apple.kpi.private` dependency (14 `hv_*` trap symbols) in `OSBundleLibraries`;
  without it `kmutil` reports the symbols unresolved and rejects the kext at load time.
- The EFI installer writes bundle-relative kext paths (`Contents/...`); the previous absolute-style
  paths made OpenCore silently leave the entry disabled, booting without the kext.
- Kernel log length arithmetic is unsigned, so the remaining-buffer bound is unambiguous.

### Changed
- Atomic counter loads are cast to the declared counter type, and `tIntCtl` no longer shadows its
  target variable. No behaviour change.

### Documentation
- Developer index added and docs made consistent; notes that DecodeAssists enables the in-kernel
  APIC path with guest paging on, and clarifies the `eventInjFromVmx` DPL-check comment.

### Maintenance
- Binaries are rebuilt when the C/C++ compiler changes, so a toolchain upgrade cannot leave stale
  test binaries linked against a removed runtime.

## [0.5.0] — 2026-11-27

### Added
- SVM DecodeAssists now supplies the faulting instruction bytes for in-kernel APIC MMIO emulation.
  The APIC path therefore also works when guest paging is enabled; CPUs without DecodeAssists keep
  the previous fallback.

### Changed
- The FPU round-trip self-check is now opt-in via `amdhv_fpu_check=1` (default off). It previously
  added an extra XSAVE and a 512-byte compare to every VM exit; the host/guest FPU swap itself is
  unchanged.

### Fixed
- APIC model state is serialized between task traps 10/11 and `vcpuRun()` with `vm->lock`. The
  unsynchronized read-modify-write on LAPIC IRR/ISR and the IOAPIC/ATPIC models could lose or
  duplicate an interrupt.
- `fKick`, `fRunCpu` and the runtime-writable globals (`gTprShadow`, `gMode`, `gRegistered`,
  `gLevel`, `gIoLogLevel`, `gActive`) now use atomic accesses instead of plain `volatile`.
- Removed a redundant instruction-length check in the DecodeAssists decoder.

## [0.4.0] — 2026-11-26

### Added
- `hv_vm_lapic_set_intr`, `hv_vm_send_ioapic_intr` and `hv_vm_lapic_msi` now really deliver interrupts
  to guest LAPICs. Their framework wire formats are decoded in `ApicState.hpp` and covered by host
  tests; `--apic-inject` drives all three to real guest handlers on hardware.
- `hv_vm_add_pio_notifier` / `hv_vm_remove_pio_notifier` are implemented with xnu's own
  `hv_io_notifier_grp_*` API instead of returning `HV_UNSUPPORTED`. A matching guest `OUT` sends an
  `hv_ion_message_t` and is suppressed. The client must hold a **send right** on the Mach port.
- The vCPU read-only page now publishes `HV_VM_EXITINFO_*` when the in-kernel APIC handles a
  matching event. `hv_vcpu_exit_info`, `hv_vcpu_exit_apic_access_read` and
  `hv_vcpu_exit_ioapic_eoi` are live-verified via `hvf-probe --exitinfo-mmio`. With no event all six
  exit helpers still answer `HV_ERROR`, as on Apple.

### Changed
- Task trap slots 8/9 are real PIO-notifier handlers, so the provider has 28 real trap handlers and
  four logging stubs. The kext imports 398 kernel symbols; `make test` runs 22 host tests.
- Compatibility records now distinguish "probed/answered" from "implemented", and report the
  loaded kext identity and the still-unprobed INIT/SIPI/#GP exit-info paths honestly.

### Fixed
- The two task-trap-10 opcodes were reversed: `0x6a` was a no-op and `0x73` read the vector from an
  opaque framework cookie. MSI was a separate no-op. IRR delivery now targets the decoded vCPU, with
  `0xff`/redirection hint reaching all vCPUs.
- Real-mode APIC MMIO was mis-decoded: `decodeMmio()` now accepts both `0x66` and `0x67` prefixes
  with an 8-byte instruction fetch, and `guestBytes()` adds the intra-page offset that the 4 KiB
  NPT lookup masks away.
- Nested-page-fault instruction length now comes from VMCB `0xD0`; AMD APM §15.7.1 makes `nRIP` zero
  for NPF, so the old length was reported as 0.

## [0.3.3] — 2026-11-26

### Fixed
- `hv_vm_sync_tsc` and the run loop share a TSC lock, a VM-wide sync generation and a per-vCPU
  applied generation. A sync that lands before, during or between runs reaches every vCPU on its
  next run and wins over a stale `set_tsc_relative` request. `tsc_offset_test` covers the decision;
  a post-reboot probe confirmed the VMCB offset changes from 0 to the sync value for a vCPU created
  before the sync.
- `setSpace()` holds `fRw` across the NPT-root lookup and bind, and `tVmDestroy` claims destruction
  under `vm->lock`; a second destroy and traps on a dying VM are refused. `tVmSyncTsc` and
  `tVcpuInterrupt` now pin the VM.
- Teardown keeps SVM on while live VMs exist; `disableAll()` sets a `gStopping` gate that new guest
  entries check before host save pages are freed. The PM notifier is removed before teardown and
  `super::stop()` is always called.
- The sleep epoch and flag are rechecked immediately before VMRUN, with the suspend flag now atomic;
  `rescan()` allocates host-save pages while suspended and `enableAll()` retries a partial enable.
- STI is moved out of VMRUN's interrupt shadow; TPR and CR2 page writes are applied before the
  NMI-window early return. VMCB clean bits and the TLB are reloaded when a full suspend/resume
  completes while a thread is frozen.
- `tVmCreate()` maps its real `IOReturn`, `managedOff()` keeps managed-MSR state intact when the
  core refuses a disable, and the user client rejects 64-bit scalars before truncating selectors.
- The in-kernel APIC MMIO shortcut is skipped when guest CR0.PG is set: VMCB `save.rip` is linear
  while `guestBytes()` takes a guest physical address.
- `tApicSubOp` decodes the sub-op tag from the low byte of word 0, so
  `hv_vcpu_apic_get_state`/`put_state` work on macOS 15.8.3 (`0x9003`/`0x9004` instead of
  `0x0003`/`0x0004`). Verified on hardware after the reboot: `--apic` reports 27 ok.
- Intercepted SMI (`0x62`) maps to VMX reason 6 (`OTHER_SMI`). VMX software exceptions now map type 5
  (#BP/#OF) to SVM type 3 (APM 15.20 Table 15-11); type 6 (ICEBP) keeps the INTn skip.
- VM creation refuses a host with `EFER.NXE` clear (APM 15.25.8), and SVM enablement reads EFER back
  after setting SVME (APM 15.30.1 makes SVME an MBZ write while `SVMDIS` is set): a CPU that ignored
  the write is not counted active and guest entry is refused instead of executing CLGI without SVME.
- `mustIntercept()` keeps every MSR the AMD core does not model intercepted, so a forwarded request
  for an Intel-only MSR cannot clear the MSRPM bits and make a Zen guest #GP. macOS 15.8.3 itself
  rejects those indices with `HV_BAD_ARGUMENT`, so the guard is defensive for forwarded calls.
- `AMDHV_MAX_CPUS` stays at 64: the kick IPI uses a 64-bit CPU mask, so raising the limit would
  silently drop `hv_vcpu_interrupt` on CPU 64+. `hv_api_constants_test` pins both CPU limits.

### Documentation
- `COMPATIBILITY_CHECKLIST.md` records the post-reboot validation on this tree: 20/20 host tests,
  clean static analysis, `hvf-smoke` PASS, `--matrix` 79/79, `--apic` 27 ok, `amd-info selftest`
  12/12 and zero failure counters. Paths that need conditions not reproducible from userspace are
  marked as untested rather than pending reboot.

## [0.3.2] — 2026-11-25

### Added
- `hv_api_constants_test` and `hv_kext_abi_test` guard the documented `HV_VM_ACCEL_APIC` bit and
  the xnu callback layout. `make test` now runs 20 host tests.

### Changed
- The kext reads the APIC-acceleration flag from a documented constant and declares the xnu
  callback struct from a shared header instead of repeating version-sensitive values inline. No
  runtime behaviour changes; APIC remains opt-in via `amdhv_apic=1`.
- `COMPATIBILITY_CHECKLIST.md` is now a table-driven developer reference listing all 79 x86
  Hypervisor.framework APIs and the AMD/SVM features with status and explanation.

### Fixed
- Documentation now reports the measured APIC result (`27 ok` of 32) and the real cause of the five
  `hv_vcpu_exit_*` `HV_ERROR` answers: AMDHV publishes no `HV_VM_EXITINFO_*` code for those helpers
  to decode. Test and version counts match the current tree.

## [0.3.1] — 2026-11-23

### Changed
- Kext sources are grouped by responsibility and `Vm.cpp` is split into vCPU, run-loop and
  shared-state modules. The tools share one naming style and document every function.
- The `v*` git tag is now the release version; `kext/Makefile` stamps it into the built
  `Info.plist`. Releases include `AMDHV-<version>-macos-x86_64.zip` so OCAT can find and unzip the
  kext for update checks.
- CI adds clang static analysis, plist validation and downloadable artifacts.

### Fixed
- The public ring header no longer divides by zero when initialised with size 0; added a host test.

### Documentation
- Added ADRs for the source layout and host-testing strategy, documented the OCAT setup, and
  corrected stale version and merge-status claims.

## [0.3.0] — 2026-11-23

### Added
- `hv_vcpu_set_tsc_relative` now applies the guest TSC offset through `TscOffset.hpp`.
- `hv_vmx_vcpu_set_shadow_access` is a compatibility no-op handler instead of a stub.
- In-kernel APIC foundation: `ApicState.hpp` models LAPIC/IOAPIC/8259A state with SDK-compatible
  layouts; task traps 10/11 and the per-vCPU thread-13 sub-ops are wired.
- Guest interrupt delivery for APIC VMs: 8259A/IOAPIC requests feed LAPIC IRR and are injected
  through VM-entry event injection before VMRUN.
- EOI handling and an NPF fallback that emulates absolute MOV accesses to the LAPIC and I/O APIC
  pages (`ApicMmio.hpp`), guarded by an exact decoded-address check.
- `hvf-probe --matrix`, `--apic`, `--apic-run`, `--apic-mmio` and new host tests
  (`tsc_offset_test`, `apic_test`, `apic_mmio_test`).
- `amdhv_apic=1` boot-arg documentation and a release runbook (`docs/SHIPPING.md`).

### Changed
- `hvf-probe` now measures all 79 exported x86 Hypervisor.framework calls; no API is "unverified".
- `HV_VM_ACCEL_APIC` is opt-in via `amdhv_apic=1` (default off), so existing clients keep the
  previously validated path.
- Internal: kext sources are grouped by responsibility and `Vm.cpp` is split into vCPU, run-loop
  and shared-state modules. Host-test coverage is now measurable with `make coverage` (99.24% of
  host-testable headers). No ABI or runtime behaviour change; rationale in `docs/decisions/`.

### Fixed
- SMAP panic in LAPIC `get_state`: the ext struct is built in a kernel buffer and copied with
  `copyout`/`copyin`.
- IOAPIC state used the wrong arg word and the wrong struct offset (`state` starts at `+8`).
- Thread-13 state tags decoded as `0xe003`/`0xe004`; real-mode MMIO instructions with `0x66`
  operand-size prefix decoded correctly.

### Known gaps (not shipped as supported)
- Five `hv_vcpu_exit_*` helpers still answer `HV_ERROR`; they never reach the kext and need a
  userspace interpose shim.
- `hv_vcpu_apic_read`/`write` are accepted as no-ops; their private argument encoding is not decoded.
- Sleep/wake with a live guest is code-fixed but not hardware-validated (S3/S4).
- Full AMD APM Vol. 2 Ch. 15 / App. B coverage is not claimed.

## [0.2.0] — 2026-11-22

- Sleep/wake fix with VM-local state and suspend epoch; released from tag `v0.2.0`.
- Full documentation of API and APM limitations (`COMPATIBILITY_CHECKLIST.md`, `CAPABILITIES.md`).

## [0.1.2] — 2026-11-22

- Rebuilt kext installed and validated across VZ, Docker Desktop, VirtualBox, Android emulator and
  QEMU Linux; capability words derived from implemented controls.

## [0.1.0] — 2026-11-14

- First public release: SVM core, nested paging, Hypervisor.framework trap registration.
