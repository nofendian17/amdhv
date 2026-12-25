# CPU support (AMD Zen)

AMDHV targets **AMD x86_64 CPUs with SVM (AMD-V)**. Support is **capability-based**, not a per-model allowlist: the kext enables SVM when the CPU exposes the required AMD/SVM features, regardless of Zen generation.

This page maps Zen families to the public CPUID reference tables at [InstLatx64 / AuthenticAMD](https://github.com/InstLatx64/InstLatx64/tree/master/AuthenticAMD) so developers can quickly tell whether a CPU is expected to be covered.

## How AMDHV decides support

The runtime probe (`kext/Source/svm/SVM.cpp`, `probeThisCpu` / `cpuUsable`) accepts a CPU when:

- CPUID vendor is `AuthenticAMD`.
- SVM is present (`CPUID 8000_0001:ECX` bit 2, `SVM`).
- SVM is not disabled by BIOS/firmware (`VM_CR.SVMDIS` is clear; see `MSR C001_0114`).
- The CPU can satisfy the common VM capability contract across usable CPUs (common SVM feature bits, minimum ASID count from `CPUID 8000_000A`, and a valid nested-paging guest-physical address width from `CPUID 8000_0008`).

Family/model/stepping are recorded for diagnostics (`AMDHV_INFO` / GetInfo), but they are **not** used to accept or reject a CPU.

## Zen series coverage

The InstLatx64 `AuthenticAMD` table contains CPUID dumps for Zen-family CPUs (K17/K19/K20 naming in that repository). All of these are expected to be covered by AMDHV's SVM capability checks, as long as SVM is enabled in firmware.

| Zen generation | CPUID family | InstLatx64 examples (non-exhaustive) | AMDHV code coverage | Runtime validation in this repo |
| --- | --- | --- | --- | --- |
| Zen 1 | 17h | Summit Ridge / Naples / Raven / Whitehaven (`0800F*`, `0810F*` GreatHornedOwl) | Yes (generic SVM path) | Not validated in this repo |
| Zen+ | 17h | Pinnacle Ridge (`0800F82*`) | Yes (generic SVM path) | Not validated in this repo |
| Zen 2 | 17h | Rome / Matisse / Castle Peak / Picasso / Renoir / Lucienne / Mendocino / VanGogh (`0830F*`, `0860F*`, `0870F*`, `08A0F*`, ...) | Yes (generic SVM path) | **Validated**: Ryzen 5 3600 (Matisse) on macOS Sequoia and macOS 26.7.3 with 0.7.4 (2026-12-25); see repo README/clients. Ryzen 7 5800H was tested by the original RyzenHV project (Zen 3, noted in README). |
| Zen 3 | 19h | Vermeer / Milan / Cezanne / Barcelo / Rembrandt (`0A00F*`, `0A20F*`, `0A40F*`, `0A50F*`) | Yes (generic SVM path) | Original RyzenHV tested Ryzen 7 5800H; this repo's own validation is primarily Zen 2. |
| Zen 4 | 19h | Genoa / Storm Peak / Raphael / Phoenix / Phoenix2 / Hawk Point / Bergamo (`0A10F*`, `0A60F*`, `0A70F*`, `0AA0F*`) | Yes (generic SVM path) | Not validated in this repo; 5-level NPT runtime on an LA57 host is still pending (see compatibility checklist). |
| Zen 5 | 1Ah (K20 in InstLatx64 filenames) | Granite Ridge / Turin / Turin D / Strix Point / Strix Halo / Krackan Point / Shimada Peak (`0B00F*`–`0B70F*`) | Yes (generic SVM path) | Not validated in this repo; 5-level NPT runtime on an LA57 host is still pending. |

> "Code coverage" here means the code path does not exclude the family/model. It is **not** a claim that every SKU has been boot-tested with AMDHV.

## Capability notes relevant to newer Zen CPUs

- **NPT (nested paging):** required. AMDHV uses NPT (`CPUID 8000_000A:EDX` NP/NPT feature) and checks host `EFER.NXE` before VM creation.
- **5-level NPT:** selected from host `CR4.LA57` when the CPU's guest-physical address width allows it. This is capability-based and is relevant to some Zen 4/5 hosts; runtime validation on an LA57 host is still pending.
- **Guest-physical width:** taken from `CPUID 8000_0008:EAX[23:16]` (or physical width when reported as zero), intersected across usable CPUs. Invalid/unknown widths fail closed.
- **ASIDs:** minimum ASID count is intersected across usable CPUs; a VM cannot be created when no valid common ASID pool is available.
- **Optional SVM features:** NRIP save, decode assists, flush-by-ASID, VMCB clean, etc. are consumed when present; absence is handled by the existing feature checks/fallbacks.
- **Guest CPUID feature masking:** the client's CPUID answer is filtered before guest re-entry
  (`kext/Source/policy/CpuidPolicy.hpp`, host-tested by `tests/cpuid_policy_test.cpp`). CPUID leaf
  7 subleaf 0 ECX clears PKU/OSPKE (macOS never enables PKRU in XCR0); Fn8000_0007 EDX clears
  `TscRateMsr` (no guest TSC scaling); Fn8000_000A EDX is intersected with the SVM features AMDHV
  implements (`NP`, `NRIPS`, `VMCB_CLEAN`, `FLUSH_BY_ASID`, `DECODE_ASSISTS`, `PAUSE_FILTER`,
  `PAUSE_THRESH`). `LBRV`, `SVML`, `TSCRATE`, `AVIC`, `vVMSAVE/VMLOAD`, `VGIF` and reserved bits are
  hidden from the guest. This masking is host-tested by `cpuid_policy_test` and was live-validated
  on 2026-12-25 with `amdhv-probe --cpuid-mask` (leaf 7.0 ECX `0xffffffe7`, Fn8000_0007 EDX
  `0xf7ffffff`, Fn8000_000A EDX `0x14e9`; unrelated leaves/subleaves unchanged).

## Not covered / not modeled

- Non-AMD CPUs.
- AMD CPUs without SVM, or with SVM disabled by BIOS/firmware.
- SEV / SEV-ES / SEV-SNP, AVIC, VGIF, LBRV, SVML, TSC scaling (not required for the current Hypervisor.framework/VZ path). Unsupported SVM/TSC-rate bits are hidden from the guest CPUID answer even when the host CPU reports them.
- "Code coverage" does not replace hardware validation. If you test a Zen model not listed as validated, record the exact CPU model, macOS build, `kern.osversion`, and `amdhv-info`/probe output.

## References

- InstLatx64 CPUID dumps (AuthenticAMD): <https://github.com/InstLatx64/InstLatx64/tree/master/AuthenticAMD>
- AMD CPUID/SVM feature behavior: AMD APM Vol. 2/3 (SVM/NPT/MSR references used by `kext/Source/svm/`).
- Project capability status: [COMPATIBILITY_CHECKLIST.md](COMPATIBILITY_CHECKLIST.md)
- XNU/provider contract notes: [XNU_COMPATIBILITY_MATRIX.md](XNU_COMPATIBILITY_MATRIX.md)
