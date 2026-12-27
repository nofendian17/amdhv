/*
 * TscOffset.hpp - the VMCB TSC offset a framework client asked for.
 *
 * hv_vcpu_set_tsc_relative() wants the guest TSC to read hv_tsc_clock() + value. AMDHV implements
 * hv_tsc_clock() as rdtsc + (adjust - base), where both words live in the framework's commpage, so
 * the VMCB offset the core must load is (adjust - base) + value. The arithmetic is unsigned and
 * wraps exactly as the hardware's TSC offset does. Keeping it here makes it testable without a
 * reboot (tests/tsc_offset_test.cpp).
 */
#ifndef AMDHV_TSC_OFFSET_HPP
#define AMDHV_TSC_OFFSET_HPP

#include <stdint.h>

namespace amdhv {
namespace tsc {

/** VMCB.tscOffset so that guest TSC = rdtsc + result = hv_tsc_clock() + relative. */
inline uint64_t guestOffset(uint64_t clockBase, uint64_t clockAdjust, uint64_t relative)
{
    return (clockAdjust - clockBase) + relative;
}

inline uint64_t sleepLoss(uint64_t tscBeforeSleep, uint64_t tscAfterWake)
{
    return tscAfterWake < tscBeforeSleep ? tscBeforeSleep - tscAfterWake : 0;
}

/**
 * Time the host spent asleep, from two readings of (wall clock, absolute time).
 * Wall time advances while the host sleeps, absolute time does not; the
 * difference is the sleep. Saturates at zero because the RTC is only
 * second-granular and can make the wall reading look shorter.
 */
inline uint64_t sleepDuration(uint64_t wallAdvanced, uint64_t awakeAdvanced)
{
    return wallAdvanced > awakeAdvanced ? wallAdvanced - awakeAdvanced : 0;
}

/** Whether the commpage clock still needs the current host TSC loss folded in. The
 * per-run fast path only takes the VM-wide tscLock when this is true. */
inline bool clockFoldPending(uint64_t hostTscLoss, uint64_t appliedHostTscLoss)
{
    return hostTscLoss != appliedHostTscLoss;
}

/* The framework sets flag bit 0x100 in the rw slice for hv_vcpu_set_tsc_relative. */
constexpr uint64_t kRelativeFlag = 0x100ull;

/** Flags word after a VM-wide hv_vm_sync_tsc: the pending relative request is consumed so a later
 * run cannot reapply (adjust - base) + relative over the VM-wide offset. */
inline uint64_t flagsAfterSync(uint64_t flags) { return flags & ~kRelativeFlag; }

/** Whether a pending set_tsc_relative request is still live in a flags word. */
inline bool relativeApplies(uint64_t flags) { return (flags & kRelativeFlag) != 0; }

/** A VM-wide sync after this run's flags snapshot wins over a pending relative request. */
inline bool relativeApplies(uint64_t flags, uint64_t genAtEntry, uint64_t genNow)
{
    return relativeApplies(flags) && genAtEntry == genNow;
}

/** Which VMCB offset write this run has to perform. Sync is performed by the core's run loop. */
enum class OffsetChoice : uint8_t { None, Relative, Sync };

/**
 * @brief Decide the offset write from the run's snapshots and the VM's sync generation.
 *
 * `appliedGen` is the generation whose offset this vCPU's VMCB already holds. A sync that has not
 * been applied yet wins even when it completed before this run started: otherwise the VM-wide
 * offset would never reach a vCPU created before the sync. A sync after the flags snapshot also
 * invalidates a captured relative request, so clients cannot layer both offsets. The run loop
 * loads a pending sync right before VMRUN, so it also overrides a relative request applied here.
 *
 * @param flags Flags word captured at run entry.
 * @param genAtEntry Sync generation captured at run entry.
 * @param genNow Sync generation under the TSC lock before the write.
 * @param appliedGen Sync generation already applied to this vCPU's VMCB.
 * @return The OffsetChoice result.
 */
inline OffsetChoice chooseOffset(uint64_t flags, uint64_t genAtEntry, uint64_t genNow, uint64_t appliedGen)
{
    if (appliedGen != genNow)
        return OffsetChoice::Sync;
    if (relativeApplies(flags, genAtEntry, genNow))
        return OffsetChoice::Relative;
    return OffsetChoice::None;
}

struct Sync {
    uint64_t offset;
    uint64_t hostTscLoss;
    uint64_t generation;
};

inline uint64_t syncedOffset(const Sync &sync, uint64_t hostTscLossNow)
{
    return sync.offset + (hostTscLossNow - sync.hostTscLoss);
}

class SyncCell {
public:
    void publishSerialised(uint64_t offset, uint64_t hostTscLoss)
    {
        const uint64_t seq = __atomic_load_n(&fSeq, __ATOMIC_RELAXED);
        __atomic_store_n(&fSeq, seq + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&fOffset, offset, __ATOMIC_RELAXED);
        __atomic_store_n(&fHostTscLoss, hostTscLoss, __ATOMIC_RELAXED);
        __atomic_store_n(&fSeq, seq + 2, __ATOMIC_RELEASE);
    }

    bool readUnlessPublishing(Sync *out) const
    {
        const uint64_t before = __atomic_load_n(&fSeq, __ATOMIC_ACQUIRE);
        out->offset = __atomic_load_n(&fOffset, __ATOMIC_RELAXED);
        out->hostTscLoss = __atomic_load_n(&fHostTscLoss, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint64_t after = __atomic_load_n(&fSeq, __ATOMIC_RELAXED);
        out->generation = before / 2;
        return before == after && (before & 1) == 0;
    }

    uint64_t generation() const { return __atomic_load_n(&fSeq, __ATOMIC_ACQUIRE) / 2; }

private:
    uint64_t fSeq = 0;
    uint64_t fOffset = 0;
    uint64_t fHostTscLoss = 0;
};

} // namespace tsc
} // namespace amdhv

#endif
