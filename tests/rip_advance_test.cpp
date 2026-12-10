/* rip_advance_test.cpp - host tests for kext/Source/policy/RipAdvance.hpp.
 *
 * The run loop steps guest RIP by hardware-reported instruction lengths (VMCB
 * insnLen from decode assists, decoder output, and the client-supplied
 * VM-entry instruction length). Those values are guest/clients controlled:
 * a length over the architecture maximum (15) or an addition that wraps must
 * never reach VMRUN as the next guest RIP.
 */
#include <stdint.h>
#include <stdio.h>

#include "../kext/Source/policy/RipAdvance.hpp"

using namespace amdhv::rip;

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main()
{
    CHECK(advanceRip(0x1000, 0) == 0x1000);
    CHECK(advanceRip(0x1000, 1) == 0x1001);
    CHECK(advanceRip(0x1000, 15) == 0x100F);

    /* Overlong lengths clamp to the architectural maximum instruction length. */
    CHECK(advanceRip(0x1000, 16) == 0x100F);
    CHECK(advanceRip(0x1000, 0xFF) == 0x100F);
    CHECK(advanceRip(0x1000, ~0ull) == 0x100F);

    /* The addition saturates instead of wrapping past the end of the address space. */
    CHECK(advanceRip(~0ull, 1) == ~0ull);
    CHECK(advanceRip(~0ull - 3, 15) == ~0ull);
    CHECK(advanceRip(0xFFFFFFFFFFFFFFF0ull, 15) == 0xFFFFFFFFFFFFFFFFull);

    if (fails) { printf("rip_advance_test: %d FAILED\n", fails); return 1; }
    printf("rip_advance_test: OK\n");
    return 0;
}
