/*
 * LazyLookup.hpp - lookup rules for the sorted lazy-registration list (VmShared::fLazy).
 *
 * Kept free of kernel headers so the boundary rules can be tested on any host
 * (tests/lazy_lookup_test.cpp). The VMRUN NPF path checks this under the page-table read
 * lock before leaving it to call faultInLazyGpa(), which kicks every other vCPU and takes
 * the write lock. A GPA with no registration (e.g. the LAPIC MMIO page) must be rejected
 * here without disturbing the other vCPUs.
 */
#ifndef AMDHV_LAZY_LOOKUP_HPP
#define AMDHV_LAZY_LOOKUP_HPP

#include <stdint.h>

namespace amdhv {
namespace lazy {

/*
 * Range nodes are sorted by `gpa` and non-overlapping. True when a node covers `gpa`,
 * i.e. node->gpa <= gpa < node->gpa + node->size. Written as a subtraction after the
 * order check so a very large `size` cannot overflow the end bound.
 */
template <typename Node>
static inline bool covers(const Node *head, uint64_t gpa)
{
    for (const Node *r = head; r; r = r->next) {
        if (r->gpa > gpa)
            break;
        if (gpa - r->gpa < r->size)
            return true;
    }
    return false;
}

/* The node covering `gpa`, or nullptr. Same ordering/overflow rules as covers(). */
template <typename Node>
static inline const Node *find(const Node *head, uint64_t gpa)
{
    for (const Node *r = head; r; r = r->next) {
        if (r->gpa > gpa)
            break;
        if (gpa - r->gpa < r->size)
            return r;
    }
    return nullptr;
}

} // namespace lazy
} // namespace amdhv

#endif /* AMDHV_LAZY_LOOKUP_HPP */
