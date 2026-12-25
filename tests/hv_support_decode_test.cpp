/*
 * hv_support_decode_test.cpp - host-side tests for kext/Source/svm/HvSupportDecode.hpp.
 *
 * The address itself is kernel-specific, but the RIP-relative arithmetic and the two
 * accepted encodings are not. A bad decode must return nullptr, never a guessed address.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../kext/Source/svm/HvSupportDecode.hpp"

namespace {

int fails;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            printf("FAIL line %d: %s\n", __LINE__, #c);                \
            fails++;                                                      \
        }                                                                 \
    } while (0)

void testFramePointerBuild()
{
    int target = 7;
    uint8_t code[16] = {0x55, 0x48, 0x89, 0xe5, 0x8b, 0x05, 0, 0, 0, 0, 0x5d, 0xc3, 0, 0, 0, 0};
    int32_t disp = (int32_t)((intptr_t)&target - (intptr_t)(code + 10));
    memcpy(code + 6, &disp, sizeof(disp));
    CHECK(amdhv::hv::decodeSupportPtr(code) == &target);
}

void testNoFramePointerBuild()
{
    int target = 7;
    uint8_t code[16] = {0x8b, 0x05, 0, 0, 0, 0, 0xc3, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    int32_t disp = (int32_t)((intptr_t)&target - (intptr_t)(code + 6));
    memcpy(code + 2, &disp, sizeof(disp));
    CHECK(amdhv::hv::decodeSupportPtr(code) == &target);
}

void testEndbr64Prologues()
{
    alignas(4) int target = 7;

    /* endbr64 followed by the frame-pointer layout. */
    alignas(4) uint8_t framed[20] = {0xf3, 0x0f, 0x1e, 0xfa, 0x55, 0x48, 0x89, 0xe5,
                                     0x8b, 0x05, 0,    0,    0,    0,    0x5d, 0xc3, 0, 0, 0, 0};
    int32_t disp = (int32_t)((intptr_t)&target - (intptr_t)(framed + 14));
    memcpy(framed + 10, &disp, sizeof(disp));
    CHECK(amdhv::hv::decodeSupportPtr(framed) == &target);

    /* endbr64 followed by the no-frame-pointer layout. */
    alignas(4) uint8_t plain[16] = {0xf3, 0x0f, 0x1e, 0xfa, 0x8b, 0x05, 0, 0, 0, 0, 0xc3, 0, 0, 0, 0, 0};
    disp = (int32_t)((intptr_t)&target - (intptr_t)(plain + 10));
    memcpy(plain + 6, &disp, sizeof(disp));
    CHECK(amdhv::hv::decodeSupportPtr(plain) == &target);
}

void testPositiveAndNegativeDisplacements()
{
    alignas(4) uint8_t region[64] = {};

    /* Positive disp32 from a no-frame-pointer accessor. */
    uint8_t *positiveFunction = region + 8;
    positiveFunction[0] = 0x8b;
    positiveFunction[1] = 0x05;
    positiveFunction[6] = 0xc3;
    int32_t positive = (int32_t)((intptr_t)(region + 40) - (intptr_t)(positiveFunction + 6));
    memcpy(positiveFunction + 2, &positive, sizeof(positive));
    CHECK(amdhv::hv::decodeSupportPtr(positiveFunction) == region + 40);

    /* Negative disp32 from a no-frame-pointer accessor. */
    uint8_t *negativeFunction = region + 24;
    negativeFunction[0] = 0x8b;
    negativeFunction[1] = 0x05;
    negativeFunction[6] = 0xc3;
    int32_t negative = (int32_t)((intptr_t)(region + 4) - (intptr_t)(negativeFunction + 6));
    memcpy(negativeFunction + 2, &negative, sizeof(negative));
    CHECK(amdhv::hv::decodeSupportPtr(negativeFunction) == region + 4);

    /* The target is an int and must be naturally aligned. */
    uint8_t *unalignedFunction = region + 8;
    unalignedFunction[0] = 0x8b;
    unalignedFunction[1] = 0x05;
    unalignedFunction[6] = 0xc3;
    int32_t unaligned = (int32_t)((intptr_t)(region + 33) - (intptr_t)(unalignedFunction + 6));
    memcpy(unalignedFunction + 2, &unaligned, sizeof(unaligned));
    CHECK(amdhv::hv::decodeSupportPtr(unalignedFunction) == nullptr);
}

void testKernelAddressRange()
{
    CHECK(amdhv::hv::isXnuKernelOrKextAddress(0xFFFFFF7F80000000ULL));
    CHECK(amdhv::hv::isXnuKernelOrKextAddress(0xFFFFFFFFFFFFEFFFULL));
    CHECK(!amdhv::hv::isXnuKernelOrKextAddress(0xFFFFFF7F7FFFFFFFULL));
    CHECK(!amdhv::hv::isXnuKernelOrKextAddress(0xFFFFFFFFFFFFF000ULL));
    CHECK(!amdhv::hv::isXnuKernelOrKextAddress(0x00007FFFFFFFFFFFULL));
}

void testRejectsUnknownCode()
{
    uint8_t other[16] = {0x55, 0x48, 0x89, 0xe5, 0x8b, 0x0d, 0, 0, 0, 0, 0x5d, 0xc3, 0, 0, 0, 0};
    CHECK(amdhv::hv::decodeSupportPtr(other) == nullptr);   /* mov ecx, not eax */
    other[5] = 0x05;
    other[11] = 0x90;
    CHECK(amdhv::hv::decodeSupportPtr(other) == nullptr);   /* no ret where expected */
    uint8_t plain[16] = {0x8b, 0x05, 0, 0, 0, 0, 0x90, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(amdhv::hv::decodeSupportPtr(plain) == nullptr);
    CHECK(amdhv::hv::decodeSupportPtr(nullptr) == nullptr);
}

} // namespace

int main()
{
    testFramePointerBuild();
    testNoFramePointerBuild();
    testEndbr64Prologues();
    testPositiveAndNegativeDisplacements();
    testKernelAddressRange();
    testRejectsUnknownCode();
    if (fails) {
        printf("hv_support_decode_test: %d failure(s)\n", fails);
        return 1;
    }
    printf("hv_support_decode_test: OK\n");
    return 0;
}
