/*
 * exitinfo_test.cpp - host tests for the exit-info payload the framework reads
 * from the vCPU's read-only page (see docs/CAPABILITIES.md).
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "../include/AMDHVShared.h"
#include "../kext/Source/arch/ApicExitInfo.hpp"

namespace {

int fails;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            printf("FAIL line %d: %s\n", __LINE__, #c);                   \
            fails++;                                                      \
        }                                                                 \
    } while (0)

static uint32_t rd32(const uint8_t *p, unsigned off) { uint32_t v; memcpy(&v, p + off, 4); return v; }
static uint64_t rd64(const uint8_t *p, unsigned off) { uint64_t v; memcpy(&v, p + off, 8); return v; }

void testEncode()
{
    AMDHVExitInfo x = {};
    x.code = 3;                    /* STARTUP_AP */
    x.bitmap = 0b1010;             /* vCPUs 1 and 3 */
    x.rip = 0x1200;
    uint8_t ro[0x100] = {};
    amdhv_exitinfo_encode(ro, &x);
    CHECK(rd32(ro, 0x20) == 3);
    CHECK(rd64(ro, 0x48) == 0b1010);
    CHECK(rd32(ro, 0x4c) == 0);    /* unused: bitmap occupies 0x48..0x4f */
    CHECK(rd64(ro, 0x50) == 0x1200);

    /* The framework's INIT/SIPI helpers read the bitmap from +0x48 and SIPI RIP +0x50. */
    memset(ro, 0xAA, sizeof(ro));
    x = {};
    x.code = 2;                    /* INIT_AP */
    x.bitmap = (1ull << 1) | (1ull << 40);
    amdhv_exitinfo_encode(ro, &x);
    CHECK(rd32(ro, 0x20) == 2);
    CHECK(rd64(ro, 0x48) == ((1ull << 1) | (1ull << 40)));
    CHECK(rd64(ro, 0x50) == 0);
}

void testInjectExcp()
{
    AMDHVExitInfo x = {};
    x.code = 5;                    /* INJECT_EXCP */
    x.value = 13;                  /* #GP */
    x.valid = 1;
    x.err = 0;
    uint8_t ro[0x100] = {};
    amdhv_exitinfo_encode(ro, &x);
    CHECK(rd32(ro, 0x20) == 5);
    CHECK(ro[0x48] == 13);
    CHECK(ro[0x49] == 1);
    CHECK(rd32(ro, 0x4c) == 0);
    CHECK(rd64(ro, 0x50) == 0);    /* restart = 0 */
}

void testClear()
{
    uint8_t ro[0x100];
    memset(ro, 0xAA, sizeof(ro));
    AMDHVExitInfo x = {};
    amdhv_exitinfo_encode(ro, &x);
    CHECK(rd32(ro, 0x20) == 0);
    CHECK(rd64(ro, 0x48) == 0);
    CHECK(rd32(ro, 0x4c) == 0);
    CHECK(rd64(ro, 0x50) == 0);
}

void testOrdinaryApicWritesPublishNothing()
{
    using namespace amdhv::apic;
    const IcrDelivery none = { false, false, false, 0, 0 };

    /* A normal TPR write is served and must not look like an injected #GP. */
    AMDHVExitInfo x = lapicWriteExitInfo(0x080, true, none, 0);
    CHECK(x.code == 0);
    CHECK(x.valid == 0);

    /* A fixed-delivery ICR write is an ordinary IPI, not INIT/SIPI. */
    x = lapicWriteExitInfo(0x300, true, none, 0);
    CHECK(x.code == 0);
    CHECK(x.valid == 0);

    /* I/O APIC selector and data writes are ordinary unless the EOI selector is active. */
    CHECK(ioapicWriteExitInfo(0x00, 0x10, 0x30).code == 0);
    CHECK(ioapicWriteExitInfo(0x10, 0x11, 0x30).code == 0);
    CHECK(ioapicReadExitInfo(0x00, 0x10).code == 0);

    /* Empty selection encodes as a cleared record, so all exit helpers answer HV_ERROR. */
    uint8_t ro[0x100];
    memset(ro, 0xAA, sizeof(ro));
    x = emptyExitInfo();
    amdhv_exitinfo_encode(ro, &x);
    CHECK(rd32(ro, 0x20) == 0);
    CHECK(rd64(ro, 0x48) == 0);
    CHECK(rd32(ro, 0x4c) == 0);
    CHECK(rd64(ro, 0x50) == 0);
}

