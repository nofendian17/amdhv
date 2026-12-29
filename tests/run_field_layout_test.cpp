/* run_field_layout_test.cpp - checks the front end's run-field -> shared-page slot table and valid masks
 * against the framework slot table (HvSlots.hpp) and the ABI field list (AMDHVShared.h). */
#include <stdio.h>

#include "HvSlots.hpp"
#include "SharedPageLayout.hpp"
#include "RunFieldLayout.hpp"

using namespace amdhv::hv;
using namespace amdhv::hv::detail;

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main()
{
    const uint32_t fields[AMDHV_RUN_NFIELDS] = {
#define AMDHV_X(enc) enc,
        AMDHV_RUN_FIELDS_LIST(AMDHV_X)
#undef AMDHV_X
    };
    static_assert(kCacheSlots <= 128, "two 64-bit valid words");
    static_assert(75 >= 64 && 75 < kCacheSlots && 76 < kCacheSlots && 77 < kCacheSlots, "special register slots");

    uint64_t mask0 = 0, mask1 = 0;
    for (unsigned i = 0; i < AMDHV_RUN_NFIELDS; i++) {
        const uint32_t enc = fields[i];
        uint8_t want = 0;
        if (enc != 0xF000 && enc != 0xF004 && (enc >> 1) < kFieldSlotCount) {
            const uint8_t s = kFieldSlot[enc >> 1];
            if (s && s < kCacheSlots)
                want = s;
        }
        if (kRunFieldSlot[i] != want) {
            printf("field %#x: table slot %u, expected %u\n", enc, kRunFieldSlot[i], want);
            fails++;
        }
        if (want && want < 64)
            mask0 |= 1ull << want;
        else if (want)
            mask1 |= 1ull << (want - 64);
    }
    /* GUEST_RSP, GUEST_RIP, GUEST_RFLAGS are written as registers and marked valid too. */
    for (unsigned s = 75; s <= 77; s++)
        mask1 |= 1ull << (s - 64);

    CHECK(mask0 == kRunOutputValid0);
    CHECK(mask1 == kRunOutputValid1);
    CHECK(kRunFieldSlot[11] == 0 && kRunFieldSlot[17] == 0);
    /* Every mapped field has a distinct slot; no special register slot is also a field slot. */
    uint64_t all0 = mask0, all1 = mask1;
    unsigned counted = 0;
    for (unsigned i = 0; i < AMDHV_RUN_NFIELDS; i++) {
        const unsigned s = kRunFieldSlot[i];
        if (!s)
            continue;
        counted++;
        const uint64_t bit = s < 64 ? 1ull << s : 1ull << (s - 64);
        CHECK(((s < 64 ? mask0 : mask1) & bit) != 0);
        CHECK(all0 != 0 || all1 != 0);
        if (s < 64)
            all0 &= ~bit;
        else
            all1 &= ~bit;
        for (unsigned j = i + 1; j < AMDHV_RUN_NFIELDS; j++)
            CHECK(kRunFieldSlot[j] != s);
    }
    CHECK(counted == 53);
    CHECK(all0 == 0);
    /* Only slots 75..77 remain in word 1 after clearing all field slots. */
    CHECK(all1 == ((1ull << (75 - 64)) | (1ull << (76 - 64)) | (1ull << (77 - 64))));

    if (fails) { printf("run_field_layout_test: %d FAILED\n", fails); return 1; }
    printf("run_field_layout_test: OK\n");
    return 0;
}
