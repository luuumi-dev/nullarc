#ifndef PHX_RANGE_H
#define PHX_RANGE_H
#include <stdint.h>

inline bool phxRangeFits(uint64_t offset, uint64_t size, uint64_t limit) {
    return offset <= limit && size <= limit - offset;
}

// Invalid wrapped ranges are treated as overlapping so callers fail closed.
inline bool phxRangesOverlap(uint64_t a, uint64_t aSize, uint64_t b, uint64_t bSize) {
    if (!aSize || !bSize)
        return false;
    if (a > UINT64_MAX - aSize || b > UINT64_MAX - bSize)
        return true;
    return a < b + bSize && b < a + aSize;
}
#endif
