/*
 * TscAuxPolicy.hpp - when to write IA32_TSC_AUX around VMRUN.
 *
 * VMRUN does not switch IA32_TSC_AUX, so the kext puts the guest's 32-bit value in
 * the real MSR before entry and restores the host's after exit. Most of the time
 * both values are 0 (macOS leaves TSC_AUX zero), so the common case can skip the
 * WRMSR on entry and only read the MSR back after the run to catch a native guest
 * write (TSC_AUX is not intercepted in the MSR permission bitmap).
 *
 * Pure C++ so host tests can cover the swap and restore decisions.
 */
#ifndef AMDHV_TSCAUX_POLICY_HPP
#define AMDHV_TSCAUX_POLICY_HPP

#include <stdint.h>

namespace amdhv {
namespace tscaux {

static inline uint32_t fromMsr(uint64_t value)
{
    return static_cast<uint32_t>(value);
}

static inline bool needsSwap(uint32_t host, uint32_t guest)
{
    return host != guest;
}

struct RestorePlan {
    uint32_t guest;        /* value the VMCB shadow must hold after the run */
    bool     updateGuest;  /* the guest changed the real MSR natively */
    bool     restoreHost;  /* the real MSR must be put back to the host value */
};

static inline RestorePlan planRestore(uint32_t current, uint32_t host, uint32_t guestBefore)
{
    return { current, current != guestBefore, current != host };
}

} // namespace tscaux
} // namespace amdhv

#endif /* AMDHV_TSCAUX_POLICY_HPP */
