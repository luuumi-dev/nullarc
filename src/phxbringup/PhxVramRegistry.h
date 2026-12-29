#ifndef PHX_VRAM_REGISTRY_H
#define PHX_VRAM_REGISTRY_H

#include <stdint.h>
#include "PhxRange.h"

// Fixed-capacity registry shared by PhxBringup and host tests. Exact re-reservation updates
// state in place; it must not consume another slot or publish duplicate ranges.
struct PhxVramRegistry {
    static constexpr uint32_t Capacity = 32;
    uint64_t ranges[Capacity * 2]{}; // offset,length pairs; kept wire-compatible with phx-vram-reserved
    int32_t states[Capacity]{};
    uint32_t count{0};

    bool reserve(uint64_t offset, uint64_t length, int32_t state) {
        if (!length || offset > UINT64_MAX - length) return false;
        for (uint32_t i = 0; i < count; ++i) {
            if (ranges[i * 2] == offset && ranges[i * 2 + 1] == length) {
                states[i] = state;
                return true;
            }
        }
        if (count >= Capacity) return false;
        ranges[count * 2] = offset;
        ranges[count * 2 + 1] = length;
        states[count] = state;
        ++count;
        return true;
    }

    bool overlaps(uint64_t offset, uint64_t length) const {
        for (uint32_t i = 0; i < count; ++i)
            if (phxRangesOverlap(offset, length, ranges[i * 2], ranges[i * 2 + 1])) return true;
        return false;
    }
};

#endif
