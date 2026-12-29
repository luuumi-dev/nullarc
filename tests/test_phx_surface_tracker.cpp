#include "phxcommon/PhxSurfaceTracker.h"
#include <cassert>

int main() {
    PhxSurfaceTracker tracker;
    constexpr uint64_t deadline = 100'000'000;

    tracker.mark(42, true, 10);
    tracker.mark(42, true, 10 + deadline / 2); // duplicate mark keeps the original pending age
    assert(!tracker.ready(42, 10 + deadline - 1, deadline));
    assert(tracker.entries[0].id == 42 && !tracker.entries[0].timedOut);
    assert(!tracker.ready(42, 10 + deadline, deadline));
    assert(tracker.entries[0].id == 42 && tracker.entries[0].timedOut);
    assert(tracker.timeouts == 1);
    assert(!tracker.ready(42, 10 + deadline * 2, deadline));
    assert(tracker.timeouts == 1);
    tracker.mark(42, false, 10 + deadline * 2);
    assert(tracker.ready(42, 10 + deadline * 2, deadline));

    assert(tracker.acquireRead(77));
    assert(tracker.readerCount(77) == 1);
    tracker.mark(77, true, 200);
    assert(tracker.readerCount(77) == 1);
    assert(!tracker.acquireRead(77));
    tracker.releaseRead(77);
    assert(tracker.readerCount(77) == 0);
    assert(!tracker.ready(77, 201, deadline));
    tracker.mark(77, false, 202);
    assert(tracker.ready(77, 203, deadline));

    for (uint32_t id = 1; id <= 32; ++id) tracker.mark(id, true, id);
    assert(!tracker.overflow);
    tracker.mark(33, true, 33);
    assert(tracker.overflow);
    assert(!tracker.ready(1, 1000, deadline));
    tracker.mark(1, false, 1000);
    assert(!tracker.ready(1, 1000, deadline));
}
