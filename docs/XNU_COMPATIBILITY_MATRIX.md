# XNU / macOS compatibility matrix

This matrix separates three kinds of evidence:

1. **Source review** — a specific Apple XNU source tag was inspected.
2. **Runtime observation** — AMDHV was loaded and exercised on a machine reporting the listed macOS build.
3. **Compatibility approval** — the exact build and provider ABI were validated sufficiently to be included in an allowlist.

A source-reviewed tag is not automatically the exact XNU source used by a released macOS build. A successful run on one macOS build does not approve adjacent builds.

## Recorded evidence

| macOS release | `kern.osversion` / build ID | `kern.osrelease` | `kern.version` / XNU version | Source tag comparison | Runtime evidence | Allowlist |
| --- | --- | --- | --- | --- | --- | --- |
| macOS 15.8.3 | 24H241 (recorded in project checklist) | Not recorded | Not recorded | No exact tag-to-build mapping recorded | AMD Ryzen 5 3600 validation host is recorded; per-run kernel build string was not captured | **Not approved** |
| macOS 26.7.3 (Tahoe; SDK 26.5) | 25G342 | 25.6.0 | `xnu-12377.161.15.701.48~2/RELEASE_X86_64` | No matching public tag (GitHub 404); provider headers compared with `xnu-11417.140.69` and `xnu-12377.121.6` | Static/binary audit 2026-12-25 on AMDHV 0.7.4: 404/404 imports resolve, `_hv_get_support` disassembly matches the decoder; host tests 24/24 on the lifecycle build, then 25/25 with the compatibility batch. After reboot 2026-12-25: kext `com.amdhv.AMDHV` 0.7.4 loaded (lifecycle build UUID `282B1208-42E0-3593-A343-666569A58445`, then compatibility UUID `C10A2BD6-85CE-3BE4-9AE7-C8B290953FB0`), `kern.hv_support=1`, `amdhv-info hv status` registered/mode 1/sysctl replaced, `amdhv-smoke` PASS, `enableFailures`/`assertFailures`/`vmInvalidExits`/`vmFpuMismatches` all 0 | **Not approved** |
| XNU source tag `xnu-11417.140.69` | n/a | n/a | Source tag | Header and implementation reviewed | Source-level ABI comparison only; no tag-specific runtime claim | **Not approved** |
| XNU source tag `xnu-12377.121.6` | n/a | n/a | Source tag | Header and implementation reviewed | Source-level ABI comparison only; no tag-specific runtime claim | **Not approved** |

**Current conclusion:** the two XNU tags are source-reviewed references, not an approved macOS build range. The existing hardware observations are useful regression evidence but do not fill the missing build-to-source mapping. No runtime whitelist is enabled.

## Capture exact identity on each test machine

Run these commands after boot and attach the complete output to the test record:

```sh
sw_vers
printf '\n--- kernel build ID ---\n'
sysctl -n kern.osversion
printf '\n--- Darwin kernel release ---\n'
sysctl -n kern.osrelease
printf '\n--- kernel version string ---\n'
sysctl -n kern.version
printf '\n--- uname ---\n'
uname -a
printf '\n--- SDK version used to build ---\n'
xcrun --sdk macosx --show-sdk-version
```

AMDHV logs `kern.osversion` and `kern.version` at front-end startup. Preserve those log lines with the test report. The SDK version is a build input and must not be substituted for the running kernel identity.

## Per-build validation record

Do not mark a row approved until all fields below are available:

| Field | Required evidence |
| --- | --- |
| Hardware | CPU model, stepping, microcode/BIOS version, logical CPU count |
| OS identity | Product version, build ID, Darwin release, full `kern.version` |
| Build inputs | Xcode/CLT version, SDK version, AMDHV commit SHA |
| Provider ABI | `hv_get_support` decode result; registration and callback layout validation |
| SVM baseline | Per-CPU SVM availability, common feature intersection, ASID count and guest physical width |
| Runtime | Boot registration, `kern.hv_support`, VM create/run/destroy, suspend/resume, shutdown |
| Concurrency | CPU online/offline and concurrent VM/vCPU lifecycle tests |
| Teardown | Explicit evidence of safe provider quiescence; absent this, unload remains prohibited |
| CI | Host tests, plist validation, static analysis and KEXT/tools build for the exact commit |
| Result | PASS / FAIL / NOT TESTED, test date, operator and logs |

## Approval policy

- Do not use a broad macOS major/minor range as a substitute for exact build IDs.
- Do not infer an XNU tag from a nearby macOS release number.
- Do not add a build to a runtime allowlist based only on source-header equality.
- Keep unknown or untested builds out of the supported set.
- A build that fails ABI decoding or a required registration check must fail closed before provider takeover.
- Even an approved runtime build does not make provider unload safe. The separate dispatch-quiescence issue remains P0 until a real XNU-side or resident-provider solution is demonstrated.

## Source references

- Apple XNU source tags reviewed for the private provider interface:
  - https://github.com/apple-oss-distributions/xnu/tree/xnu-11417.140.69
  - https://github.com/apple-oss-distributions/xnu/tree/xnu-12377.121.6
- Apple XNU source tree and build instructions: https://github.com/apple-oss-distributions/xnu
- `kern.osversion` is the kernel build identifier; launchd reads `KERN_OSVERSION` while initializing it from the system build version: https://github.com/apple-oss-distributions/launchd/blob/main/support/launchctl.c
- XNU's build version is derived from the SDK/KDK `System.kext` `CFBundleVersion`; this is a build-system version, not a guarantee that a released macOS kernel exactly matches a reviewed source tag: https://github.com/apple-oss-distributions/xnu/blob/main/doc/building/xnu_version.md