/*
 * RunFieldLayout.hpp - the fixed mapping from AMDHV_RUN_FIELDS_LIST order to the
 * front end's shared-page cache slots, and the resulting valid-bit masks after
 * a run. Kept separate from Frontend.cpp so a host test can cross-check it
 * against HvSlots.hpp and AMDHVShared.h.
 */
#ifndef AMDHV_RUN_FIELD_LAYOUT_HPP
#define AMDHV_RUN_FIELD_LAYOUT_HPP

#include <stdint.h>

#include "../../../include/AMDHVShared.h"

namespace amdhv {
namespace hv {

/* Per-field destination slot; 0 for the two fields kept as registers (TPR, CR2). */
static constexpr uint8_t kRunFieldSlot[AMDHV_RUN_NFIELDS] = {
    83, 90, 88, 84, 85, 86, 87, 81, 91, 54, 8, 0, 11, 63, 13, 7, 74, 0, 2,
    15, 16, 17, 18, 19, 20, 21, 22,
    36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53,
    64, 65, 66, 67, 68, 69, 70, 71, 72, 73
};

/* Valid bits set in the two cache-valid words after a run: every mapped run field
 * plus GUEST_RSP/GUEST_RIP/GUEST_RFLAGS (slots 75..77). */
static constexpr uint64_t kRunOutputValid0 = 0x807ffff0007fa984ull;
static constexpr uint64_t kRunOutputValid1 = 0x000000000dfa3fffull;

static_assert(sizeof(kRunFieldSlot) / sizeof(kRunFieldSlot[0]) == AMDHV_RUN_NFIELDS,
              "run field slot table covers the run field list");

} // namespace hv
} // namespace amdhv

#endif /* AMDHV_RUN_FIELD_LAYOUT_HPP */
