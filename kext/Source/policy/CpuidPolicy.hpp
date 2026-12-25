/*
 * CpuidPolicy.hpp - guest CPUID answer filters the front end applies on re-entry.
 *
 * A CPUID exit goes to the framework client, which writes the answer registers and resumes the
 * vCPU. Before that answer reaches the core, filter the guest-visible feature bits down to the
 * features AMDHV actually implements. Kept free of kernel headers so
 * tests/cpuid_policy_test.cpp can cover it.
 */
#ifndef AMDHV_CPUID_POLICY_HPP
#define AMDHV_CPUID_POLICY_HPP

#include <stdint.h>

#include "../../../include/AMDHVShared.h"

namespace amdhv {
namespace cpuid {

constexpr uint32_t kLeaf7          = 0x00000007u;
constexpr uint32_t kLeafAmdFeature = 0x80000007u;
constexpr uint32_t kLeafAmdSvm     = 0x8000000Au;

/* CPUID.7.0:ECX[3] = PKU, [4] = OSPKE. macOS never enables PKRU in XCR0, so a guest that sees
 * PKU sets CR4.PKE and then fails to save/restore PKRU. */
constexpr uint32_t kLeaf7EcxPku     = 1u << 3;
constexpr uint32_t kLeaf7EcxOspke   = 1u << 4;

/* CPUID.80000007:EDX[27] = TscRateMsr. The guest has no TSC scaling; the bit makes guests
 * (Linux, Windows) program the TSC ratio MSR, which this core does not implement. */
constexpr uint32_t kAmdEdxTscRateMsr = 1u << 27;

/* CPUID.8000000A:EDX lists SVM features. AMDHV only consumes these; advertise exactly the
 * intersection with what the core implements (APM Vol.2 15.34) and hide LBRV, SVML, TSCRATE,
 * AVIC, vVMSAVE/VMLOAD, vGIF and reserved bits from the guest. */
constexpr uint32_t kAmdSvmEdxSupported =
    AMDHV_SVM_FEAT_NP |
    AMDHV_SVM_FEAT_NRIPS |
    AMDHV_SVM_FEAT_VMCB_CLEAN |
    AMDHV_SVM_FEAT_FLUSH_BY_ASID |
    AMDHV_SVM_FEAT_DECODE_ASSISTS |
    AMDHV_SVM_FEAT_PAUSE_FILTER |
    AMDHV_SVM_FEAT_PAUSE_THRESH;

/** Filter the ECX answer of CPUID `leaf`/`sub`. */
static inline uint32_t filterGuestCpuidEcx(uint32_t leaf, uint32_t sub, uint32_t ecx)
{
    if (leaf == kLeaf7 && sub == 0)
        ecx &= ~(kLeaf7EcxPku | kLeaf7EcxOspke);
    return ecx;
}

/** Filter the EDX answer of CPUID `leaf`. */
static inline uint32_t filterGuestCpuidEdx(uint32_t leaf, uint32_t edx)
{
    if (leaf == kLeafAmdFeature)
        edx &= ~kAmdEdxTscRateMsr;
    if (leaf == kLeafAmdSvm)
        edx &= kAmdSvmEdxSupported;
    return edx;
}

} // namespace cpuid
} // namespace amdhv

#endif /* AMDHV_CPUID_POLICY_HPP */
