/*
 * fpu_state_test.cpp - host tests for kext/Source/policy/FpuState.hpp, including the real XSAVE/XRSTOR wrappers
 * (they work in user mode; only XSETBV needs the kernel).
 */
#include <cpuid.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../kext/Source/policy/FpuState.hpp"

using namespace amdhv::fpu;

namespace {

int fails = 0;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);           \
            fails++;                                                      \
        }                                                                 \
    } while (0)

void testXcr0()
{
    const uint64_t avx2cpu = XCR0_X87 | XCR0_SSE | XCR0_AVX;          /* what a Zen 3 offers */
    const uint64_t avx512cpu = avx2cpu | XCR0_AVX512 | XCR0_PKRU;
    CHECK(validXcr0(1, avx2cpu));                                       /* x87 only */
    CHECK(validXcr0(3, avx2cpu));                                       /* + SSE */
    CHECK(validXcr0(7, avx2cpu));                                       /* + AVX */
    CHECK(!validXcr0(0, avx2cpu));                                      /* x87 cannot be off */
    CHECK(!validXcr0(2, avx2cpu));                                      /* x87 cannot be off */
    CHECK(!validXcr0(5, avx2cpu));                                      /* AVX without SSE */
    CHECK(!validXcr0(7 | XCR0_OPMASK, avx2cpu));                        /* beyond what the CPU supports */
    CHECK(!validXcr0(1ull << 63, avx2cpu));
    CHECK(validXcr0(7 | XCR0_AVX512, avx512cpu));
    CHECK(!validXcr0(7 | XCR0_OPMASK, avx512cpu));                      /* AVX-512 components come as a set */
    CHECK(!validXcr0(7 | XCR0_OPMASK | XCR0_ZMM_HI256, avx512cpu));
    CHECK(!validXcr0(3 | XCR0_AVX512, avx512cpu));                      /* AVX-512 needs AVX */
    CHECK(validXcr0(7 | XCR0_PKRU, avx512cpu));

    /* guestXcr0Allowed: Zen 2/3 (0x7), Zen 4/5 lazy AVX-512 (supported=0x2e7, host=0x7 -> 0xe7),
     * Zen 4/5 promoted AVX-512 (0x2e7, 0xe7 -> 0xe7), PKRU stays blocked unless host enables it,
     * non-AVX host threads do not unlock AVX-512, and result is clamped to hardware `supported`. */
    CHECK(guestXcr0Allowed(avx2cpu, 0x7) == 0x7);
    CHECK(guestXcr0Allowed(avx2cpu, 0xe7) == 0x7);
    CHECK(guestXcr0Allowed(0, 0x7) == 0);
    CHECK(guestXcr0Allowed(avx512cpu, 0x7) == 0xe7);
    CHECK(guestXcr0Allowed(avx512cpu, 0xe7) == 0xe7);
    CHECK((guestXcr0Allowed(avx512cpu, 0x7) & XCR0_PKRU) == 0);
    CHECK((guestXcr0Allowed(avx512cpu, 0xe7) & XCR0_PKRU) == 0);
    CHECK(guestXcr0Allowed(avx512cpu, 0x3) == 0x3);
    CHECK(guestXcr0Allowed(avx2cpu | XCR0_OPMASK, 0x7) == 0x7);         /* partial AVX-512 support ignored */
    CHECK(guestXcr0Allowed(avx512cpu, 0x2e7) == 0x2e7);

    /* xsaveSizeForMask: Zen 3 with PKU keeps 832 B, Zen 4/5 lazy AVX-512 gets 2432 B (excluding PKRU),
     * and future CPUs with huge unallowed components stay within 2432 B. */
    auto zen5Leaves = [](uint32_t bit, uint32_t &sz, uint32_t &off) {
        switch (bit) {
        case 2:  sz = 256;  off = 576;  return true;                    /* AVX */
        case 5:  sz = 64;   off = 832;  return true;                    /* opmask */
        case 6:  sz = 512;  off = 896;  return true;                    /* ZMM_Hi256 */
        case 7:  sz = 1024; off = 1408; return true;                    /* Hi16_ZMM */
        case 9:  sz = 8;    off = 2432; return true;                    /* PKRU */
        case 18: sz = 8192; off = 2688; return true;                    /* hypothetical huge future feature */
        default: return false;
        }
    };
    CHECK(xsaveSizeForMask(832, guestXcr0Allowed(avx2cpu | XCR0_PKRU, 0x7), zen5Leaves) == 832);
    CHECK(xsaveSizeForMask(832, guestXcr0Allowed(avx512cpu, 0x7), zen5Leaves) == 2432);
    CHECK(xsaveSizeForMask(832, guestXcr0Allowed(avx512cpu | (1ull << 18), 0x7), zen5Leaves) == 2432);
    CHECK(xsaveSizeForMask(832, 0x2e7, zen5Leaves) == 2440);
    CHECK(xsaveSizeForMask(0, 0x3, zen5Leaves) == kHeaderEnd);
    /* Supervisor / unsupported (queryLeaf -> false) and zero-size leaves are skipped cleanly. */
    auto edgeLeaves = [](uint32_t bit, uint32_t &sz, uint32_t &off) {
        if (bit == 2) { sz = 0; off = 576; return true; }               /* zero-size component */
        if (bit == 5) { sz = 64; off = 832; return false; }             /* IA32_XSS / non-XCR0 leaf */
        if (bit == 6) { sz = 16; off = UINT32_MAX - 8; return true; }   /* offset + size overflows uint32_t */
        return false;
    };
    CHECK(xsaveSizeForMask(576, XCR0_X87 | XCR0_SSE | XCR0_AVX | XCR0_OPMASK, edgeLeaves) == kHeaderEnd);
    CHECK(xsaveSizeForMask(576, XCR0_X87 | XCR0_SSE | XCR0_ZMM_HI256, edgeLeaves) == UINT32_MAX);
}

