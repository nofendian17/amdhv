/*
 * FpuState.hpp - extended processor state (x87, SSE, AVX, AVX-512) around VMRUN.
 *
 * VMRUN saves and restores none of it. If the kernel does not do it, a guest that executes a single SSE
 * instruction silently corrupts the registers of whatever user process called VmRun. The kext therefore does,
 * with interrupts off right around VMRUN:
 *
 *      clearXstateBv(host) -> XSAVE host state -> XSETBV (guest XCR0) -> XRSTOR guest state -> VMRUN
 *      -> XSAVE guest state -> [XRSTOR(zero, guest & ~host)] -> XSETBV (host XCR0) -> XRSTOR host state
 *
 * The validation and layout helpers are pure and tested on the host (tests/fpu_state_test.cpp); the wrappers
 * around XGETBV/XSETBV/XSAVE/XRSTOR are inline assembly that is only executed in the kext.
 *
 * Layout (Intel SDM Vol. 1, 13.4, standard non-compacted format): legacy region 0..511 (x87 + MXCSR + XMM0-15),
 * XSAVE header 512..575 (XSTATE_BV at 512, XCOMP_BV at 520, rest reserved), then the components by CPUID.0xD.
 */
#ifndef AMDHV_FPUSTATE_HPP
#define AMDHV_FPUSTATE_HPP

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace amdhv {
namespace fpu {

/* XCR0 state-component bits. */
enum : uint64_t {
    XCR0_X87       = 1ull << 0,
    XCR0_SSE       = 1ull << 1,
    XCR0_AVX       = 1ull << 2,
    XCR0_OPMASK    = 1ull << 5,
    XCR0_ZMM_HI256 = 1ull << 6,
    XCR0_HI16_ZMM  = 1ull << 7,
    XCR0_PKRU      = 1ull << 9
};
constexpr uint64_t XCR0_AVX512 = XCR0_OPMASK | XCR0_ZMM_HI256 | XCR0_HI16_ZMM;

static const size_t   kLegacySize     = 512;
static const size_t   kXstateBvOffset = 512;
static const size_t   kXcompBvOffset  = 520;
static const size_t   kHeaderEnd      = 576;
constexpr uint32_t kMxcsrDefault = 0x1F80;
constexpr uint32_t kMxcsrOffset  = 24;

/** Is `value` a legal XCR0 for a CPU that supports `supported`? The rules XSETBV itself enforces. */
static inline bool validXcr0(uint64_t value, uint64_t supported)
{
    if (value & ~supported)
        return false;
    if (!(value & XCR0_X87))
        return false;                              /* x87 can never be off */
    if ((value & XCR0_AVX) && !(value & XCR0_SSE))
        return false;                              /* AVX needs SSE */
    uint64_t k = value & XCR0_AVX512;
    if (k && k != XCR0_AVX512)
        return false;                              /* the AVX-512 components come as a set */
    if (k && !(value & XCR0_AVX))
        return false;                              /* ...and need AVX */
    return true;
}

/**
 * @brief Return the XCR0 bits a guest may enable on this host thread.
 *
 * macOS enables AVX-512 lazily per thread, so a default thread enters with hostX = 0x7 (x87|SSE|AVX)
 * even on CPUs whose CPUID(0xD,0) supports AVX-512 (e.g. Zen 4/5, supported = 0x2e7). The VMRUN window
 * saves/restores the host with hostX and runs the guest with guestX while interrupts are off, so
 * hardware-supported AVX-512 components are safe to allow whenever the host thread already has AVX.
 * PKRU (bit 9) stays disallowed unless hostX enables it.
 *
 * @param supported Hardware-supported XCR0 mask from CPUID(0xD,0) EDX:EAX.
 * @param hostX     Calling host thread's current XCR0 from XGETBV(0).
 *
 * @return Bitmask of XCR0 components the guest may enable.
 */
static inline uint64_t guestXcr0Allowed(uint64_t supported, uint64_t hostX)
{
    uint64_t allow = hostX;
    constexpr uint64_t kAvxBase = XCR0_X87 | XCR0_SSE | XCR0_AVX;
    if ((hostX & kAvxBase) == kAvxBase && (supported & XCR0_AVX512) == XCR0_AVX512)
        allow |= XCR0_AVX512;
    return allow & supported;
}

/**
 * @brief Compute the standard-format XSAVE area size needed for every component in `mask`.
 *
 * Sizing from `mask` (typically `guestXcr0Allowed`) rather than CPUID(0xD,0).ECX avoids inflating
 * the copy size for disabled features such as PKRU on Zen 3 and prevents failures on future CPUs
 * whose full ECX exceeds AMDHV_FPU_AREA_MAX even though the allowed subset fits.
 *
 * @param minSize   Baseline size (e.g. CPUID(0xD,0).EBX for the current host XCR0).
 * @param mask      XCR0 component bitmask to cover.
 * @param queryLeaf Callable `(uint32_t subleaf, uint32_t &compSize, uint32_t &compOffset) -> bool`
 *                  returning true when `subleaf` is a valid user (XCR0) component.
 *
 * @return Required XSAVE area size in bytes (at least `kHeaderEnd`).
 */
template <typename QueryLeaf>
static inline uint32_t xsaveSizeForMask(uint32_t minSize, uint64_t mask, QueryLeaf queryLeaf)
{
    uint32_t need = minSize < kHeaderEnd ? static_cast<uint32_t>(kHeaderEnd) : minSize;
    for (uint32_t bit = 2; bit < 63; bit++) {
        if (!(mask & (1ull << bit)))
            continue;
        uint32_t compSize = 0, compOffset = 0;
        if (!queryLeaf(bit, compSize, compOffset) || compSize == 0)
            continue;
        if (compOffset > UINT32_MAX - compSize)
            return UINT32_MAX;                     /* fail closed on malformed/overflowing subleaf */
        const uint32_t end = compOffset + compSize;
        if (end > need)
            need = end;
    }
    return need;
}

/**
 * @brief Clear XSTATE_BV in an XSAVE area header before XSAVE.
 *
 * XSAVE performs a read-modify-write on XSTATE_BV: bits outside the instruction mask retain their
 * previous memory value, and a later XRSTOR faults (#GP) if any XSTATE_BV bit is not set in XCR0.
 * Zeroing XSTATE_BV before saving host state prevents stale high bits from a wider hostX run
 * (e.g. 0xe7) from faulting a subsequent narrower hostX run (e.g. 0x7).
 *
 * @param area XSAVE area of at least `kHeaderEnd` bytes.
 */
static inline void clearXstateBv(void *area)
{
    if (!area)
        return;
    uint64_t zero = 0;
    memcpy(static_cast<uint8_t *>(area) + kXstateBvOffset, &zero, sizeof(zero));
}

/**
 * @brief Mask out XSTATE_BV bits that `xcr0` (plus x87|SSE) does not enable.
 *
 * XRSTOR faults if XSTATE_BV names a component disabled in XCR0. Trimming on both FP-image writes
 * and XCR0-only shrinks keeps the area valid; clearing disabled XSTATE_BV bits resets those
 * components to their architectural init state if later re-enabled.
 *
 * @param area XSAVE area.
 * @param size Size of `area` in bytes.
 * @param xcr0 Guest XCR0 value being applied.
 */
static inline void trimXstateBv(uint8_t *area, size_t size, uint64_t xcr0)
{
    if (!area || size < kXstateBvOffset + sizeof(uint64_t))
        return;
    uint64_t bv;
    memcpy(&bv, area + kXstateBvOffset, sizeof(bv));
    const uint64_t keep = bv & (xcr0 | XCR0_X87 | XCR0_SSE);
    if (keep != bv)
        memcpy(area + kXstateBvOffset, &keep, sizeof(keep));
}

/** A fresh state: everything in its init state, MXCSR at its power-on value.
 * Writes stay inside `size`: the MXCSR word is only stored when it fits whole. */
static inline void initArea(uint8_t *area, size_t size)
{
    if (!area)
        return;
    memset(area, 0, size);
    if (size >= kMxcsrOffset + sizeof(uint32_t)) {
        uint32_t mxcsr = kMxcsrDefault;
        memcpy(area + kMxcsrOffset, &mxcsr, sizeof(mxcsr));
    }
}
/** A fresh legacy FXSAVE image (512 bytes): x87 FCW 0x037F, MXCSR default.
 * Unlike XSAVE, FXRSTOR reads register state directly (no XSTATE_BV init-state semantics). */
static inline void initFxSaveArea(uint8_t *area, size_t size)
{
    if (!area || size < kLegacySize)
        return;
    memset(area, 0, size);
    const uint16_t fcw = 0x037F;
    const uint32_t mxcsr = kMxcsrDefault;
    memcpy(area, &fcw, sizeof(fcw));
    memcpy(area + kMxcsrOffset, &mxcsr, sizeof(mxcsr));
}

/**
 * @brief Check whether an XSAVE area has a valid header.
 *
 * @param area Save-state area.
 * @param size Size in bytes.
 * @param xcr0 Extended control-register mask.
 *
 * @return The bool result.
 */
static inline bool validArea(const uint8_t *area, size_t size, uint64_t xcr0, uint32_t mxcsrMask = 0xFFFFu)
{
    if (size < kHeaderEnd)
        return false;
    uint64_t xstateBv, xcompBv;
    memcpy(&xstateBv, area + kXstateBvOffset, sizeof(xstateBv));
    memcpy(&xcompBv, area + kXcompBvOffset, sizeof(xcompBv));
    if (xstateBv & ~xcr0)
        return false;
    if (xcompBv != 0)
        return false;                              /* we use the standard format only */
    for (size_t i = kXcompBvOffset + sizeof(xcompBv); i < kHeaderEnd; i++) {
        if (area[i])
            return false;
    }
    uint32_t mxcsr;
    memcpy(&mxcsr, area + kMxcsrOffset, sizeof(mxcsr));
    if (mxcsr & ~0xFFFFu)
        return false;                              /* bits 31:16 are reserved on every CPU */
    const uint32_t mask = (mxcsrMask == 0) ? 0xFFBFu : mxcsrMask;
    if (mxcsr & ~mask)
        return false;                              /* unsupported MXCSR bits fault on XRSTOR/FXRSTOR */
    return true;
}

/** Number of bytes of the legacy region that must be identical after a save/restore round trip. */
static inline bool legacyEqual(const uint8_t *a, const uint8_t *b)
{
    /* x87 + MXCSR + XMM0-15, except MXCSR_MASK (bytes 28..31), which is a read-only report. */
    return memcmp(a, b, 28) == 0 && memcmp(a + 32, b + 32, kLegacySize - 32) == 0;
}

/** ---- inline assembly, kernel only ---------------------------------------------------------------- */

static inline uint64_t xgetbv0()
{
    uint32_t lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return ((uint64_t)hi << 32) | lo;
}

/**
 * @brief Emulate XSETBV for XCR0.
 *
 * @param value Value to apply.
 */
static inline void xsetbv0(uint64_t value)
{
    __asm__ volatile("xsetbv" : : "a"((uint32_t)value), "d"((uint32_t)(value >> 32)), "c"(0) : "memory");
}

/**
 * @brief Clear Ts.
 *
 * @return The bool result.
 */
static inline bool clearTs()
{
    uint64_t cr0;
    __asm__ volatile("movq %%cr0, %0" : "=r"(cr0));
    if (!(cr0 & 8))
        return false;
    __asm__ volatile("clts" : : : "memory");
    return true;
}

/**
 * @brief Restore the host FPU/SSE state after a guest run.
 *
 * @param wasSet Previous value.
 */
static inline void restoreTs(bool wasSet)
{
    if (!wasSet)
        return;
    uint64_t cr0;
    __asm__ volatile("movq %%cr0, %0" : "=r"(cr0));
    cr0 |= 8;
    __asm__ volatile("movq %0, %%cr0" : : "r"(cr0) : "memory");
}

/** `area` must be 64-byte aligned and large enough for the components in `mask` (a subset of the current XCR0). */
static inline void xsave(void *area, uint64_t mask)
{
    __asm__ volatile("xsave64 (%0)" : : "r"(area), "a"((uint32_t)mask), "d"((uint32_t)(mask >> 32)) : "memory");
}

/**
 * @brief Restore extended processor state with XRSTOR.
 *
 * @param area Save-state area.
 * @param mask Bit mask.
 */
static inline void xrstor(const void *area, uint64_t mask)
{
    __asm__ volatile("xrstor64 (%0)" : : "r"(area), "a"((uint32_t)mask), "d"((uint32_t)(mask >> 32)) : "memory");
}


/** 512-byte legacy FXSAVE/FXRSTOR image (no XSAVE header/XCR0). */
static const size_t kFxSaveSize = 512;
/** `area` must be 16-byte aligned and 512 bytes. */
static inline void fxsave(void *area)
{
    __asm__ volatile("fxsave64 (%0)" : : "r"(area) : "memory");
}
/** `area` must be 16-byte aligned and 512 bytes. */
static inline void fxrstor(const void *area)
{
    __asm__ volatile("fxrstor64 (%0)" : : "r"(area) : "memory");
}
} // namespace fpu
} // namespace amdhv

#endif /* AMDHV_FPUSTATE_HPP */
