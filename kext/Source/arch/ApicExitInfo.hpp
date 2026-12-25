/*
 * ApicExitInfo.hpp - build the payload the framework decodes through the hv_vcpu_exit_* helpers.
 *
 * The vCPU read-only page carries one exit-info record. It must be empty unless a real
 * guest-visible APIC event happened: an ordinary LAPIC/IOAPIC register read or write (TPR, SVR,
 * IOREGSEL, a fixed-delivery ICR write, ...) leaves no event behind. In particular, it must not
 * publish code 5 (INJECT_EXCP / #GP) by default. Kept pure so tests/exitinfo_test.cpp can cover
 * every event and the empty default.
 */
#ifndef AMDHV_APIC_EXIT_INFO_HPP
#define AMDHV_APIC_EXIT_INFO_HPP

#include <stdint.h>

#include "../../../include/AMDHVShared.h"
#include "ApicState.hpp"

namespace amdhv {
namespace apic {

/** No event: the framework's exit-info and helper calls answer HV_ERROR. */
inline AMDHVExitInfo emptyExitInfo()
{
    AMDHVExitInfo x = {};
    return x;
}

/** INIT delivered through the ICR: target vCPU bitmap. */
inline AMDHVExitInfo initApExitInfo(uint64_t bitmap)
{
    AMDHVExitInfo x = {};
    x.code = AMDHV_EXITINFO_INIT_AP;
    x.bitmap = bitmap;
    return x;
}

/** SIPI delivered through the ICR: target vCPU bitmap and startup RIP. */
inline AMDHVExitInfo startupApExitInfo(uint64_t bitmap, uint64_t rip)
{
    AMDHVExitInfo x = {};
    x.code = AMDHV_EXITINFO_STARTUP_AP;
    x.bitmap = bitmap;
    x.rip = rip;
    return x;
}

/** EOI write: vector of the interrupt that was retired (low byte). */
inline AMDHVExitInfo ioapicEoiExitInfo(uint32_t vector)
{
    AMDHVExitInfo x = {};
    x.code = AMDHV_EXITINFO_IOAPIC_EOI;
    x.value = vector & 0xFFu;
    return x;
}

/** APIC register read: the value returned to the guest. */
inline AMDHVExitInfo apicAccessReadExitInfo(uint32_t value)
{
    AMDHVExitInfo x = {};
    x.code = AMDHV_EXITINFO_APIC_ACCESS_READ;
    x.value = value;
    return x;
}

/**
 * @brief Illegal APIC access reported as an injected #GP.
 *
 * `valid` is the framework's "exception parameters valid" flag; `restart` lives in the low byte
 * of the startup-RIP slot. `err` is the exception error code (0 for an APIC #GP).
 */
inline AMDHVExitInfo injectExcpExitInfo(uint32_t vector, uint32_t err, bool restart)
{
    AMDHVExitInfo x = {};
    x.code = AMDHV_EXITINFO_INJECT_EXCP;
    x.value = vector & 0xFFu;
    x.valid = 1;
    x.err = err;
    x.rip = restart ? 1u : 0u;
    return x;
}

/**
 * @brief Exit info produced by a LAPIC MMIO write.
 *
 * Only INIT/SIPI ICR writes, EOI writes and a write the register model refused (illegal/
 * read-only offset -> #GP) produce an event. An ordinary writable register write leaves the
 * payload empty.
 */
inline AMDHVExitInfo lapicWriteExitInfo(uint32_t offset, bool applied, const IcrDelivery &icr,
                                        uint32_t eoiVector)
{
    if (offset == 0x300 && icr.isInitSipi && icr.valid)
        return icr.isSipi ? startupApExitInfo(icr.bitmap, icr.rip)
                          : initApExitInfo(icr.bitmap);
    if (offset == 0x0B0)
        return ioapicEoiExitInfo(eoiVector);
    if (!applied)
        return injectExcpExitInfo(13, 0, false);   /* #GP */
    return emptyExitInfo();
}

/** Exit info produced by an I/O APIC MMIO write: only a write to the EOI register window. */
inline AMDHVExitInfo ioapicWriteExitInfo(uint32_t offset, uint32_t ioregsel, uint32_t value)
{
    if (offset == 0x10 && ioregsel == 0x10)
        return ioapicEoiExitInfo(value);
    return emptyExitInfo();
}

/** Exit info produced by an I/O APIC MMIO read: only the IOWIN data register. */
inline AMDHVExitInfo ioapicReadExitInfo(uint32_t offset, uint32_t value)
{
    if (offset == 0x10)
        return apicAccessReadExitInfo(value);
    return emptyExitInfo();
}

} // namespace apic
} // namespace amdhv

#endif /* AMDHV_APIC_EXIT_INFO_HPP */