void testLegacyEqual()
{
    alignas(64) uint8_t a[512], b[512];
    memset(a, 0x5A, sizeof(a));
    memcpy(b, a, sizeof(a));
    CHECK(legacyEqual(a, b));
    b[28] ^= 0xFF;                                  /* MXCSR_MASK is a read-only report: not compared */
    CHECK(legacyEqual(a, b));
    b[28] = a[28];
    b[24] ^= 1;                                     /* MXCSR */
    CHECK(!legacyEqual(a, b));
    b[24] = a[24];
    b[160] ^= 1;                                    /* XMM0 */
    CHECK(!legacyEqual(a, b));
    b[160] = a[160];
    b[0] ^= 1;                                      /* x87 FCW */
    CHECK(!legacyEqual(a, b));
    b[0] = a[0];
    b[511] ^= 1;                                    /* XMM15 */
    CHECK(!legacyEqual(a, b));
}

void testArea()
{
    alignas(64) uint8_t a[2688];
    initArea(a, sizeof(a));
    uint32_t mxcsr;
    memcpy(&mxcsr, a + 24, 4);
    CHECK(mxcsr == 0x1F80);
    CHECK(validArea(a, sizeof(a), 7));
    CHECK(!validArea(a, 500, 7));                                       /* too small to have a header */

    uint64_t bv = 7;
    memcpy(a + 512, &bv, 8);
    CHECK(validArea(a, sizeof(a), 7));
    CHECK(!validArea(a, sizeof(a), 3));                                 /* sets AVX, XCR0 has none */
    bv = 7; memcpy(a + 512, &bv, 8);
    uint64_t comp = 1ull << 63;                                         /* compacted format */
    memcpy(a + 520, &comp, 8);
    CHECK(!validArea(a, sizeof(a), 7));
    comp = 0; memcpy(a + 520, &comp, 8);
    a[540] = 1;                                                         /* reserved header byte */
    CHECK(!validArea(a, sizeof(a), 7));
    a[540] = 0;
    mxcsr = 0x1F80 | (1u << 20);                                        /* reserved MXCSR bit */
    memcpy(a + 24, &mxcsr, 4);
    CHECK(!validArea(a, sizeof(a), 7));
    mxcsr = 0x1F80 | (1u << 6);                                         /* DAZ bit set */
    memcpy(a + 24, &mxcsr, 4);
    CHECK(!validArea(a, sizeof(a), 7, 0xFFBFu));                       /* mask disallows DAZ */
    CHECK(validArea(a, sizeof(a), 7, 0xFFFFu));                        /* but allowed when mask supports it */
    mxcsr = 0x1F80;
    memcpy(a + 24, &mxcsr, 4);
    CHECK(validArea(a, sizeof(a), 7, 0));                              /* zero mask => default 0xFFBF */

    /* AVX-512 XSTATE_BV validation, clearXstateBv, trimXstateBv, and all-zero header validity. */
    initArea(a, sizeof(a));
    bv = 0xe7;
    memcpy(a + kXstateBvOffset, &bv, 8);
    CHECK(validArea(a, sizeof(a), 0xe7));
    CHECK(!validArea(a, sizeof(a), 7));                                 /* AVX-512 bits rejected under XCR0=0x7 */

    trimXstateBv(a, sizeof(a), 7);
    memcpy(&bv, a + kXstateBvOffset, 8);
    CHECK(bv == 7);
    CHECK(validArea(a, sizeof(a), 7));

    trimXstateBv(a, sizeof(a), 1);                                      /* x87|SSE stay allowed on XCR0=1 */
    memcpy(&bv, a + kXstateBvOffset, 8);
    CHECK(bv == 3);

    bv = 0xe7;
    memcpy(a + kXstateBvOffset, &bv, 8);
    trimXstateBv(a, 519, 7);                                            /* too small: must not touch memory */
    memcpy(&bv, a + kXstateBvOffset, 8);
    CHECK(bv == 0xe7);
    trimXstateBv(nullptr, sizeof(a), 7);

    clearXstateBv(nullptr);
    clearXstateBv(a);
    memcpy(&bv, a + kXstateBvOffset, 8);
    CHECK(bv == 0);

    alignas(64) uint8_t zeroHdr[kHeaderEnd] = {};
    CHECK(validArea(zeroHdr, sizeof(zeroHdr), 0xe7));
    CHECK(validArea(zeroHdr, sizeof(zeroHdr), 7));
}

