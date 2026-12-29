/*
 * Stats.hpp - per-CPU counters behind `amdhv-info stats`.
 *
 * The hot paths update their counters dozens of times per guest exit.  A single
 * shared AMDHVStats made every vCPU's atomic increment bounce the same cacheline
 * between host CPUs.  Each CPU now owns a cacheline-aligned block of counters and
 * `getStats` sums them into the public ABI struct.
 *
 * Pure C++ over AMDHVStats, so host tests can check the aggregation.
 */
#ifndef AMDHV_STATS_HPP
#define AMDHV_STATS_HPP

#include <stddef.h>
#include <stdint.h>

#include "../../../include/AMDHVShared.h"

namespace amdhv {
namespace stats {

/* cpu_number() is not capped by AMDHV_MAX_CPUS (the SVM cap); the extra slot
 * catches a CPU beyond the table instead of dropping its counts. */
constexpr unsigned kMaxCpus = 256;
constexpr unsigned kNumBlocks = kMaxCpus + 1;
constexpr unsigned kFieldCount = sizeof(AMDHVStats) / sizeof(uint64_t);
static_assert(kFieldCount == 111, "AMDHVStats field count");

struct alignas(64) CpuCounters {
    uint64_t v[kFieldCount];
};

inline constexpr unsigned fieldIndexOf(size_t byteOffset)
{
    return static_cast<unsigned>(byteOffset / sizeof(uint64_t));
}

/* LAPIC MMIO NPF offset histogram bucket: 64-byte granules across the 4 KiB page. */
inline unsigned lapicBucket(uint32_t off)
{
    return (off >> 6) & 63u;
}

/* Every field of AMDHVStats, in index order.  Used by aggregate() so the
 * compiler adds named members (no strict-aliasing shortcut). */
#define AMDHV_STATS_FIELD_LIST(X)        \
    X(probeRuns)                         \
    X(enableCalls)                       \
    X(enableCpusOk)                      \
    X(enableFailures)                    \
    X(disableCalls)                      \
    X(sleepEvents)                       \
    X(wakeEvents)                        \
    X(clientOpens)                       \
    X(clientCalls)                       \
    X(assertFailures)                    \
    X(selftestRuns)                      \
    X(selftestCpusOk)                    \
    X(logBytesTotal)                     \
    X(logReentries)                      \
    X(logLevel)                          \
    X(vmCreates)                         \
    X(vmRuns)                            \
    X(vmExits)                           \
    X(vmInvalidExits)                    \
    X(vmMaps)                            \
    X(vmMapFailures)                     \
    X(vmUnmaps)                          \
    X(vmProtects)                        \
    X(vmNptFaults)                       \
    X(vmPagesMapped)                     \
    X(vmFpuMismatches)                   \
    X(vmHltReinjectExtInt)               \
    X(vmHltShadowReturns)                \
    X(vmEventInjExtIntLoads)             \
    X(vmEventInjExtIntNew)               \
    X(vmEventInjLast)                    \
    X(vmLapicMmioNpf)                    \
    X(vmLapicMmioEoi)                    \
    X(vmLapicMmioIcr)                    \
    X(vmLapicMmioTmrLvt)                 \
    X(vmLapicMmioTmrInit)                \
    X(vmLapicMmioTmrDiv)                 \
    X(vmInternalContinues)               \
    X(vmNptGuardDrops)                   \
    X(vmExitCpuid)                       \
    X(vmExitMsr)                         \
    X(vmExitIoio)                        \
    X(vmExitHlt)                         \
    X(vmExitIntr)                        \
    X(vmExitVmcall)                      \
    X(vmExitCr)                          \
    X(vmExitOther)

inline void addAt(CpuCounters *c, unsigned field, int64_t n)
{
    __atomic_fetch_add(&c->v[field], static_cast<uint64_t>(n), __ATOMIC_RELAXED);
}

inline void aggregate(const AMDHVStats &base, const CpuCounters *blocks, unsigned n, AMDHVStats *out)
{
    *out = base;
#define AMDHV_AGG(field) out->field += blocks[c].v[fieldIndexOf(offsetof(AMDHVStats, field))];
    for (unsigned c = 0; c < n; c++) {
        AMDHV_STATS_FIELD_LIST(AMDHV_AGG)
        const unsigned firstBucket = fieldIndexOf(offsetof(AMDHVStats, vmLapicMmioBucket));
        for (unsigned b = 0; b < 64; b++)
            out->vmLapicMmioBucket[b] += blocks[c].v[firstBucket + b];
    }
#undef AMDHV_AGG
}

} // namespace stats
} // namespace amdhv

#endif /* AMDHV_STATS_HPP */
