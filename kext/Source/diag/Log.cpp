#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>

#include "../../../include/AMDRing.h"
#include "KernelDecls.hpp"
#include "Log.hpp"

namespace amdhv {

AMDHVStats gStats;

namespace stats {
alignas(64) CpuCounters gCpuCounters[kNumBlocks];
} // namespace stats

namespace log {
namespace {

const uint32_t kRingSize = 64 * 1024;
const uint32_t kLineMax  = 256;

char          gBuf[kRingSize];
AMDHVRing       gRing;
IOSimpleLock *gLock;
uint64_t      gStartTicks;

#ifdef AMDHV_DEBUG
volatile uint32_t gLevel = AMDHV_LOG_DEBUG;
#else
volatile uint32_t gLevel = AMDHV_LOG_INFO;
#endif
uint32_t gIoLogLevel = AMDHV_LOG_INFO;

const char kLevelChar[] = { '-', 'E', 'W', 'I', 'D', 'T' };

/*
 * The ring is shared by every CPU, so it needs a lock. Take the interrupt-disabling form only when this CPU
 * is not already inside our own logging path: a second IOSimpleLockLockDisableInterrupt() on the same CPU
 * cannot make progress (the first one owns the lock and interrupts are off, so nothing will release it), which
 * is the shape of a spinlock-acquisition timeout. In that case just append without the lock and count it;
 * a corrupted log line is far better than a panic, and the counter tells you it happened.
 */
/* Reentrancy slots are indexed by cpu_number(), which is not capped by
 * AMDHV_MAX_CPUS (the SVM cap): logging from a CPU past the cap must take the
 * guarded path too, or a recursive log on that CPU spinlocks forever. */
const int kLogGuardCpus = 256;
volatile SInt32 gLogInFlight[kLogGuardCpus];

/**
 * @brief Append a formatted line to the kernel log ring.
 *
 * @param line Source line number.
 * @param len Length in bytes.
 */
void ringAppend(const char *line, uint32_t len)
{
    if (!gLock)
        return;
    int cpu = cpu_number();
    if (cpu >= 0 && cpu < kLogGuardCpus) {
        if (OSIncrementAtomic(&gLogInFlight[cpu]) != 0) {
            OSDecrementAtomic(&gLogInFlight[cpu]);
            OSIncrementAtomic64((volatile SInt64 *)&gStats.logReentries);
            amdhv_ring_write(&gRing, line, len);       /* re-entered on this CPU: best effort */
            return;
        }
    }
    IOInterruptState st = IOSimpleLockLockDisableInterrupt(gLock);
    amdhv_ring_write(&gRing, line, len);
    IOSimpleLockUnlockEnableInterrupt(gLock, st);
    if (cpu >= 0 && cpu < kLogGuardCpus)
        OSDecrementAtomic(&gLogInFlight[cpu]);
}

/**
 * @brief Write bytes into the framework shared page.
 *
 * @param level Page-table level (4 = PML4, 1 = PT).
 * @param sync Whether to wait for completion.
 * @param fmt printf-style format string.
 * @param ap Argument pointer.
 */
void vwrite(uint32_t level, bool sync, const char *fmt, va_list ap)
{
    if (!sync && level > __atomic_load_n(&gLevel, __ATOMIC_ACQUIRE))
        return;
    if (level > AMDHV_LOG_TRACE)
        level = AMDHV_LOG_TRACE;

    char line[kLineMax];

    /* mach_absolute_time() is nanoseconds on Intel-style timebases. */
    uint64_t us = (mach_absolute_time() - gStartTicks) / 1000;
    int n = snprintf(line, sizeof(line), "[%5llu.%06llu] %c cpu%d ",
                     (unsigned long long)(us / 1000000), (unsigned long long)(us % 1000000),
                     kLevelChar[level], cpu_number());
    if (n < 0 || n >= (int)sizeof(line) - 2)
        return;

    int m = vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, ap);
    if (m < 0)
        m = 0;
    int len = n + m;
    if (len > (int)sizeof(line) - 2)
        len = (int)sizeof(line) - 2;   /* truncated */
    if (len == 0 || line[len - 1] != '\n')
        line[len++] = '\n';
    line[len] = '\0';

