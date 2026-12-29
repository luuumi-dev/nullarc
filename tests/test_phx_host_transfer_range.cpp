#include "phxcommon/PhxHostTransferRange.h"
#include <cassert>
#include <cstdint>
#include <limits>

int main() {
    size_t span = 0;
    uint32_t rowLength = 0;
    assert(phx_host_transfer_range(4096, 16, 512, 100, 4, 4, &span, &rowLength) == 0);
    assert(span == 1936 && rowLength == 128);
    assert(phx_host_transfer_range(1952, 16, 512, 100, 4, 4, &span, &rowLength) == 0);
    assert(phx_host_transfer_range(1951, 16, 512, 100, 4, 4, &span, &rowLength) != 0);
    assert(phx_host_transfer_range(64, 0, 0, 1, 1, 4, &span, &rowLength) != 0);
    assert(phx_host_transfer_range(64, 0, 4, 1, 0, 4, &span, &rowLength) != 0);
    assert(phx_host_transfer_range(64, 0, 4, 1, 1, 0, &span, &rowLength) != 0);
    assert(phx_host_transfer_range(64, 2, 4, 1, 1, 4, &span, &rowLength) != 0);
    assert(phx_host_transfer_range(std::numeric_limits<size_t>::max(), 0,
                                   std::numeric_limits<size_t>::max(), 1, 2, 1,
                                   &span, &rowLength) != 0);
    assert(phx_host_transfer_range(std::numeric_limits<size_t>::max(), 0,
                                   std::numeric_limits<size_t>::max(), UINT32_MAX, 1, 4,
                                   &span, &rowLength) != 0);
}
