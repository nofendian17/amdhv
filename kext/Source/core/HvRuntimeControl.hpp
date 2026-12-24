/*
 * HvRuntimeControl.hpp - run-time control of the Hypervisor.framework front end,
 * used by the user client (amdhv-info hv ...). Registration lifecycle itself
 * (start/stop) stays in Frontend.hpp; this header is only the live knobs.
 */
#ifndef AMDHV_HV_RUNTIME_CONTROL_HPP
#define AMDHV_HV_RUNTIME_CONTROL_HPP

#include <stdint.h>

namespace amdhv {
namespace hv {

/* Mode 0 is rejected while registered: XNU release calls are not an in-flight dispatch barrier.
 * Mode 1/2 registration and the kern.hv_support switch are serialized by the front end's
 * lifecycle lock; mode changes only clamp to 2 and publish the mode. */
bool setMode(uint32_t mode);
bool setSysctl(bool on);
bool setTprShadow(bool on);      /* offer the TPR shadow to VMs created afterwards */
bool tprShadow();
bool fpuCheck();          /* amdhv_fpu_check=1: keep the per-exit FPU round-trip self-check */
uint32_t mode();
bool registered();
bool sysctlTaken();

} // namespace hv
} // namespace amdhv

#endif /* AMDHV_HV_RUNTIME_CONTROL_HPP */
