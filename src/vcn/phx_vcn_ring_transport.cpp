//
//  phx_vcn_ring_transport.cpp — UnifiedRingTransport implementation over PhxVcnQueue.
//
#include "phx_vcn_ring_transport.h"

#include "../amd/phx_vcn_msg.h"

#include <errno.h>
#include <string.h>

namespace phx_vcn {

namespace {

constexpr uint32_t kIbAlign = 256u;
constexpr uint32_t kFenceBufferBytes = 256u;
constexpr uint32_t kRingBufferAlign = 4096u;
constexpr uint32_t kVmFlushDwords = 24u;
constexpr uint32_t kSignatureDwords = 4u;

bool validVmFlushConfig(const UnifiedRingTransport::VmFlushConfig &vm, uint32_t vmid) {
    if (!vm.enabled)
        return true;
    if (vmid == 0)
        return false;
    uint32_t probe[kVmFlushDwords];
    uint32_t probeDw = 0;
    return encode_mmhub_vm_flush_core_sequence(probe, kVmFlushDwords, vmid, vm.pageTableBase,
                                               vm.invSemRegIndex, vm.ptBaseLoRegIndex, vm.ptBaseHiRegIndex,
                                               vm.invReqRegIndex, vm.invAckRegIndex, vm.invRequestValue,
                                               &probeDw) &&
           probeDw == kVmFlushDwords;
}

bool isPowerOfTwo(uint32_t value) {
    return value != 0 && (value & (value - 1)) == 0;
}

uint64_t alignUp64(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

bool placeVmid0BringupSubmission(uint32_t *ring, uint32_t ringDw, uint64_t wptrDw, uint64_t rptrDw,
                                 uint64_t ibVa, uint32_t ibDw, uint64_t fenceVa, uint32_t seq,
                                 uint32_t &submittedDwOut, uint64_t &nextWptrDwOut) {
    if (!ring || ringDw < kUnifiedAlignDwords + kUnifiedRingReservedDwords || (ringDw & (ringDw - 1u)) != 0 ||
        wptrDw < rptrDw || wptrDw - rptrDw > ringDw - kUnifiedRingReservedDwords || ibDw == 0 ||
        (ibVa & (kIbAlign - 1u)) != 0 || ibVa > UINT64_MAX - (static_cast<uint64_t>(ibDw) * 4u - 1u) ||
        (fenceVa & 3u) != 0 || fenceVa > UINT64_MAX - 3u)
        return false;

    const uint32_t commandDw = 5u + kUnifiedControlDwords;
    if (wptrDw > UINT64_MAX - commandDw)
        return false;
    const uint32_t suffixDw = static_cast<uint32_t>(
        (kUnifiedAlignDwords - ((wptrDw & (kUnifiedAlignDwords - 1u)) + commandDw) % kUnifiedAlignDwords) &
        (kUnifiedAlignDwords - 1u));
    const uint32_t totalDw = commandDw + suffixDw;
    if (totalDw > kUnifiedMaxSubmissionDwords || wptrDw > UINT64_MAX - totalDw)
        return false;
    const uint64_t finalWptr = wptrDw + totalDw;
    if (finalWptr - rptrDw > ringDw - kUnifiedRingReservedDwords)
        return false;

    uint32_t encoded[kUnifiedMaxSubmissionDwords];
    uint32_t cursor = 0;
    encoded[cursor++] = kUnifiedIndirectBuffer;
    encoded[cursor++] = 0u;
    encoded[cursor++] = static_cast<uint32_t>(ibVa);
    encoded[cursor++] = static_cast<uint32_t>(ibVa >> 32);
    encoded[cursor++] = ibDw;
    encoded[cursor++] = kUnifiedFence;
    encoded[cursor++] = static_cast<uint32_t>(fenceVa);
    encoded[cursor++] = static_cast<uint32_t>(fenceVa >> 32);
    encoded[cursor++] = seq;
    encoded[cursor++] = kUnifiedTrap;
    encoded[cursor++] = kUnifiedEnd;
    for (uint32_t idx = 0; idx < suffixDw; idx++)
        encoded[cursor++] = kUnifiedNoop;

    const uint32_t mask = ringDw - 1u;
    for (uint32_t idx = 0; idx < cursor; idx++)
        ring[(wptrDw + idx) & mask] = encoded[idx];
    submittedDwOut = cursor;
    nextWptrDwOut = finalWptr;
    return true;
}

} // namespace

UnifiedRingTransport::~UnifiedRingTransport() {
    // Buffers are intentionally retained if close() did not drain them cleanly.
}

int UnifiedRingTransport::fail(int err) {
    if (err != 0 && fault_ == 0)
        fault_ = err;
    return fault_ != 0 ? fault_ : err;
}

int UnifiedRingTransport::open(const Config &cfg) {
    if (open_)
        return -EALREADY;
    const bool vmidOk = (cfg.vmid >= kVmidMin && cfg.vmid <= kVmidMax) ||
                        (cfg.allowVmid0Bringup && cfg.vmid == 0u);
    if (!isPowerOfTwo(cfg.ringDw) || cfg.ringDw < kUnifiedAlignDwords * 2 ||
        !vmidOk || cfg.maxInFlight == 0 || cfg.maxInFlight > 64)
        return -EINVAL;
    if (!validVmFlushConfig(cfg.vmFlush, cfg.vmid))
        return -EINVAL;

    const uint64_t ringBytes = static_cast<uint64_t>(cfg.ringDw) * 4u;
    Buffer ring{};
    bool ownsRing = false;
    if (cfg.externalRing.handle != 0) {
        if (!cfg.externalRing.cpu || cfg.externalRing.size < ringBytes ||
            (cfg.externalRing.va & (kRingBufferAlign - 1u)) != 0 ||
            cfg.initialWptrDw < cfg.initialRptrDw ||
            (cfg.initialWptrDw - cfg.initialRptrDw) > cfg.ringDw - kUnifiedRingReservedDwords)
            return -EINVAL;
        ring = cfg.externalRing;
        ownsRing = false;
    } else {
        if (cfg.initialWptrDw != 0 || cfg.initialRptrDw != 0)
            return -EINVAL;
        ring = device_.allocate(ringBytes, kRingBufferAlign);
        if (ring.handle == 0 || !ring.cpu || ring.size < ringBytes) {
            if (ring.handle != 0)
                device_.release(ring);
            return -ENOMEM;
        }
        ownsRing = true;
    }
    Buffer fence = device_.allocate(kFenceBufferBytes, kIbAlign);
    if (fence.handle == 0 || !fence.cpu || fence.size < 4 || (fence.va & 3u) != 0) {
        if (fence.handle != 0)
            device_.release(fence);
        if (ownsRing)
            device_.release(ring);
        return -ENOMEM;
    }
    if (ownsRing) {
        memset(ring.cpu, 0, ringBytes);
        device_.flushCpuWrites(ring, 0, ringBytes);
    }
    memset(fence.cpu, 0, kFenceBufferBytes);
    device_.flushCpuWrites(fence, 0, kFenceBufferBytes);

    cfg_ = cfg;
    ringBuf_ = ring;
    fenceBuf_ = fence;
    ownsRingBuf_ = ownsRing;
    vmFlushPending_ = cfg.vmFlush.enabled;
    wptrDw_ = cfg.initialWptrDw;
    rptrDw_ = cfg.initialRptrDw;
    nextSeq_ = 1;
    retiredSeq_ = 0;
    vmFlushesEmitted_ = 0;
    fault_ = 0;
    inFlight_.clear();
    open_ = true;
    return 0;
}

void UnifiedRingTransport::invalidateVm(uint64_t newPageTableBase) {
    if (!open_ || !cfg_.vmFlush.enabled)
        return;
    if (newPageTableBase != 0 && (newPageTableBase & (kRingBufferAlign - 1u)) == 0)
        cfg_.vmFlush.pageTableBase = newPageTableBase;
    vmFlushPending_ = true;
}

bool UnifiedRingTransport::placeFrameWithOptionalVmFlush(uint64_t ibVa, uint32_t ibDw, uint32_t seq,
                                                         bool emitVmFlush,
                                                         uint32_t &submittedDwOut,
                                                         uint64_t &nextWptrDwOut) {
    uint32_t *ringCpu = reinterpret_cast<uint32_t *>(ringBuf_.cpu);
    if (cfg_.vmid == 0u) {
        if (!cfg_.allowVmid0Bringup || emitVmFlush)
            return false;
        return placeVmid0BringupSubmission(ringCpu, cfg_.ringDw, wptrDw_, rptrDw_, ibVa, ibDw,
                                            fenceBuf_.va, seq, submittedDwOut, nextWptrDwOut);
    }
    if (!emitVmFlush) {
        return place_unified_submission(ringCpu, cfg_.ringDw, wptrDw_, rptrDw_, cfg_.vmid, ibVa, ibDw, kIbAlign,
                                        fenceBuf_.va, seq, &submittedDwOut, &nextWptrDwOut);
    }

    uint32_t vmSeq[kVmFlushDwords];
    uint32_t vmDw = 0;
    if (!encode_mmhub_vm_flush_core_sequence(vmSeq, kVmFlushDwords, cfg_.vmid, cfg_.vmFlush.pageTableBase,
                                             cfg_.vmFlush.invSemRegIndex, cfg_.vmFlush.ptBaseLoRegIndex,
                                             cfg_.vmFlush.ptBaseHiRegIndex, cfg_.vmFlush.invReqRegIndex,
                                             cfg_.vmFlush.invAckRegIndex, cfg_.vmFlush.invRequestValue,
                                             &vmDw) ||
        vmDw != kVmFlushDwords)
        return false;
    if (wptrDw_ > UINT64_MAX - vmDw)
        return false;

    uint32_t body[kUnifiedMaxSubmissionDwords];
    uint32_t bodyDw = 0;
    uint64_t finalWptr = 0;
    if (!encode_unified_submission(body, kUnifiedMaxSubmissionDwords, wptrDw_ + vmDw, cfg_.ringDw, cfg_.vmid,
                                   ibVa, ibDw, kIbAlign, fenceBuf_.va, seq, &bodyDw, &finalWptr))
        return false;
    if (finalWptr < rptrDw_ || finalWptr - rptrDw_ > cfg_.ringDw - kUnifiedRingReservedDwords)
        return false;

    const uint32_t mask = cfg_.ringDw - 1u;
    for (uint32_t idx = 0; idx < vmDw; idx++)
        ringCpu[(wptrDw_ + idx) & mask] = vmSeq[idx];
    for (uint32_t idx = 0; idx < bodyDw; idx++)
        ringCpu[(wptrDw_ + vmDw + idx) & mask] = body[idx];

    submittedDwOut = vmDw + bodyDw;
    nextWptrDwOut = finalWptr;
    return true;
}

int UnifiedRingTransport::reclaimRetired() {
    if (!open_)
        return -EINVAL;
    if (fault_ != 0)
        return fault_;
    if (inFlight_.empty())
        return 0;

    uint32_t observed = 0;
    const int rc = device_.readFence32(fenceBuf_, 0, observed);
    if (rc != 0)
        return fail(rc);
    if (observed < retiredSeq_ || observed >= nextSeq_)
        return fail(-EIO);

    retiredSeq_ = observed;
    while (!inFlight_.empty() && inFlight_.front().seq <= retiredSeq_) {
        const InFlight done = inFlight_.front();
        inFlight_.pop_front();
        rptrDw_ = done.endWptrDw;
        device_.release(done.ibBuf);
    }
    return 0;
}

void UnifiedRingTransport::flushRingRange(uint64_t startDw, uint32_t countDw) {
    const uint32_t mask = cfg_.ringDw - 1u;
    const uint32_t startSlot = static_cast<uint32_t>(startDw & mask);
    const uint32_t firstChunk = (startSlot + countDw <= cfg_.ringDw) ? countDw : (cfg_.ringDw - startSlot);
    device_.flushCpuWrites(ringBuf_, static_cast<uint64_t>(startSlot) * 4u,
                           static_cast<uint64_t>(firstChunk) * 4u);
    if (firstChunk < countDw) {
        const uint32_t secondChunk = countDw - firstChunk;
        device_.flushCpuWrites(ringBuf_, 0, static_cast<uint64_t>(secondChunk) * 4u);
    }
}

Transport::Buffer UnifiedRingTransport::allocate(uint64_t size, uint32_t alignment) {
    if (!open_ || fault_ != 0)
        return Buffer{};
    return device_.allocate(size, alignment);
}

void UnifiedRingTransport::release(const Buffer &b) {
    if (b.handle != 0)
        device_.release(b);
}

void UnifiedRingTransport::flushCpuWrites(const Buffer &buf, uint64_t off, uint64_t len) {
    device_.flushCpuWrites(buf, off, len);
}

int UnifiedRingTransport::submit(const uint32_t *ib, uint32_t dwords, uint32_t &seqOut) {
    seqOut = 0;
    if (!open_)
        return -EINVAL;
    if (fault_ != 0)
        return fault_;
    const uint32_t sigDw = cfg_.prependSignature ? kSignatureDwords : 0u;
    if (!ib || dwords == 0 || dwords > (0xffffffffu / 4u) - sigDw)
        return -EINVAL;
    if (nextSeq_ == 0)
        return fail(-EOVERFLOW);

    int rc = reclaimRetired();
    if (rc != 0)
        return rc;
    if (inFlight_.size() >= cfg_.maxInFlight)
        return -ENOSPC;

    const uint32_t totalIbDw = dwords + sigDw;
    const uint64_t ibBytes = static_cast<uint64_t>(totalIbDw) * 4u;
    const uint64_t allocBytes = alignUp64(ibBytes, kIbAlign);
    Buffer ibBuf = device_.allocate(allocBytes, kIbAlign);
    if (ibBuf.handle == 0 || !ibBuf.cpu || ibBuf.size < ibBytes || (ibBuf.va & (kIbAlign - 1u)) != 0) {
        if (ibBuf.handle != 0)
            device_.release(ibBuf);
        return -ENOMEM;
    }
    if (cfg_.prependSignature) {
        uint32_t checksum = 0;
        for (uint32_t idx = 0; idx < dwords; idx++)
            checksum += ib[idx];
        uint32_t *dst = reinterpret_cast<uint32_t *>(ibBuf.cpu);
        dst[0] = phx_vcn_msg::kSignatureSize;
        dst[1] = phx_vcn_msg::kSignature;
        dst[2] = checksum;
        dst[3] = dwords;
        memcpy(dst + kSignatureDwords, ib, static_cast<uint64_t>(dwords) * 4u);
    } else {
        memcpy(ibBuf.cpu, ib, ibBytes);
    }
    device_.flushCpuWrites(ibBuf, 0, ibBytes);

    const uint32_t seq = nextSeq_;
    const bool emitVmFlush = cfg_.vmFlush.enabled && (cfg_.vmFlush.flushEverySubmit || vmFlushPending_);
    uint32_t submittedDw = 0;
    uint64_t nextWptrDw = 0;
    if (!placeFrameWithOptionalVmFlush(ibBuf.va, totalIbDw, seq, emitVmFlush, submittedDw, nextWptrDw)) {
        device_.release(ibBuf);
        return -ENOSPC;
    }

    flushRingRange(wptrDw_, submittedDw);
    rc = device_.writeWptr(nextWptrDw);
    if (rc != 0) {
        // Keep ibBuf allocated because ring contents were already staged.
        inFlight_.push_back(InFlight{seq, ibBuf, nextWptrDw});
        return fail(rc);
    }

    inFlight_.push_back(InFlight{seq, ibBuf, nextWptrDw});
    wptrDw_ = nextWptrDw;
    nextSeq_++;
    if (emitVmFlush) {
        vmFlushPending_ = false;
        vmFlushesEmitted_++;
    }
    seqOut = seq;
    return 0;
}

int UnifiedRingTransport::isComplete(uint32_t seq) {
    if (!open_ || seq == 0 || seq >= nextSeq_)
        return -EINVAL;
    if (fault_ != 0)
        return fault_;
    if (seq <= retiredSeq_)
        return 1;
    const int rc = reclaimRetired();
    if (rc != 0)
        return rc;
    return (seq <= retiredSeq_) ? 1 : 0;
}

uint64_t UnifiedRingTransport::nowMs() {
    return device_.nowMs();
}

void UnifiedRingTransport::sleepMs(uint32_t ms) {
    device_.sleepMs(ms);
}

int UnifiedRingTransport::close() {
    if (!open_)
        return 0;
    const int rc = reclaimRetired();
    if (rc != 0)
        return rc;
    if (!inFlight_.empty())
        return -EBUSY;
    device_.release(fenceBuf_);
    if (ownsRingBuf_)
        device_.release(ringBuf_);
    fenceBuf_ = Buffer{};
    ringBuf_ = Buffer{};
    ownsRingBuf_ = false;
    vmFlushPending_ = false;
    open_ = false;
    return 0;
}

} // namespace phx_vcn
