/*
 * HvSupportDecode.hpp - locate kern.hv_support from hv_get_support's machine code.
 *
 * The accessor is normally a RIP-relative load from a global int followed by
 * ret. Accept only the leaf layouts observed in reviewed and anticipated CET
 * builds: optional endbr64 prefix, then a RIP-relative mov eax,[rip+disp32]
 * with or without a push rbp/mov rbp,rsp frame-pointer prologue. Unknown code
 * fails closed.
 *
 * This routine decodes bytes only. It does not prove that the result is mapped
 * or writable; the kernel caller must apply its own address-space checks and
 * compare the value with independent XNU accessors before changing it.
 */
#ifndef AMDHV_HV_SUPPORT_DECODE_HPP
#define AMDHV_HV_SUPPORT_DECODE_HPP

#include <stdint.h>

namespace amdhv {
namespace hv {

/*
 * x86_64 XNU virtual-address bounds from osfmk/mach/i386/vm_param.h:
 * VM_MIN_KERNEL_ADDRESS = 0xffffff8000000000,
 * VM_MIN_KERNEL_AND_KEXT_ADDRESS = VM_MIN_KERNEL_ADDRESS - 0x80000000,
 * VM_MAX_KERNEL_ADDRESS = 0xffffffffffffefff.
 */
inline bool isXnuKernelOrKextAddress(uintptr_t address)
{
    constexpr uintptr_t kMinKernelAndKextAddress = 0xFFFFFF7F80000000ULL;
    constexpr uintptr_t kMaxKernelAddress = 0xFFFFFFFFFFFFEFFFULL;
    return address >= kMinKernelAndKextAddress && address <= kMaxKernelAddress;
}

/**
 * @brief Locate the kern.hv_support variable in hv_get_support machine code.
 *
 * @param f Pointer to the function's machine code.
 * @return Decoded address, or nullptr for unknown code or invalid arithmetic.
 */
inline const void *decodeSupportPtr(const uint8_t *f)
{
    if (!f)
        return nullptr;

    static const uint8_t kEndbr64[4] = {0xf3, 0x0f, 0x1e, 0xfa};
    static const uint8_t kFrame[6] = {0x55, 0x48, 0x89, 0xe5, 0x8b, 0x05};
    static const uint8_t kPlain[2] = {0x8b, 0x05};
    unsigned start = 0;
    if (__builtin_memcmp(f, kEndbr64, sizeof(kEndbr64)) == 0)
        start = sizeof(kEndbr64);
    unsigned mov;
    if (__builtin_memcmp(f + start, kFrame, sizeof(kFrame)) == 0 && f[start + 10] == 0x5d && f[start + 11] == 0xc3)
        mov = start + 4;         /* push rbp; mov rbp,rsp; mov eax,[rip+disp32] */
    else if (__builtin_memcmp(f + start, kPlain, sizeof(kPlain)) == 0 && f[start + 6] == 0xc3)
        mov = start;             /* mov eax,[rip+disp32]; ret */
    else
        return nullptr;

    int32_t disp = 0;
    __builtin_memcpy(&disp, f + mov + 2, sizeof(disp));

    /*
     * Do the RIP-relative calculation as integer arithmetic. Adding a signed
     * displacement to an unrelated C++ object pointer is undefined behavior,
     * and a malformed displacement must not wrap uintptr_t.
     */
    const uintptr_t function = reinterpret_cast<uintptr_t>(f);
    const uintptr_t instructionEndOffset = static_cast<uintptr_t>(mov + 6);
    if (function > UINTPTR_MAX - instructionEndOffset)
        return nullptr;
    const uintptr_t instructionEnd = function + instructionEndOffset;

    uintptr_t target = 0;
    if (disp >= 0) {
        const uintptr_t delta = static_cast<uintptr_t>(disp);
        if (instructionEnd > UINTPTR_MAX - delta)
            return nullptr;
        target = instructionEnd + delta;
    } else {
        const uintptr_t delta = static_cast<uintptr_t>(-static_cast<int64_t>(disp));
        if (instructionEnd < delta)
            return nullptr;
        target = instructionEnd - delta;
    }

    if (target == 0 || (target % alignof(int)) != 0)
        return nullptr;
    return reinterpret_cast<const void *>(target);
}

} // namespace hv
} // namespace amdhv

#endif /* AMDHV_HV_SUPPORT_DECODE_HPP */
