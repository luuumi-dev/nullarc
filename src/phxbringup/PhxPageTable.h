#ifndef PHX_PAGE_TABLE_H
#define PHX_PAGE_TABLE_H

#include <stdint.h>

struct PhxPtWalk {
    uint64_t entryAddress[4]{};
    uint64_t entry[4]{};
    uint64_t va{};
    uint64_t physical{};
};

enum class PhxPtWalkError : uint8_t { None, InvalidRoot, NonCanonicalVa, InvalidRange, InvalidAccess, RangeTooLarge, ReadFailed,
                                      NotPresent, NonSystemTable, InsufficientLeafPermissions };

enum PhxPtAccess : uint8_t {
    PhxPtAccessNone = 0,
    PhxPtAccessRead = 1u << 0,
    PhxPtAccessWrite = 1u << 1,
    PhxPtAccessExecute = 1u << 2,
};

inline bool phxPtLeafHasAccess(uint64_t pte, uint8_t access) {
    constexpr uint64_t kRead = 1ull << 5;
    constexpr uint64_t kWrite = 1ull << 6;
    constexpr uint64_t kExecute = 1ull << 4;
    if ((access & PhxPtAccessRead) && !(pte & kRead)) return false;
    if ((access & PhxPtAccessWrite) && !(pte & kWrite)) return false;
    if ((access & PhxPtAccessExecute) && !(pte & kExecute)) return false;
    return true;
}

// Four-level AMD GPUVM walk. Reader must only read one aligned 64-bit entry and must never mutate it.
template <typename Reader>
inline PhxPtWalkError phxPtWalk4(uint64_t root, uint64_t va, Reader readEntry, PhxPtWalk &out,
                                 uint8_t requiredAccess = PhxPtAccessNone) {
    constexpr uint64_t addressMask = 0x0000FFFFFFFFF000ull;
    constexpr uint64_t vaMask = (1ull << 48) - 1;
    out = PhxPtWalk{};
    if (requiredAccess & ~(PhxPtAccessRead | PhxPtAccessWrite | PhxPtAccessExecute))
        return PhxPtWalkError::InvalidAccess;
    if (!root || (root & 4095) || (root & ~addressMask))
        return PhxPtWalkError::InvalidRoot;

    const uint64_t originalVa = va;
    const uint64_t upper = va >> 48;
    const bool sign = ((va >> 47) & 1) != 0;
    if ((!sign && upper != 0) || (sign && upper != 0xFFFF))
        return PhxPtWalkError::NonCanonicalVa;
    va &= vaMask;
    out.va = originalVa;

    uint64_t table = root;
    for (unsigned level = 0; level < 4; ++level) {
        const unsigned shift = 39u - 9u * level;
        const uint64_t address = table + (((va >> shift) & 511u) * sizeof(uint64_t));
        uint64_t entry = 0;
        out.entryAddress[level] = address;
        if (!readEntry(address, &entry))
            return PhxPtWalkError::ReadFailed;
        out.entry[level] = entry;
        if (!(entry & 1u))
            return PhxPtWalkError::NotPresent;
        if (level < 3) {
            // Context-0 walk is read-only. Refuse to follow a PDE that does not point to system memory.
            if (!(entry & (1ull << 1)))
                return PhxPtWalkError::NonSystemTable;
            table = entry & addressMask;
            if (!table)
                return PhxPtWalkError::InvalidRoot;
        } else {
            out.physical = (entry & addressMask) | (va & 4095u);
            if (!phxPtLeafHasAccess(entry, requiredAccess))
                return PhxPtWalkError::InsufficientLeafPermissions;
        }
    }
    return PhxPtWalkError::None;
}

inline const char *phxPtWalkErrorName(PhxPtWalkError error) {
    switch (error) {
    case PhxPtWalkError::None: return "ok";
    case PhxPtWalkError::InvalidRoot: return "invalid-root";
    case PhxPtWalkError::NonCanonicalVa: return "non-canonical-va";
    case PhxPtWalkError::InvalidRange: return "invalid-range";
    case PhxPtWalkError::InvalidAccess: return "invalid-access";
    case PhxPtWalkError::RangeTooLarge: return "range-too-large";
    case PhxPtWalkError::ReadFailed: return "read-failed";
    case PhxPtWalkError::NotPresent: return "not-present";
    case PhxPtWalkError::NonSystemTable: return "non-system-table";
    case PhxPtWalkError::InsufficientLeafPermissions: return "insufficient-leaf-permissions";
    }
    return "unknown";
}

// Visit every 4 KiB page touched by a byte range. The visitor is called for the failing page too, so diagnostics can
// preserve the first missing/unreadable translation. maxPages bounds work on a watchdog or recovery path.
template <typename Reader, typename Visitor>
inline PhxPtWalkError phxPtWalkRange(uint64_t root, uint64_t va, uint64_t bytes, Reader readEntry,
                                     Visitor visit, uint64_t maxPages,
                                     uint8_t requiredAccess = PhxPtAccessNone) {
    constexpr uint64_t vaMask = (1ull << 48) - 1;
    constexpr uint64_t vaLimit = 1ull << 48;
    if (requiredAccess & ~(PhxPtAccessRead | PhxPtAccessWrite | PhxPtAccessExecute))
        return PhxPtWalkError::InvalidAccess;
    if (!bytes || !maxPages)
        return PhxPtWalkError::InvalidRange;
    const uint64_t low = va & vaMask;
    const uint64_t upper = va >> 48;
    const bool sign = ((va >> 47) & 1) != 0;
    if ((!sign && upper != 0) || (sign && upper != 0xFFFF))
        return PhxPtWalkError::NonCanonicalVa;
    if (low >= vaLimit || bytes > vaLimit - low)
        return PhxPtWalkError::InvalidRange;
    const uint64_t pages = ((low & 4095u) + bytes + 4095u) / 4096u;
    if (pages > maxPages)
        return PhxPtWalkError::RangeTooLarge;
    const uint64_t high = va & ~vaMask;
    const uint64_t first = high | (low & ~4095ull);
    for (uint64_t i = 0; i < pages; ++i) {
        PhxPtWalk walk;
        const uint64_t page = first + i * 4096ull;
        const PhxPtWalkError error = phxPtWalk4(root, page, readEntry, walk, requiredAccess);
        visit(i, walk, error);
        if (error != PhxPtWalkError::None)
            return error;
    }
    return PhxPtWalkError::None;
}

#endif
