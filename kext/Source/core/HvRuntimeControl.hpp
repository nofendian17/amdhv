/*
 * HvRuntimeControl.hpp - run-time control of the Hypervisor.framework front end,
 * used by the user client (amd-info hv ...). Registration lifecycle itself
 * (start/stop) stays in Frontend.hpp; this header is only the live knobs.
 */
#ifndef AMDHV_HV_RUNTIME_CONTROL_HPP
#define AMDHV_HV_RUNTIME_CONTROL_HPP

#include <stdint.h>

namespace amdhv {
namespace hv {

/* Mode 0 requests unregister; XNU release calls are not an in-flight dispatch barrier.
 * Do not treat a successful return as proof that provider callbacks have quiesced.
 * Modes 1 and 2 register (or just change the mode). */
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