/* Real instructions: save the registers, wreck them, restore, compare. */
void testFxSaveInit()
{
    alignas(64) uint8_t a[512];
    memset(a, 0xAA, sizeof(a));
    initFxSaveArea(a, sizeof(a));
    uint16_t fcw = 0;
    uint32_t mxcsr = 0;
    memcpy(&fcw, a, sizeof(fcw));
    memcpy(&mxcsr, a + kMxcsrOffset, sizeof(mxcsr));
    CHECK(fcw == 0x037F);
    CHECK(mxcsr == kMxcsrDefault);
    uint8_t zeros[512] = {};
    CHECK(memcmp(a + 2, zeros, 22) == 0);                              /* FCW..MXCSR gap zeroed */
    CHECK(memcmp(a + 32, zeros, sizeof(a) - 32) == 0);
}

void testFxSaveRoundTrip()
{
    alignas(16) uint8_t host[512] = {};
    alignas(16) uint8_t init[512] = {};
    alignas(16) uint8_t out[512]  = {};
    fxsave(host);
    initFxSaveArea(init, sizeof(init));
    fxrstor(init);                                              /* load initialized legacy image */
    fxsave(out);
    CHECK(legacyEqual(init, out));
    uint16_t fcw = 0;
    uint32_t mxcsr = 0;
    memcpy(&fcw, out, sizeof(fcw));
    memcpy(&mxcsr, out + kMxcsrOffset, sizeof(mxcsr));
    CHECK(fcw == 0x037F);
    CHECK(mxcsr == kMxcsrDefault);
    fxrstor(host);                                              /* restore host FPU state */
}

