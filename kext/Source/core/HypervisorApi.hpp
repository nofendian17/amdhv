/*
 * HypervisorApi.hpp - public Hypervisor.framework values the kext decodes.
 *
 * The kext cannot include the userspace SDK headers, so it repeats only the
 * values it must interpret. Each one is taken from an Apple header/document,
 * not inferred from an Intel-only behaviour.
 *
 * Source: Hypervisor.framework hv_types.h (macOS 15 SDK),
 *   HV_VM_ACCEL_APIC = UINT64_C(1) << 10
 * Public reference: https://developer.apple.com/documentation/hypervisor/hv_vm_accel_apic
 */
#ifndef AMDHV_HYPERVISOR_API_HPP
#define AMDHV_HYPERVISOR_API_HPP

#include <stdint.h>

namespace amdhv {
namespace hv {

/** hv_vm_create() option that asks for the in-kernel APIC variant of a VM. */
constexpr uint64_t kVmAccelApic = UINT64_C(1) << 10;    /* hv_types.h: HV_VM_ACCEL_APIC */

/*
 * hv_vm_create() mitigation bits (hv_types.h). HV_VM_SPECIFY_MITIGATIONS says the
 * HV_VM_MITIGATION_*_ENABLE bits that follow are the mitigations the client wants
 * this VM to run with. AMD SVM has no equivalent of Intel's per-VM speculation
 * mitigations to switch on, so a request to enable one cannot be honoured: it is
 * refused with HV_UNSUPPORTED instead of being silently dropped. Specifying
 * mitigations with every enable bit clear asks for none, which needs nothing and
 * is accepted. Bits outside the SDK set are ignored, not rejected: the header
 * reserves them and there is no evidence AppleHV rejects them, so rejecting could
 * break a client (or a framework shim that adds its own bits) for no contract gain.
 */
constexpr uint64_t kVmSpecifyMitigations = UINT64_C(1) << 0;
constexpr uint64_t kVmMitigationAll = (UINT64_C(1) << 1) | (UINT64_C(1) << 2) | (UINT64_C(1) << 3) |
                                      (UINT64_C(1) << 4) | (UINT64_C(1) << 6);

enum class VmCreateFlagError { None, UnsupportedMitigations, UnsupportedApic };

/** Validate the hv_vm_create() option bits AMDHV must interpret; reserved bits pass through. */
inline VmCreateFlagError vmCreateFlagError(uint64_t flags, bool apicAccelEnabled)
{
    if ((flags & kVmSpecifyMitigations) && (flags & kVmMitigationAll))
        return VmCreateFlagError::UnsupportedMitigations;
    if ((flags & kVmAccelApic) && !apicAccelEnabled)
        return VmCreateFlagError::UnsupportedApic;
    return VmCreateFlagError::None;
}

/*
 * Thread trap 13 (APIC sub-ops) argument encoding. For most sub-ops the framework puts the tag in
 * the low BYTE of word 0 and shifts the state pointer left by 8. Matching the low 16 bits instead
 * mixes the tag with the pointer's low byte: on macOS 15.8.3 get_state arrives as 0x9004 (pointer
 * low byte 0x90, tag 0x04), not 0x0004.
 *
 * Decoded live (2026-12-09): the four words are one little-endian bit stream — byte 0 = sub-op,
 * bytes 1..2 = arg16 (APIC offset for read/write, ctrls for apic_ctrl, flavor for trigger_lvt),
 * bits 40..71 = the 32-bit value (apic_write only, crossing w[0]/w[1]), result pointer at
 * bit 72 (w[1] >> 8) for read/write. Matching a 16-bit tag on read/write conflates arg16's low
 * byte (usually the offset) with the tag and breaks every offset except 0x80.
 */
constexpr unsigned kApicTagMask = 0xFFu;
constexpr unsigned kApicPointerShift = 8;

/** Sub-op tag of an APIC argument word; the pointer lives in the bits above it. */
inline unsigned apicTag(uint64_t word0) { return (unsigned)word0 & kApicTagMask; }

/** State pointer encoded in word 0 of a put/get-state argument. */
inline uint64_t apicPointer(uint64_t word0) { return word0 >> kApicPointerShift; }

} // namespace hv
} // namespace amdhv

#endif /* AMDHV_HYPERVISOR_API_HPP */
