# ADR-001: Group kext sources by responsibility, split Vm.cpp, keep Frontend.cpp whole

## Status
Accepted

## Date
2026-11-23

## Context
`kext/Source/` was flat: 37 files and ~8,700 lines, with two files dominating:
`Vm.cpp` (1,746 lines, two OSObject classes, a ~530-line `run()`) and
`Frontend.cpp` (1,582 lines). Finding the code for a single concern meant
scanning unrelated functions, and the vCPU run loop shared a translation unit
with page-table and VM-registry code.

Constraints that shaped the change:

- The kext builds with `-mkernel -fapple-kext -fno-exceptions -fno-rtti -nostdinc`.
  IOKit classes use manual `retain()`/`release()`; no STL is available.
- `include/AMDHVShared.h` is the kext-tools ABI. Its structs, the VMCB
  `static_assert` offsets, trap indices and `Info.plist` must not move.
- The kext cannot be exercised in a normal test process, so compile-time and
  symbol checks (`check-kext-symbols.sh`) are the only local proof of safety.

## Decision
Move sources into seven groups — `core/`, `svm/`, `memory/`, `vmcs/`, `arch/`,
`policy/`, `diag/` — and add every group to the kext Makefile's include path so
existing short `#include "X.hpp"` names keep working.

Split `Vm.cpp` along its real dependency boundaries:

- `Vm.cpp` (688 lines): vCPU lifecycle, registers, MSR/FPU/VMCS access.
- `VmRun.cpp` (582 lines): the VMRUN loop and the exit-code classifier it uses.
- `VmShared.cpp` (589 lines): nested page tables, address spaces, VM registry.

Keep `Frontend.cpp` (1,881 lines) as one translation unit, with section banners
for navigation. The counts above include the Doxygen blocks added later; the
split itself removed 1,083 lines from the original `Vm.cpp`.

## Alternatives Considered

### Leave the flat layout
- Pros: zero churn, no path changes in tests or docs.
- Cons: the two largest files keep hiding unrelated concerns; every new symbol
  lands in the same directory. Rejected: the readability cost recurs on every
  change.

### Also split Frontend.cpp
- Pros: no file over ~600 lines.
- Cons: its entire body is one anonymous namespace with shared state
  (`gRegistered`, `gLiveVms`, `gSvc`, trap tables, callbacks). Splitting it means
  exporting ~15 internal symbols through a new header and converting
  file-local linkage to external linkage. Rejected: higher risk than the
  benefit without runtime verification on AMD hardware. Revisit if the front
  end is genuinely extended again.

### Group directories without splitting Vm.cpp
- Pros: smaller diff.
- Cons: a 1,746-line file stays; directory grouping alone does not make the
  run loop easier to find. Rejected.

## Consequences
- New source files must land in the matching group; the kext Makefile now uses
  `find Source -name '*.cpp'`, so no Makefile edit is needed for a new file.
- Host tests and docs had their include paths updated; the codegraph index was
  re-synced after the moves.
- No behaviour change: a line-by-line comparison of the original `Vm.cpp`
  against the three new files showed 0 original lines lost, the imported-symbol
  count stayed at 393, and all 18 host tests still pass.
- `Frontend.cpp` remains above the usual ~1,000-line inspection threshold. The
  section banners and this ADR are the accepted mitigation.

> The counts above (393 symbols, 18 host tests) are from the 2026-11-23 change. The 2026-12-11
> update recorded 404 imported symbols; the tree now runs 25 host tests (2026-12-25). The decision
> itself is unchanged.

## Update 2026-12-08: extract the front-end data model
The rejected "export internals through a header" option was later taken *partially*: the shared-page
layout constants and the `HvVm`/`HvVcpu` structures now live in dedicated headers by use case
(`SharedPageLayout.hpp` for the ABI offsets, `HvVmObjects.hpp` for the objects, `HvReturnCodes.hpp`
for return codes/entitlements) under `amdhv::hv::detail`, pulled back into `Frontend.cpp`'s
anonymous namespace with a `using namespace`. Rationale: the offset tables and struct bodies are
pure layout, and keeping them out of the trap logic makes the behaviour easier to read. The public
front-end surface is likewise split: `Frontend.hpp` (start/stop lifecycle) vs `HvRuntimeControl.hpp`
(mode/sysctl/TPR-shadow knobs used by the user client).

What was *not* carried out is the part the rejection was really about: the mutable shared state
(`gRegistered`, `gLiveVms`, `gSvc`, the trap tables, the callbacks) stays file-local, so no state has
external linkage and `Frontend.cpp` is still one translation unit. The modified state model is
`constexpr` constants and POD-like structs, which carry no init-order or linkage hazard. Imported
symbols stayed at 404 for this change (403 in the then-current tree after the unrelated memory-cap
removal) and all 23 host tests passed. `Frontend.cpp` stays whole; this ADR still governs.

## Related

- [../COMPATIBILITY_CHECKLIST.md](../COMPATIBILITY_CHECKLIST.md) — API and SVM evidence.
- [../README.md](../README.md) — the documentation map.
- [ADR-002](ADR-002-host-testing-strategy.md) — the testing strategy that pairs with this layout.