void testRoundTrip()
{
    uint32_t eax, ebx, ecx, edx;
    CHECK(__get_cpuid_count(0xD, 0, &eax, &ebx, &ecx, &edx));
    size_t size = ebx;                                                  /* for the currently enabled XCR0 */
    CHECK(size >= 576);
    uint64_t xcr0 = xgetbv0();
    CHECK(validXcr0(xcr0, ((uint64_t)edx << 32) | eax));
    printf("  (host XCR0 = 0x%llx, XSAVE area %zu bytes)\n", (unsigned long long)xcr0, size);

    uint8_t *area = (uint8_t *)aligned_alloc(64, (size + 63) & ~(size_t)63);
    uint8_t *again = (uint8_t *)aligned_alloc(64, (size + 63) & ~(size_t)63);
    memset(area, 0, size);
    memset(again, 0, size);

    alignas(32) uint8_t pat[32], got[32], ypat[32], ygot[32];
    for (int i = 0; i < 32; i++) { pat[i] = (uint8_t)(0xA0 + i); ypat[i] = (uint8_t)(0x30 + 3 * i); }
    uint32_t mx = 0x1FA0;

    __asm__ volatile("movdqu %0, %%xmm3" : : "m"(*(uint8_t(*)[16])pat) : "xmm3");
    __asm__ volatile("ldmxcsr %0" : : "m"(mx));
    bool avx = (xcr0 & XCR0_AVX) != 0;
    if (avx)
        __asm__ volatile("vmovdqu %0, %%ymm5" : : "m"(*(uint8_t(*)[32])ypat) : "xmm5");

    xsave(area, xcr0);
    CHECK(validArea(area, size, xcr0));                                 /* what hardware writes must pass our validation */

    /* Wreck the state. */
    __asm__ volatile("pxor %%xmm3, %%xmm3" : : : "xmm3");
    if (avx)
        __asm__ volatile("vpxor %%ymm5, %%ymm5, %%ymm5" : : : "xmm5");
    uint32_t wreck = 0x1F80;
    __asm__ volatile("ldmxcsr %0" : : "m"(wreck));

    xrstor(area, xcr0);
    __asm__ volatile("movdqu %%xmm3, %0" : "=m"(*(uint8_t(*)[16])got));
    if (avx)
        __asm__ volatile("vmovdqu %%ymm5, %0" : "=m"(*(uint8_t(*)[32])ygot));
    uint32_t mxback;
    __asm__ volatile("stmxcsr %0" : "=m"(mxback));

    CHECK(memcmp(got, pat, 16) == 0);
    if (avx)
        CHECK(memcmp(ygot, ypat, 32) == 0);
    CHECK(mxback == mx);

    /* A second save shows the same XMM3 and MXCSR. (Not the whole legacy region: this test is compiled with SSE,
     * so the compiler may use other XMM registers in between. The kext is built with -mkernel and does not.) */
    xsave(again, xcr0);
    CHECK(memcmp(area + 160 + 16 * 3, again + 160 + 16 * 3, 16) == 0);
    CHECK(memcmp(area + 24, again + 24, 4) == 0);

    /* clearXstateBv prevents stale high XSTATE_BV bits from surviving XSAVE on a narrower XCR0. */
    const uint64_t staleBv = xcr0 | XCR0_AVX512 | XCR0_PKRU;
    memcpy(again + kXstateBvOffset, &staleBv, sizeof(staleBv));
    clearXstateBv(again);
    xsave(again, xcr0);
    CHECK(validArea(again, size, xcr0));

    /* A 576-byte init-state header resets a selected upper component (AVX) without disturbing XMM.
     * Note: XRSTOR loads MXCSR whenever RFBM[1] (SSE) or RFBM[2] (AVX) is set, so kZeroXsave sets
     * MXCSR to kMxcsrDefault (0x1F80). */
    if (avx) {
        alignas(64) uint8_t zeroHdr[kHeaderEnd];
        initArea(zeroHdr, sizeof(zeroHdr));
        __asm__ volatile("movdqu %0, %%xmm3" : : "m"(*(uint8_t(*)[16])pat) : "xmm3");
        __asm__ volatile("ldmxcsr %0" : : "m"(mx));
        __asm__ volatile("vmovdqu %0, %%ymm5" : : "m"(*(uint8_t(*)[32])ypat) : "xmm5");
        xrstor(zeroHdr, XCR0_AVX);
        __asm__ volatile("movdqu %%xmm3, %0" : "=m"(*(uint8_t(*)[16])got));
        __asm__ volatile("vmovdqu %%ymm5, %0" : "=m"(*(uint8_t(*)[32])ygot));
        __asm__ volatile("stmxcsr %0" : "=m"(mxback));
        uint8_t zero16[16] = {};
        CHECK(memcmp(ygot, ypat, 16) == 0);                             /* lower XMM5 lane untouched */
        CHECK(memcmp(ygot + 16, zero16, 16) == 0);                      /* upper YMM5 lane cleared */
        CHECK(memcmp(got, pat, 16) == 0);                               /* XMM3 untouched */
        CHECK(mxback == kMxcsrDefault);                                 /* MXCSR loaded from header */
    }

    /* The init-state area is accepted by XRSTOR with the host's XCR0 and resets the registers. */
    initArea(area, size);
    CHECK(validArea(area, size, xcr0));
    xrstor(area, xcr0);
    __asm__ volatile("movdqu %%xmm3, %0" : "=m"(*(uint8_t(*)[16])got));
    uint8_t zero[16] = {};
    CHECK(memcmp(got, zero, 16) == 0);
    __asm__ volatile("stmxcsr %0" : "=m"(mxback));
    CHECK(mxback == 0x1F80);

    free(area);
    free(again);
}

void testInitAreaBounds()
{
    /* initArea must stay inside the caller's buffer for every size, including
     * sizes too small to hold the MXCSR word at offset 24 (ASan watches the
     * heap allocations; the old code wrote the MXCSR unconditionally). */
    uint8_t *tiny = (uint8_t *)malloc(16);
    CHECK(tiny != nullptr);
    memset(tiny, 0xAB, 16);
    initArea(tiny, 16);
    for (int i = 0; i < 16; i++)
        CHECK(tiny[i] == 0);
    free(tiny);

    uint8_t *one = (uint8_t *)malloc(1);
    CHECK(one != nullptr);
    *one = 0xAB;
    initArea(one, 0);
    CHECK(*one == 0xAB);                              /* size 0 writes nothing */
    initArea(one, 1);
    CHECK(*one == 0);                                 /* in-bounds part is zeroed */
    free(one);
}

} // namespace

int main()
{
    testXcr0();
    testLegacyEqual();
    testArea();
    testInitAreaBounds();
    testFxSaveInit();
    testFxSaveRoundTrip();
    testRoundTrip();
    if (fails) {
        printf("fpu_state_test: %d FAILED\n", fails);
        return 1;
    }
    printf("fpu_state_test: OK\n");
    return 0;
}
