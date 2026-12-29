#ifndef PHX_SURFACE_TRACKER_H
#define PHX_SURFACE_TRACKER_H

#include <stdint.h>

// Small, allocation-free tracker shared by the kext and offline tests. Callers serialize
// access (the kext uses its surface lock). A timeout never means completion: the id remains
// blocked until an explicit ready mark arrives. Losing an id also latches the whole tracker
// closed, because a forgotten in-flight write cannot be distinguished from a completed one.
struct PhxSurfaceTracker {
    struct Entry {
        uint32_t id;
        uint64_t markedAtNs;
        uint32_t readers;
        bool pending;
        bool timedOut;
    } entries[32]{};
    bool overflow = false;
    uint64_t timeouts = 0;

    void mark(uint32_t id, bool pending, uint64_t nowNs) {
        if (!id) return;
        unsigned slot = 32;
        for (unsigned i = 0; i < 32; ++i) {
            if (entries[i].id == id) { slot = i; break; }
            if (slot == 32 && !entries[i].id) slot = i;
        }
        if (pending) {
            if (slot == 32) { overflow = true; return; }
            if (entries[slot].id == id && entries[slot].pending)
                return; // a duplicate mark cannot postpone the first unfinished write's timeout
            entries[slot].id = id;
            entries[slot].markedAtNs = nowNs;
            entries[slot].pending = true;
            entries[slot].timedOut = false;
        } else if (slot < 32 && entries[slot].id == id) {
            entries[slot].pending = false;
            entries[slot].timedOut = false;
            if (!entries[slot].readers) entries[slot] = {};
        }
    }

    bool acquireRead(uint32_t id) {
        if (!id || overflow) return false;
        unsigned slot = 32;
        for (unsigned i = 0; i < 32; ++i) {
            if (entries[i].id == id) { slot = i; break; }
            if (slot == 32 && !entries[i].id) slot = i;
        }
        if (slot == 32) { overflow = true; return false; }
        if (!entries[slot].id) entries[slot].id = id;
        if (entries[slot].pending || entries[slot].timedOut) return false;
        ++entries[slot].readers;
        return true;
    }

    void releaseRead(uint32_t id) {
        for (unsigned i = 0; i < 32; ++i) {
            Entry &entry = entries[i];
            if (entry.id != id || !entry.readers) continue;
            --entry.readers;
            if (!entry.readers && !entry.pending) entry = {};
            return;
        }
    }

    uint32_t readerCount(uint32_t id) const {
        for (unsigned i = 0; i < 32; ++i)
            if (entries[i].id == id) return entries[i].readers;
        return 0;
    }

    bool ready(uint32_t id, uint64_t nowNs, uint64_t timeoutNs) {
        if (!id) return false;
        if (overflow) return false;
        for (unsigned i = 0; i < 32; ++i) {
            Entry &entry = entries[i];
            if (entry.id != id) continue;
            if (!entry.pending) return true;
            if (!entry.timedOut && nowNs >= entry.markedAtNs && nowNs - entry.markedAtNs >= timeoutNs) {
                entry.timedOut = true;
                ++timeouts;
            }
            return false;
        }
        return true;
    }
};

#endif
