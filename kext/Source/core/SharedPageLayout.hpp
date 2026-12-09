/*
 * SharedPageLayout.hpp - the framework shared-page ABI layout.
 *
 * Slice sizes and field offsets of the per-task rw/ro/fp shared pages that
 * Hypervisor.framework maps into the client and the front end syncs with the
 * SVM core. These numbers are fixed by the framework, not negotiable; changing
 * one breaks every client. Pure layout constants, no behavior.
 */
#ifndef AMDHV_SHARED_PAGE_LAYOUT_HPP
#define AMDHV_SHARED_PAGE_LAYOUT_HPP

#include <stdint.h>

namespace amdhv {
namespace hv {
namespace detail {

/* ---- Shared-page layout (fixed by the framework ABI) ---- */
constexpr unsigned kMaxVcpus   = 64;
constexpr uint32_t kRwSlice    = 0xe18;                 /* per-vCPU rw slice size */
constexpr uint32_t kRoSlice    = 0x6d8;                 /* per-vCPU ro slice size */
constexpr uint32_t kRwFpOff    = kMaxVcpus * kRwSlice;   /* 0x38600 */
constexpr uint32_t kRoFpOff    = kMaxVcpus * kRoSlice;   /* 0x1b600 */
constexpr uint32_t kCacheSlots = 93;                     /* slots 0..92 live in the rw slice; rest is kernel-owned */

/* rw slice offsets */
constexpr uint32_t kRwMsrVal      = 0x7d0;
constexpr uint32_t kRwMsrValid    = 0xc50;               /* 3 words */
constexpr uint32_t kRwValid       = 0x2f0;
constexpr uint32_t kRwDirty       = 0x300;               /* 2 words each */
constexpr uint32_t kRwRegs        = 0xc80;               /* register array */
constexpr uint32_t kRwTscRelative = 0xc78;               /* hv_vcpu_set_tsc_relative value, applied when flag 0x100 is set */

/* ro slice offsets (arrays are unaligned) */
constexpr uint32_t kRoMsrPos   = 0x58;                  /* one byte per MSR index, 0xff = not managed */
constexpr uint32_t kRoSynced   = 0xe8;
constexpr uint32_t kRoCapMin   = 0xf1;
constexpr uint32_t kRoCapMax   = 0x3d9;
constexpr uint32_t kRoCapValid = 0x6c1;

constexpr uint32_t kInfoBytes = 0x118;

} // namespace detail
} // namespace hv
} // namespace amdhv

#endif /* AMDHV_SHARED_PAGE_LAYOUT_HPP */