    ringAppend(line, (uint32_t)len);
    OSAddAtomic64(len, (volatile SInt64 *)&gStats.logBytesTotal);

    if (sync || level <= __atomic_load_n(&gIoLogLevel, __ATOMIC_ACQUIRE))
        IOLog("AMDHV: %s", line);
}

} // namespace

/**
 * @brief Initialise the object after allocation.
 */
void init()
{
    if (!gLock) {
        gLock = IOSimpleLockAlloc();
        amdhv_ring_init(&gRing, gBuf, kRingSize);
        gStartTicks = mach_absolute_time();
    }

    uint32_t v = 0;
    if (PE_parse_boot_argn("amdhv_loglevel", &v, sizeof(v)) && v <= AMDHV_LOG_TRACE)
        __atomic_store_n(&gLevel, v, __ATOMIC_RELEASE);
    if (PE_parse_boot_argn("amdhv_iolog", &v, sizeof(v)) && v <= AMDHV_LOG_TRACE)
        __atomic_store_n(&gIoLogLevel, v, __ATOMIC_RELEASE);
}

/**
 * @brief Write state.
 *
 * @param level Page-table level (4 = PML4, 1 = PT).
 * @param fmt printf-style format string.
 */
void write(uint32_t level, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vwrite(level, false, fmt, ap);
    va_end(ap);
}

/**
 * @brief Write Sync.
 *
 * @param fmt printf-style format string.
 */
void writeSync(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vwrite(AMDHV_LOG_INFO, true, fmt, ap);
    va_end(ap);
}

/**
 * @brief Record a failed assertion in the kernel log.
 *
 * @param expr Failed assertion expression.
 * @param file Source file name.
 * @param line Source line number.
 */
void assertFailed(const char *expr, const char *file, int line)
{
    AMDHV_ERR("ASSERT FAILED: %s (%s:%d)", expr, file, line);
    OSIncrementAtomic64((volatile SInt64 *)&gStats.assertFailures);
}

/**
 * @brief Read state.
 *
 * @param cursor Current byte offset.
 * @param out Output array of four registers.
 */
void read(uint64_t cursor, AMDHVLogChunk *out)
{
    bzero(out, sizeof(*out));
    if (!gLock)
        return;

    /* Same rule as ringAppend: never take the ring lock a second time on the CPU that already holds it. */
    int cpu = cpu_number();
    if (cpu >= 0 && cpu < kLogGuardCpus && OSIncrementAtomic(&gLogInFlight[cpu]) != 0) {
        OSDecrementAtomic(&gLogInFlight[cpu]);
        OSIncrementAtomic64((volatile SInt64 *)&gStats.logReentries);
        out->length = amdhv_ring_read(&gRing, cursor, out->data, AMDHV_LOG_CHUNK_DATA, &out->nextCursor,
                                    &out->dropped);
        return;
    }
    IOInterruptState st = IOSimpleLockLockDisableInterrupt(gLock);
    out->length = amdhv_ring_read(&gRing, cursor, out->data, AMDHV_LOG_CHUNK_DATA, &out->nextCursor,
                                &out->dropped);
    IOSimpleLockUnlockEnableInterrupt(gLock, st);
    if (cpu >= 0 && cpu < kLogGuardCpus)
        OSDecrementAtomic(&gLogInFlight[cpu]);
}

/**
 * @brief Set Level.
 *
 * @param level Page-table level (4 = PML4, 1 = PT).
 */
void setLevel(uint32_t level)
{
    if (level <= AMDHV_LOG_TRACE)
        __atomic_store_n(&gLevel, level, __ATOMIC_RELEASE);
}

/**
 * @brief Return the nesting level of a page-table node.
 *
 * @return The uint32_t result.
 */
uint32_t level()
{
    return __atomic_load_n(&gLevel, __ATOMIC_ACQUIRE);
}

} // namespace log
} // namespace amdhv
