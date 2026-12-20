/*
 * LateCpuPolicy.hpp - state rules for CPUs that come online after probe().
 *
 * Kept free of kernel headers so the decisions can be tested on any host
 * (tests/late_cpu_policy_test.cpp). The CPU_ACTIVE callback and rescan() are
 * serialized by gRescanLock; these helpers encode the ordering rules that apply
 * inside that lock.
 */
#ifndef AMDHV_LATE_CPU_POLICY_HPP
#define AMDHV_LATE_CPU_POLICY_HPP

namespace amdhv {
namespace svm {

/* CPU_ACTIVE carries the cpu_number() of the CPU that was started. */
static inline bool lateCpuEventIsTarget(bool activeEvent, unsigned int cpu, unsigned int maxCpus)
{
    return activeEvent && cpu < maxCpus;
}

/* Allocate before enabling, and keep the page while suspended so resume's enableAction()
 * can enable the CPU without allocating on the wake path. */
static inline bool lateCpuShouldAllocate(bool wantEnabled, bool stopping, bool haveHostSave)
{
    return wantEnabled && !stopping && !haveHostSave;
}

/*
 * Enable only after enableAll() succeeded and while neither sleep nor teardown is in
 * progress. suspend() sets the flag before it takes the lock, so a callback that is already
 * running sees the suspend before it writes EFER.SVME.
 */
static inline bool lateCpuShouldEnable(bool wantEnabled, bool suspended, bool stopping)
{
    return wantEnabled && !suspended && !stopping;
}

} // namespace svm
} // namespace amdhv

#endif /* AMDHV_LATE_CPU_POLICY_HPP */
