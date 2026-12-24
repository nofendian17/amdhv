# Hypervisor provider lifecycle audit

Audit date: 2026-12-20  
Audited branch: `feat/zen-compatibility-hardening`  
Audited AMDHV revision: `ff40c18f4e7e36d777cb2f8283bde2666368666e`  
XNU source revision reviewed: `xnu-12377.121.6`

## Executive result

**Provider unregister and takeover are not proven safe while the XNU provider interface has no quiescence barrier. Treat native provider takeover as resident-only for now. Do not claim safe runtime unregister, reload, or KEXT unload.**

AMDHW's VM/vCPU object pinning protects many object-lifetime paths after a handler has entered AMDHV. It does not protect provider code from a trap/callback already dispatched by XNU but not yet entered AMDHV.

## Findings

### P0 — XNU release operations do not drain in-flight dispatch

In `osfmk/kern/hv_support_kext.c`, `hv_release_traps()` locks, clears `trap_count`, executes a memory barrier, clears `traps`, and unlocks. The `HV_TRAP_DISPATCH` macro reads `trap_count` and then invokes `traps[index]` without that mutex or an in-flight reference.

Likewise, `hv_release_callbacks()` clears the callback struct and disables callbacks under the mutex, but `hv_suspend()` and `hv_resume()` read/invoke callback fields without that mutex or a drain protocol. `hv_suspend()` checks the enabled flag and then calls the suspend pointer; release can clear that pointer between those operations.

**Impact:** release returning does not prove no AMDHV function is running or can still be entered. An AMDHV-side counter incremented only after handler entry cannot close the dispatch-before-entry race.

Source: [XNU hv_support_kext.c, xnu-12377.121.6](https://github.com/apple-oss-distributions/xnu/blob/xnu-12377.121.6/osfmk/kern/hv_support_kext.c). The same behavior was source-reviewed in `xnu-11417.140.69`.

### P0 — `gLiveVms == 0` is not a provider-quiescence condition

`setMode(0)` refuses unregister only when `gLiveVms > 0`. That counter tracks VM objects created in `vmCreate()`, not active trap handlers or XNU callbacks.

For example, `tVmCreate()` performs entitlement and argument validation before calling `vmCreate()`, where `gLiveVms` is incremented. A stop/unregister can observe zero while `tVmCreate()` is already executing. When it later publishes the task target, it uses `gTargetLock`. `hv::stop()` currently frees that lock after `setMode(0)` returns true. Callbacks can similarly be executing before any VM is published.

**Impact:** the zero-VM check cannot justify releasing tables, freeing `gTargetLock`, or disabling SVM. A handler can still be executing or enter AMDHV after the check.

Relevant AMDHV paths in `Frontend.cpp`: `tVmCreate()`, `vmCreate()`, `registerTraps()`, `setMode(0)`, and `stop()`.

### P0 — Initial provider takeover also releases Apple's registrations without a drain

`registerTraps()` calls `hv_release_traps()` for both trap types and `hv_release_callbacks()` before installing AMDHV's tables/callbacks. The XNU release implementation above is not a drain barrier.

**Impact:** takeover can race with an invocation dispatched through the previous provider/callbacks. This is not only an unload concern; it applies during initial takeover. The previous provider's function tables/callback values are not saved, so a later installation failure cannot restore them.

### P1 — Runtime lifecycle operations are not serialized

The user-client control method can call `setMode()` and `setSysctl()` from privileged requests; startup and stop also call these routines. `gRegistered` uses atomic loads/stores, but there is no lifecycle mutex serializing the compound operations (check, release, install, publish). `gSupportPtr`, `gSupportSaved`, and `gSupportSet` are also updated without a common lock.

**Impact:** concurrent administrative requests or overlap with service stop can interleave registration and sysctl transitions. Atomic access to the boolean does not make the multi-step lifecycle operation atomic.

### P1 — Failed provider installation has no rollback to the previous provider

During takeover, AMDHV releases the existing tables before installing its own. If a later trap or callback installation fails, AMDHV releases its partial registrations. It does not restore Apple's previous tables/callbacks.

**Impact:** a failed partial takeover can leave the kernel without the previous provider's registrations.

### P1 — Service stop with live VMs needs explicit object-lifetime proof

`com_amdhv_AMDHV::stop()` removes the power notifier, calls `amdhv::hv::stop()`, and, if that returns false because live VMs exist, deliberately leaves SVM enabled and then calls `super::stop(provider)`. The frontend retains global pointers such as `gSvc` and provider callbacks/traps when unregister is refused.

**Impact:** source review does not establish that the IOService object and every object referenced by remaining traps/callbacks remain alive after `stop()`. This needs an explicit retain/ownership proof or lifecycle test. Keeping SVM save pages allocated is not sufficient proof.

## Existing protections

- Task traps resolve the current task target under `gTargetLock` and pin VM in-flight references.
- Thread traps validate vCPU pointers against a live registry before dereferencing and pin vCPU/VM state under `gTargetLock` and `vm->lock`.
- VM/vCPU destroy paths mark objects as dying, prevent new pins, kick running vCPUs, and wait for object-level references to drain.
- SVM enable/disable/rescan/suspend/resume operations are serialized by the SVM lifecycle lock.

These protections address object lifetime after AMDHV code is running. They do not solve XNU's provider dispatch-to-entry race.

## Implementation follow-up (2026-12-20)

The provider control path was hardened on `feat/zen-compatibility-hardening`:

- `setMode(0)` now refuses runtime unregister whenever AMDHV is registered. It no longer treats `gLiveVms == 0` as sufficient evidence to release XNU trap/callback tables.
- `hv::stop()` now refuses before clearing `kern.hv_support` or freeing `gTargetLock` when the provider is still registered.

This is a conservative guard only. It does **not** prove that the owning `IOService` or the KEXT image remains resident after `com_amdhv_AMDHV::stop()` calls `super::stop(provider)`. That service/module lifetime problem remains P0 and must be resolved before claiming safe unload or termination. No quiescence guarantee is inferred from these changes.

## Follow-up (2026-12-25)

Runtime lifecycle transitions are now serialized by `gLifecycleLock` in `Frontend.cpp`:
`setMode()`, `setSysctl()`, and `stop()` hold the lock across their multi-step state
checks/updates, and `gSupportSet` is read/written atomically for the stateless query path.
This addresses the P1 "Runtime lifecycle operations are not serialized" finding only. The P0
dispatch-quiescence and failed-takeover rollback limitations above remain open.

## Recommended disposition

1. Keep `amdhv_hv` provider takeover opt-in and experimental.
2. Do not advertise `setMode(0)` as safe unregister/unload. Until XNU provides a documented quiescence mechanism, reject runtime unregister rather than relying on `gLiveVms`.
3. Do not free `gTargetLock`, SVM host-save memory, or provider-owned state solely because `hv_release_*` returned.
4. Serialize AMDHV's own mode/sysctl transitions. This hardens concurrent controls but does not fix XNU's dispatch race.
5. For unloadable operation, require a supported XNU-side quiescence contract or a permanently resident provider whose dispatch targets and backing state remain valid for the kernel lifetime.
6. Add controlled VM-create-vs-stop, trap-dispatch-vs-release, callback-vs-release, and concurrent-admin-control tests where safe instrumentation permits. Such tests cannot prove absence of the dispatch-before-entry race.

## Evidence limits

This is a source-level audit of the AMDHV branch and the named XNU tag, not a hardware race reproduction. The private XNU provider interface is not a stable third-party KEXT ABI. No claim is made that every macOS build has identical implementation details.
