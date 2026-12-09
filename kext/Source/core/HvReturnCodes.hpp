/*
 * HvReturnCodes.hpp - Hypervisor.framework return codes and entitlement names.
 *
 * The trap handlers in Frontend.cpp answer with hv_return_t values (hv_error.h);
 * the constants live here so every handler reports the same codes. Split out of
 * FrontendInternal.hpp by use case: codes/entitlements vs shared-page layout vs
 * the VM object model.
 */
#ifndef AMDHV_HV_RETURN_CODES_HPP
#define AMDHV_HV_RETURN_CODES_HPP

#include <mach/kern_return.h>
#include <stdint.h>

namespace amdhv {
namespace hv {
namespace detail {

/* ---- Framework return codes (hv_return_t values expected by Hypervisor.framework) ---- */
constexpr kern_return_t kHvOk          = 0;
constexpr kern_return_t kHvError       = (kern_return_t)0xfae94001;
constexpr kern_return_t kHvBusy        = (kern_return_t)0xfae94002;
constexpr kern_return_t kHvBadArg      = (kern_return_t)0xfae94003;
constexpr kern_return_t kHvNoRes       = (kern_return_t)0xfae94005;
constexpr kern_return_t kHvNoDev       = (kern_return_t)0xfae94006;
constexpr kern_return_t kHvDenied      = (kern_return_t)0xfae94007;
constexpr kern_return_t kHvFault       = (kern_return_t)0xfae94008;
constexpr kern_return_t kHvUnsupported = (kern_return_t)0xfae9400f;

/* Entitlement AppleHV requires before hv_vm_create(); the legacy name is accepted too. */
constexpr const char *kHypervisorEntitlement       = "com.apple.security.hypervisor";
constexpr const char *kLegacyHypervisorEntitlement = "com.apple.vm.hypervisor";

} // namespace detail
} // namespace hv
} // namespace amdhv

#endif /* AMDHV_HV_RETURN_CODES_HPP */
