/*
 * RipAdvance.hpp - stepping guest RIP over an instruction the core emulated.
 *
 * The run loop advances RIP by hardware-reported lengths: VMCB insnLen (decode
 * assists), the APIC-MMIO decoder's length, and the client-supplied VM-entry
 * instruction length. All three are guest/client controlled, so the advance
 * goes through one place that (a) clamps the length to the architecture
 * maximum instruction length of 15 bytes and (b) saturates instead of
 * wrapping when RIP is near the top of the address space. A wrapped or
 * overlong RIP loaded by the next VMRUN is a guest-visible fault at best; the
 * clamp keeps decode-assist garbage from becoming kernel-controlled state.
 *
 * Kept free of kernel headers so the arithmetic is testable on any host
 * (tests/rip_advance_test.cpp).
 */
#ifndef AMDHV_RIP_ADVANCE_HPP
#define AMDHV_RIP_ADVANCE_HPP

#include <stdint.h>

namespace amdhv {
namespace rip {

constexpr uint64_t kMaxInsnLen = 15;   /* x86 maximum instruction length */

/* `rip` advanced by `len` bytes: length clamped to 15, addition saturating. */
inline uint64_t advanceRip(uint64_t rip, uint64_t len)
{
    const uint64_t clamped = len > kMaxInsnLen ? kMaxInsnLen : len;
    const uint64_t next    = rip + clamped;
    return next < rip ? ~0ull : next;
}

} // namespace rip
} // namespace amdhv

#endif /* AMDHV_RIP_ADVANCE_HPP */
