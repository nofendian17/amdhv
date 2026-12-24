/*
 * Frontend.hpp - native mode: the kext registers itself with xnu as the hypervisor provider, in the place of Apple's
 * AppleHV, so that the unmodified Hypervisor.framework talks to this kext directly (no shim, no DYLD_INSERT_LIBRARIES).
 *
 *   amdhv_hv=1        register the trap tables and callbacks: clients can create VMs and vCPUs and run them
 *   amdhv_hv=2        debugging only: answer success to the traps that are not implemented
 *   amdhv_hv_sysctl   write 1 into the variable behind kern.hv_support once the traps are registered (default on)
 *
 * Without amdhv_hv nothing here runs. Run-time control (mode/sysctl/TPR shadow)
 * lives in HvRuntimeControl.hpp.
 */
#ifndef AMDHV_FRONTEND_HPP
#define AMDHV_FRONTEND_HPP

class com_amdhv_AMDHV;

namespace amdhv {
namespace hv {

/* Registers when boot-arg amdhv_hv is given; harmless otherwise. */
void start(com_amdhv_AMDHV *service);
/* Refuses teardown while the provider is registered; XNU exposes no dispatch drain barrier. */
bool stop();
/*
 * Brings every live VM's hv_tsc_clock() commpage copy up to date with the host TSC
 * repair. Called on wake, before the vCPUs may run again: the SDK promises a
 * monotonically increasing clock and the TSC restarts near zero at S3 wake.
 */
void foldWakeClockAll();

} // namespace hv
} // namespace amdhv

#endif
