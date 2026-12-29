/* lazy_lookup_test.cpp - host tests for kext/Source/policy/LazyLookup.hpp. */
#include <stdint.h>
#include <stdio.h>

#include "../kext/Source/policy/LazyLookup.hpp"

namespace {

struct Node {
    uint64_t gpa;
    uint64_t size;
    const Node *next;
};

int fails;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            printf("FAIL line %d: %s\n", __LINE__, #c);                   \
            fails++;                                                      \
        }                                                                 \
    } while (0)

void testEmpty()
{
    CHECK(!amdhv::lazy::covers(static_cast<const Node *>(nullptr), 0));
    CHECK(!amdhv::lazy::covers(static_cast<const Node *>(nullptr), 0x1000));
    CHECK(amdhv::lazy::find(static_cast<const Node *>(nullptr), 0x1000) == nullptr);
}

void testSingleRange()
{
    const Node n = { 0x1000, 0x2000, nullptr };
    CHECK(!amdhv::lazy::covers(&n, 0));
    CHECK(!amdhv::lazy::covers(&n, 0xFFF));      /* just before */
    CHECK(amdhv::lazy::covers(&n, 0x1000));      /* first byte */
    CHECK(amdhv::lazy::covers(&n, 0x1FFF));
    CHECK(amdhv::lazy::covers(&n, 0x2FFF));      /* last byte, end is exclusive */
    CHECK(!amdhv::lazy::covers(&n, 0x3000));
    CHECK(!amdhv::lazy::covers(&n, 0x3001));
    CHECK(amdhv::lazy::find(&n, 0x1ABC) == &n);
    CHECK(amdhv::lazy::find(&n, 0x3000) == nullptr);

    /* A zero-length registration covers nothing. */
    const Node empty = { 0x4000, 0, nullptr };
    CHECK(!amdhv::lazy::covers(&empty, 0x4000));
}

void testSortedList()
{
    const Node c = { 0xA000, 0x1000, nullptr };
    const Node b = { 0x5000, 0x2000, &c };
    const Node a = { 0x1000, 0x1000, &b };

    CHECK(!amdhv::lazy::covers(&a, 0x0FFF));
    CHECK(amdhv::lazy::covers(&a, 0x1000));
    CHECK(amdhv::lazy::covers(&a, 0x1FFF));
    CHECK(!amdhv::lazy::covers(&a, 0x2000));     /* gap */
    CHECK(amdhv::lazy::covers(&b, 0x5000));
    CHECK(amdhv::lazy::covers(&b, 0x6FFF));
    CHECK(!amdhv::lazy::covers(&b, 0x7000));     /* gap */
    CHECK(amdhv::lazy::covers(&c, 0xA000));
    CHECK(!amdhv::lazy::covers(&c, 0xB000));

    CHECK(amdhv::lazy::find(&a, 0x1000) == &a);
    CHECK(amdhv::lazy::find(&a, 0x6000) == &b);
    CHECK(amdhv::lazy::find(&a, 0xAFFF) == &c);
    CHECK(amdhv::lazy::find(&a, 0xB000) == nullptr);
}

void testOverflowSafeEnd()
{
    /* size = UINT64_MAX with gpa = 1: end bound would wrap to 0 if added, but subtraction works. */
    const Node big = { 1, UINT64_MAX, nullptr };
    CHECK(!amdhv::lazy::covers(&big, 0));        /* before the start, not wrapped into the end */
    CHECK(amdhv::lazy::covers(&big, 1));
    CHECK(amdhv::lazy::covers(&big, UINT64_MAX));

    const Node top = { UINT64_MAX - 0xFFF, 0x1000, nullptr };
    CHECK(!amdhv::lazy::covers(&top, UINT64_MAX - 0x1000));
    CHECK(amdhv::lazy::covers(&top, UINT64_MAX - 0xFFF));
    CHECK(amdhv::lazy::covers(&top, UINT64_MAX));
}

} // namespace

int main()
{
    testEmpty();
    testSingleRange();
    testSortedList();
    testOverflowSafeEnd();

    if (fails) {
        printf("lazy_lookup_test: %d FAILED\n", fails);
        return 1;
    }
    printf("lazy_lookup_test: OK\n");
    return 0;
}
