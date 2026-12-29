#ifndef PHX_SEQUENCE_H
#define PHX_SEQUENCE_H

#include <stdint.h>

// Sequence numbers are shared by E1's explicit test mode and E8's real queues. Never reset this at queue adoption:
// clients may still hold sequence numbers from the mock epoch.
inline bool phxSequenceNext(uint64_t &current, uint64_t &next) {
    if (current == UINT64_MAX)
        return false;
    next = ++current;
    return true;
}

#endif
