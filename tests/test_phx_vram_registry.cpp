#include <cassert>
#include <cstdint>
#include "phxbringup/PhxVramRegistry.h"

int main() {
    PhxVramRegistry registry;
    assert(!registry.reserve(0, 0, 1));
    assert(!registry.reserve(UINT64_MAX - 3, 8, 1));
    assert(registry.reserve(0x1000, 0x2000, 1));
    assert(registry.count == 1 && registry.states[0] == 1);
    assert(registry.overlaps(0x1800, 0x100));
    assert(!registry.overlaps(0x3000, 0x1000)); // adjacent ranges are not overlapping
    assert(!registry.overlaps(0, 0));
    assert(registry.overlaps(UINT64_MAX - 1, 8)); // invalid wrapped probes fail closed

    // Re-reserving the same interval changes ownership state without adding a duplicate.
    assert(registry.reserve(0x1000, 0x2000, 4));
    assert(registry.count == 1 && registry.states[0] == 4);
    for (uint32_t i = 1; i < PhxVramRegistry::Capacity; ++i)
        assert(registry.reserve(0x1000 + (uint64_t)i * 0x4000, 0x1000, (int32_t)i));
    assert(registry.count == PhxVramRegistry::Capacity);
    assert(registry.reserve(0x1000, 0x2000, 5)); // update still works when full
    assert(registry.count == PhxVramRegistry::Capacity && registry.states[0] == 5);
    assert(!registry.reserve(0x800000, 0x1000, 1));
}
