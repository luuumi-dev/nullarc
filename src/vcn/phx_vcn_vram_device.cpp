//
//  phx_vcn_vram_device.cpp — RingDevice over VRAM read/write + VCN 4.0.2 MMIO registers.
//
#include "phx_vcn_vram_device.h"

#include <errno.h>
#include <string.h>
#include <algorithm>

namespace phx_vcn {

namespace {

constexpr uint64_t kPageAlign = 4096ull;
constexpr uint32_t kMinAllocAlign = 256u;
constexpr uint32_t kMaxChunkDwords = 256u;   // matches PhxBringup SEL_DBG_VRAM_READ 256-dword cap

bool isPowerOfTwo32(uint32_t value) {
    return value != 0 && (value & (value - 1u)) == 0;
}

uint64_t alignUp64(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}

bool rangesOverlap64(uint64_t aStart, uint64_t aSize, uint64_t bStart, uint64_t bSize) {
    return aStart < bStart + bSize && bStart < aStart + aSize;
}

} // namespace

int VramRingDevice::open(const Config &cfg) {
    if (open_)
        return -EALREADY;
    if (cfg.fbMcBase == 0 || (cfg.fbMcBase & (kPageAlign - 1u)) != 0)
        return -EINVAL;
    if (cfg.arenaBytes == 0 || (cfg.arenaVramOffset & (kPageAlign - 1u)) != 0 ||
        (cfg.arenaBytes & (kPageAlign - 1u)) != 0)
        return -EINVAL;
    if (cfg.arenaVramOffset > UINT64_MAX - cfg.arenaBytes ||
        cfg.fbMcBase > UINT64_MAX - (cfg.arenaVramOffset + cfg.arenaBytes))
        return -EINVAL;

    if (cfg.ringDw != 0) {
        if (!isPowerOfTwo32(cfg.ringDw) || cfg.ringDw < kUnifiedAlignDwords * 2u ||
            (cfg.ringVramOffset & (kPageAlign - 1u)) != 0)
            return -EINVAL;
        const uint64_t ringBytes = static_cast<uint64_t>(cfg.ringDw) * 4u;
        if (cfg.ringVramOffset > UINT64_MAX - ringBytes ||
            cfg.fbMcBase > UINT64_MAX - (cfg.ringVramOffset + ringBytes))
            return -EINVAL;
        if (rangesOverlap64(cfg.ringVramOffset, ringBytes, cfg.arenaVramOffset, cfg.arenaBytes))
            return -EINVAL;
    }

    cfg_ = cfg;
    lastIoError_ = 0;
    nextHandle_ = 1;
    externalRingHandle_ = 0;
    freeList_.clear();
    freeList_.push_back(FreeExtent{cfg.arenaVramOffset, cfg.arenaBytes});

    if (cfg.ringDw != 0) {
        const uint64_t ringBytes = static_cast<uint64_t>(cfg.ringDw) * 4u;
        auto *ringAlloc = new Allocation{};
        ringAlloc->handle = nextHandle_++;
        ringAlloc->vramOffset = cfg.ringVramOffset;
        ringAlloc->size = ringBytes;
        ringAlloc->va = cfg.fbMcBase + cfg.ringVramOffset;
        ringAlloc->live = true;
        ringAlloc->isExternalRing = true;
        ringAlloc->shadow.assign(static_cast<size_t>(ringBytes), 0);
        allocs_.push_back(ringAlloc);
        externalRingHandle_ = ringAlloc->handle;
    }

    open_ = true;
    return 0;
}

int VramRingDevice::close() {
    if (!open_)
        return 0;
    if (liveAllocationCount() != 0)
        return -EBUSY;
    for (Allocation *a : allocs_)
        delete a;
    allocs_.clear();
    freeList_.clear();
    externalRingHandle_ = 0;
    open_ = false;
    return 0;
}

Transport::Buffer VramRingDevice::externalRingBuffer() const {
    if (!open_ || externalRingHandle_ == 0)
        return Transport::Buffer{};
    for (const Allocation *a : allocs_) {
        if (a->handle == externalRingHandle_ && a->live) {
            Transport::Buffer buf{};
            buf.va = a->va;
            buf.cpu = const_cast<uint8_t *>(a->shadow.data());
            buf.size = a->size;
            buf.handle = a->handle;
            return buf;
        }
    }
    return Transport::Buffer{};
}

VramRingDevice::Allocation *VramRingDevice::findAllocation(uint32_t handle) {
    if (handle == 0)
        return nullptr;
    for (Allocation *a : allocs_) {
        if (a->handle == handle && a->live)
            return a;
    }
    return nullptr;
}

void VramRingDevice::returnExtent(uint64_t offset, uint64_t size) {
    if (size == 0)
        return;
    freeList_.push_back(FreeExtent{offset, size});
    std::sort(freeList_.begin(), freeList_.end(),
              [](const FreeExtent &a, const FreeExtent &b) { return a.offset < b.offset; });
    size_t writeIdx = 0;
    for (size_t idx = 0; idx < freeList_.size(); idx++) {
        if (writeIdx > 0 && freeList_[writeIdx - 1].offset + freeList_[writeIdx - 1].size == freeList_[idx].offset) {
            freeList_[writeIdx - 1].size += freeList_[idx].size;
        } else {
            freeList_[writeIdx++] = freeList_[idx];
        }
    }
    freeList_.resize(writeIdx);
}

Transport::Buffer VramRingDevice::allocate(uint64_t size, uint32_t alignment) {
    if (!open_ || size == 0 || !isPowerOfTwo32(alignment))
        return Transport::Buffer{};
    const uint64_t effAlign = std::max<uint64_t>(alignment, kMinAllocAlign);
    const uint64_t allocSize = alignUp64(size, kMinAllocAlign);
    if (allocSize < size)
        return Transport::Buffer{};

    for (size_t idx = 0; idx < freeList_.size(); idx++) {
        const FreeExtent ext = freeList_[idx];
        const uint64_t alignedStart = alignUp64(ext.offset, effAlign);
        if (alignedStart < ext.offset || alignedStart > ext.offset + ext.size)
            continue;
        const uint64_t avail = (ext.offset + ext.size) - alignedStart;
        if (avail < allocSize)
            continue;

        const uint64_t prefixBytes = alignedStart - ext.offset;
        const uint64_t suffixStart = alignedStart + allocSize;
        const uint64_t suffixBytes = (ext.offset + ext.size) - suffixStart;

        freeList_.erase(freeList_.begin() + static_cast<ptrdiff_t>(idx));
        if (prefixBytes > 0)
            returnExtent(ext.offset, prefixBytes);
        if (suffixBytes > 0)
            returnExtent(suffixStart, suffixBytes);

        auto *alloc = new Allocation{};
        alloc->handle = nextHandle_++;
        alloc->vramOffset = alignedStart;
        alloc->size = allocSize;
        alloc->va = cfg_.fbMcBase + alignedStart;
        alloc->live = true;
        alloc->shadow.assign(static_cast<size_t>(allocSize), 0);
        allocs_.push_back(alloc);

        Transport::Buffer buf{};
        buf.va = alloc->va;
        buf.cpu = alloc->shadow.data();
        buf.size = allocSize;
        buf.handle = alloc->handle;
        if (cfg_.zeroVramOnAllocate) {
            // Zero-initialize backing VRAM so stale bytes are never visible to VCN.
            flushCpuWrites(buf, 0, allocSize);
            if (lastIoError_ != 0) {
                release(buf);
                return Transport::Buffer{};
            }
        }
        return buf;
    }
    return Transport::Buffer{};
}

void VramRingDevice::release(const Transport::Buffer &buf) {
    Allocation *alloc = findAllocation(buf.handle);
    if (!alloc || alloc->isExternalRing)
        return;
    alloc->live = false;
    alloc->shadow.clear();
    alloc->shadow.shrink_to_fit();
    returnExtent(alloc->vramOffset, alloc->size);
}

void VramRingDevice::flushCpuWrites(const Transport::Buffer &buf, uint64_t off, uint64_t len) {
    if (!open_ || len == 0)
        return;
    Allocation *alloc = findAllocation(buf.handle);
    if (!alloc || off > alloc->size || len > alloc->size - off) {
        lastIoError_ = -EINVAL;
        return;
    }
    // Round range to dword boundaries within the allocation (alloc->size is 256B-aligned).
    const uint64_t alignedOff = off & ~3ull;
    const uint64_t endOff = alignUp64(off + len, 4u);
    if (endOff > alloc->size) {
        lastIoError_ = -EINVAL;
        return;
    }
    uint64_t cur = alignedOff;
    while (cur < endOff) {
        const uint64_t remainDw = (endOff - cur) / 4u;
        const uint32_t chunkDw = static_cast<uint32_t>(std::min<uint64_t>(remainDw, kMaxChunkDwords));
        uint32_t tmp[kMaxChunkDwords];
        memcpy(tmp, alloc->shadow.data() + cur, static_cast<size_t>(chunkDw) * 4u);
        const int rc = backend_.writeVramDwords(alloc->vramOffset + cur, tmp, chunkDw);
        if (rc != 0) {
            lastIoError_ = rc;
            return;
        }
        cur += static_cast<uint64_t>(chunkDw) * 4u;
    }
}

int VramRingDevice::readBackBuffer(const Transport::Buffer &buf, uint64_t off, uint64_t len) {
    if (!open_)
        return -EINVAL;
    if (len == 0)
        return 0;
    Allocation *alloc = findAllocation(buf.handle);
    if (!alloc || off > alloc->size || len > alloc->size - off)
        return -EINVAL;
    const uint64_t alignedOff = off & ~3ull;
    const uint64_t endOff = alignUp64(off + len, 4u);
    if (endOff > alloc->size)
        return -EINVAL;
    uint64_t cur = alignedOff;
    while (cur < endOff) {
        const uint64_t remainDw = (endOff - cur) / 4u;
        const uint32_t chunkDw = static_cast<uint32_t>(std::min<uint64_t>(remainDw, kMaxChunkDwords));
        uint32_t tmp[kMaxChunkDwords];
        const int rc = backend_.readVramDwords(alloc->vramOffset + cur, tmp, chunkDw);
        if (rc != 0)
            return rc;
        memcpy(alloc->shadow.data() + cur, tmp, static_cast<size_t>(chunkDw) * 4u);
        cur += static_cast<uint64_t>(chunkDw) * 4u;
    }
    return 0;
}

int VramRingDevice::readRptr(uint32_t &rptrOut) {
    rptrOut = 0;
    if (!open_)
        return -EINVAL;
    return backend_.readReg32(cfg_.rptrRegIndex, rptrOut);
}

int VramRingDevice::writeWptr(uint64_t wptrDw) {
    if (!open_)
        return -EINVAL;
    if (lastIoError_ != 0)
        return lastIoError_;
    int rc = backend_.flushHdp();
    if (rc != 0) {
        lastIoError_ = rc;
        return rc;
    }
    uint32_t regVal = 0;
    if (cfg_.wrapWptrToRing && cfg_.ringDw != 0) {
        regVal = static_cast<uint32_t>(wptrDw & static_cast<uint64_t>(cfg_.ringDw - 1u));
    } else {
        if (wptrDw > 0xffffffffull)
            return -EOVERFLOW;
        regVal = static_cast<uint32_t>(wptrDw);
    }
    rc = backend_.writeReg32(cfg_.wptrRegIndex, regVal);
    if (rc != 0)
        lastIoError_ = rc;
    return rc;
}

int VramRingDevice::readFence32(const Transport::Buffer &fenceBuf, uint64_t offset, uint32_t &valueOut) {
    valueOut = 0;
    if (!open_ || (offset & 3u) != 0)
        return -EINVAL;
    Allocation *alloc = findAllocation(fenceBuf.handle);
    if (!alloc || offset > alloc->size || 4u > alloc->size - offset)
        return -EINVAL;
    uint32_t val = 0;
    const int rc = backend_.readVramDwords(alloc->vramOffset + offset, &val, 1);
    if (rc != 0)
        return rc;
    memcpy(alloc->shadow.data() + offset, &val, 4);
    valueOut = val;
    return 0;
}

uint64_t VramRingDevice::nowMs() {
    return backend_.nowMs();
}

void VramRingDevice::sleepMs(uint32_t ms) {
    backend_.sleepMs(ms);
}

size_t VramRingDevice::liveAllocationCount() const {
    size_t count = 0;
    for (const Allocation *a : allocs_) {
        if (a->live && !a->isExternalRing)
            count++;
    }
    return count;
}

uint64_t VramRingDevice::allocatedBytes() const {
    uint64_t total = 0;
    for (const Allocation *a : allocs_) {
        if (a->live && !a->isExternalRing)
            total += a->size;
    }
    return total;
}

uint64_t VramRingDevice::freeBytes() const {
    uint64_t total = 0;
    for (const FreeExtent &e : freeList_)
        total += e.size;
    return total;
}

} // namespace phx_vcn