void testApicEvents()
{
    using namespace amdhv::apic;
    const IcrDelivery none = { false, false, false, 0, 0 };

    /* INIT through the ICR: target bitmap only. */
    IcrDelivery init = decodeIcrDelivery((5u << 8), (1u << 24), 0);
    AMDHVExitInfo x = lapicWriteExitInfo(0x300, true, init, 0);
    CHECK(x.code == AMDHV_EXITINFO_INIT_AP);
    CHECK(x.bitmap == (1ull << 1));
    CHECK(x.value == 0);
    CHECK(x.valid == 0);

    /* SIPI carries the startup RIP and the destination bitmap. */
    IcrDelivery sipi = decodeIcrDelivery((6u << 8) | 0x08u, (2u << 24), 0);
    x = lapicWriteExitInfo(0x300, true, sipi, 0);
    CHECK(x.code == AMDHV_EXITINFO_STARTUP_AP);
    CHECK(x.bitmap == (1ull << 2));
    CHECK(x.rip == 0x8000);
    CHECK(x.valid == 0);

    /* EOI from the LAPIC and from the I/O APIC both carry the retired vector. */
    x = lapicWriteExitInfo(0x0B0, true, none, 0x30);
    CHECK(x.code == AMDHV_EXITINFO_IOAPIC_EOI);
    CHECK(x.value == 0x30);
    x = ioapicWriteExitInfo(0x10, 0x10, 0x30);
    CHECK(x.code == AMDHV_EXITINFO_IOAPIC_EOI);
    CHECK(x.value == 0x30);

    /* APIC reads carry the value the guest receives. */
    x = apicAccessReadExitInfo(0x10100);
    CHECK(x.code == AMDHV_EXITINFO_APIC_ACCESS_READ);
    CHECK(x.value == 0x10100);
    x = ioapicReadExitInfo(0x10, 0x10100);
    CHECK(x.code == AMDHV_EXITINFO_APIC_ACCESS_READ);
    CHECK(x.value == 0x10100);

    uint8_t ro[0x100] = {};
    amdhv_exitinfo_encode(ro, &x);
    CHECK(rd32(ro, 0x20) == AMDHV_EXITINFO_APIC_ACCESS_READ);
    CHECK(rd32(ro, 0x48) == 0x10100);          /* 32-bit value; byte 0x49 is its second byte */
    CHECK(ro[0x49] == 0x01);

    /* INIT/SIPI publish their target bitmap at +0x48; SIPI also publishes RIP at +0x50. */
    x = lapicWriteExitInfo(0x300, true, init, 0);
    amdhv_exitinfo_encode(ro, &x);
    CHECK(rd32(ro, 0x20) == AMDHV_EXITINFO_INIT_AP);
    CHECK(rd64(ro, 0x48) == (1ull << 1));
    CHECK(rd64(ro, 0x50) == 0);
    x = lapicWriteExitInfo(0x300, true, sipi, 0);
    amdhv_exitinfo_encode(ro, &x);
    CHECK(rd32(ro, 0x20) == AMDHV_EXITINFO_STARTUP_AP);
    CHECK(rd64(ro, 0x48) == (1ull << 2));
    CHECK(rd64(ro, 0x50) == 0x8000);
}

void testIllegalApicAccess()
{
    using namespace amdhv::apic;
    const IcrDelivery none = { false, false, false, 0, 0 };

    /* A write the LAPIC model refuses (read-only/unknown offset) is the #GP event. */
    AMDHVExitInfo x = lapicWriteExitInfo(0x210, false, none, 0);
    CHECK(x.code == AMDHV_EXITINFO_INJECT_EXCP);
    CHECK(x.value == 13);
    CHECK(x.valid == 1);
    CHECK(x.err == 0);
    CHECK(x.rip == 0);

    x = injectExcpExitInfo(13, 0x1234, true);
    CHECK(x.code == AMDHV_EXITINFO_INJECT_EXCP);
    CHECK(x.value == 13);
    CHECK(x.valid == 1);
    CHECK(x.err == 0x1234);
    CHECK(x.rip == 1);

    uint8_t ro[0x100] = {};
    amdhv_exitinfo_encode(ro, &x);
    CHECK(rd32(ro, 0x20) == AMDHV_EXITINFO_INJECT_EXCP);
    CHECK(ro[0x48] == 13);
    CHECK(ro[0x49] == 1);
    CHECK(rd32(ro, 0x4c) == 0x1234);
    CHECK(rd64(ro, 0x50) == 1);
}

} // namespace

int main()
{
    testEncode();
    testInjectExcp();
    testClear();
    testOrdinaryApicWritesPublishNothing();
    testApicEvents();
    testIllegalApicAccess();
    if (fails) {
        printf("exitinfo_test: %d failure(s)\n", fails);
        return 1;
    }
    printf("exitinfo_test: OK\n");
    return 0;
}
