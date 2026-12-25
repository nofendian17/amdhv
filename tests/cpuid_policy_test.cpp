/* cpuid_policy_test.cpp - host tests for kext/Source/policy/CpuidPolicy.hpp. */
#include <stdio.h>

#include "../include/AMDHVShared.h"
#include "../kext/Source/policy/CpuidPolicy.hpp"

using namespace amdhv::cpuid;

namespace {

int fails;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            printf("FAIL line %d: %s\n", __LINE__, #c);                   \
            fails++;                                                      \
        }                                                                 \
    } while (0)

void testLeaf7Ecx()
{
    const uint32_t bits = 0xFFFFFFFFu;
    const uint32_t out = filterGuestCpuidEcx(kLeaf7, 0, bits);
    CHECK((out & kLeaf7EcxPku) == 0);
    CHECK((out & kLeaf7EcxOspke) == 0);
    CHECK((out & (1u << 2)) != 0);                 /* UMIP and every other bit are kept */
    CHECK(out == (bits & ~(kLeaf7EcxPku | kLeaf7EcxOspke)));

    /* Other leaf 7 subleaves and other leaves are untouched. */
    CHECK(filterGuestCpuidEcx(kLeaf7, 1, bits) == bits);
    CHECK(filterGuestCpuidEcx(1, 0, bits) == bits);
    CHECK(filterGuestCpuidEcx(kLeafAmdFeature, 0, bits) == bits);
    CHECK(filterGuestCpuidEcx(0x80000008u, 0, bits) == bits);
}

void testAmdFeatureEdx()
{
    const uint32_t bits = 0xFFFFFFFFu;
    const uint32_t out = filterGuestCpuidEdx(kLeafAmdFeature, bits);
    CHECK((out & kAmdEdxTscRateMsr) == 0);
    CHECK(out == (bits & ~kAmdEdxTscRateMsr));
    CHECK((out & (1u << 26)) != 0);
    CHECK((out & (1u << 28)) != 0);

    CHECK(filterGuestCpuidEdx(1, bits) == bits);
    CHECK(filterGuestCpuidEdx(kLeaf7, bits) == bits);
    CHECK(filterGuestCpuidEdx(0x80000008u, bits) == bits);
}

void testSvmWhitelist()
{
    /* Fn8000_000A EDX is masked to what AMDHV implements, including on a host that
     * reports unsupported features such as AVIC, LBRV, SVML, TscRateMsr or VGIF. */
    CHECK(kAmdSvmEdxSupported ==
          (AMDHV_SVM_FEAT_NP | AMDHV_SVM_FEAT_NRIPS | AMDHV_SVM_FEAT_VMCB_CLEAN |
           AMDHV_SVM_FEAT_FLUSH_BY_ASID | AMDHV_SVM_FEAT_DECODE_ASSISTS |
           AMDHV_SVM_FEAT_PAUSE_FILTER | AMDHV_SVM_FEAT_PAUSE_THRESH));

    const uint32_t bits = 0xFFFFFFFFu;
    const uint32_t out = filterGuestCpuidEdx(kLeafAmdSvm, bits);
    CHECK(out == kAmdSvmEdxSupported);
    CHECK((out & AMDHV_SVM_FEAT_NP) != 0);
    CHECK((out & AMDHV_SVM_FEAT_NRIPS) != 0);
    CHECK((out & AMDHV_SVM_FEAT_VMCB_CLEAN) != 0);
    CHECK((out & AMDHV_SVM_FEAT_FLUSH_BY_ASID) != 0);
    CHECK((out & AMDHV_SVM_FEAT_DECODE_ASSISTS) != 0);
    CHECK((out & AMDHV_SVM_FEAT_PAUSE_FILTER) != 0);
    CHECK((out & AMDHV_SVM_FEAT_PAUSE_THRESH) != 0);

    CHECK((out & AMDHV_SVM_FEAT_LBRV) == 0);
    CHECK((out & AMDHV_SVM_FEAT_SVML) == 0);
    CHECK((out & AMDHV_SVM_FEAT_TSCRATE) == 0);
    CHECK((out & AMDHV_SVM_FEAT_AVIC) == 0);
    CHECK((out & AMDHV_SVM_FEAT_VVMSAVE) == 0);
    CHECK((out & AMDHV_SVM_FEAT_VGIF) == 0);

    /* Unsupported/reserved bits above the whitelist stay clear even if the client wrote them. */
    CHECK((out & (1u << 8)) == 0);
    CHECK((out & (1u << 9)) == 0);
    CHECK((out & (1u << 11)) == 0);
    CHECK((out & (1u << 14)) == 0);
    CHECK((out & (1u << 17)) == 0);
    CHECK((out & (1u << 31)) == 0);

    /* The whitelist is a mask, not a fixed answer: missing host features are not invented. */
    CHECK(filterGuestCpuidEdx(kLeafAmdSvm, AMDHV_SVM_FEAT_NP | AMDHV_SVM_FEAT_AVIC) == AMDHV_SVM_FEAT_NP);
    CHECK(filterGuestCpuidEdx(kLeafAmdSvm, 0) == 0);

    /* Other leaves keep EDX unchanged. */
    CHECK(filterGuestCpuidEdx(0x80000008u, bits) == bits);
}

} // namespace

int main()
{
    testLeaf7Ecx();
    testAmdFeatureEdx();
    testSvmWhitelist();
    if (fails) {
        printf("cpuid_policy_test: %d failure(s)\n", fails);
        return 1;
    }
    printf("cpuid_policy_test: OK\n");
    return 0;
}
