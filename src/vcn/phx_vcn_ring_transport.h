//
//  phx_vcn_ring_transport.h — Transport adapter over the VCN 4.0 unified ring encoder
//  (src/phxbringup/PhxVcnQueue.h).
//
//  Bridges DecodeSession's Transport interface to a VCN unified ring: allocates IB GPU buffers,
//  packs IB + FENCE + TRAP + END + 64-dword alignment padding via place_unified_submission(),
//  tracks in-flight ring space and monotonic 32-bit fence retirement, and refuses to free buffers
//  while work may still be in flight. Pure CPU over RingDevice; touches no hardware or kext.
//
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <deque>

#include "../phxbringup/PhxVcnQueue.h"
#include "phx_vcn_session.h"

namespace phx_vcn {

class RingDevice {
public:
    virtual ~RingDevice() = default;

    virtual Transport::Buffer allocate(uint64_t size, uint32_t alignment) = 0;
    virtual void release(const Transport::Buffer &buf) = 0;
    virtual void flushCpuWrites(const Transport::Buffer &buf, uint64_t off, uint64_t len) = 0;

    // Publishes the updated write pointer (in dwords) to the VCN ring (e.g. UVD_RB_WPTR).
    virtual int writeWptr(uint64_t wptrDw) = 0;

    // Reads the 32-bit fence dword written by the VCN ring's FENCE packet.
    virtual int readFence32(const Transport::Buffer &fenceBuf, uint64_t offset, uint32_t &valueOut) = 0;

    virtual uint64_t nowMs() = 0;
    virtual void sleepMs(uint32_t ms) = 0;
};

class UnifiedRingTransport final : public Transport {
public:
    struct VmFlushConfig {
        bool enabled = false;
        bool flushEverySubmit = false;
        uint64_t pageTableBase = 0;   // 4 KiB-aligned GPU page-table root
        uint32_t invSemRegIndex = 0;  // MMHUB invalidate semaphore dword index
        uint32_t ptBaseLoRegIndex = 0;
        uint32_t ptBaseHiRegIndex = 0;
        uint32_t invReqRegIndex = 0;
        uint32_t invAckRegIndex = 0;
        uint32_t invRequestValue = 0;
    };

    struct Config {
        uint32_t ringDw = 1024;
        uint32_t vmid = kVmidMin;
        uint32_t maxInFlight = 16;
        // Prepends the 4-dword VCN 4.0 unified-queue IB signature package
        // (RADEON_VCN_SIGNATURE_SIZE, RADEON_VCN_SIGNATURE, checksum, payload_dw) ahead of the
        // ENGINE_INFO IB payload, matching Linux amdgpu_vcn_unified_ring_ib_header/checksum.
        bool prependSignature = false;
        // Explicit opt-in allowing vmid == 0 (linear VRAM MC space, no VM flush) for bring-up
        // over a vcnboot-initialized unified ring. Normal isolated VM paths keep this false so
        // vmid must stay within [kVmidMin, kVmidMax].
        bool allowVmid0Bringup = false;
        // Optional pre-allocated external ring (e.g. a VCN ring already brought up by vcnboot or
        // an adopted kernel queue). When externalRing.handle != 0, UnifiedRingTransport attaches
        // to it without allocating/zeroing/releasing it, starting from initialWptrDw/initialRptrDw.
        Buffer externalRing{};
        uint64_t initialWptrDw = 0;
        uint64_t initialRptrDw = 0;
        // Optional MMHUB VM-flush core sequence emitted ahead of IB + FENCE + TRAP + END.
        VmFlushConfig vmFlush{};
    };

    explicit UnifiedRingTransport(RingDevice &device) : device_(device) {}
    ~UnifiedRingTransport() override;

    int open(const Config &cfg);
    int close();
    // Marks the active VM page table dirty so the next submit emits a VM-flush prefix (no-op if
    // vmFlush.enabled is false).
    void invalidateVm(uint64_t newPageTableBase = 0);

    Buffer allocate(uint64_t size, uint32_t alignment) override;
    void release(const Buffer &b) override;
    void flushCpuWrites(const Buffer &buf, uint64_t off, uint64_t len) override;
    int submit(const uint32_t *ib, uint32_t dwords, uint32_t &seqOut) override;
    int isComplete(uint32_t seq) override;
    uint64_t nowMs() override;
    void sleepMs(uint32_t ms) override;

    bool isOpen() const { return open_; }
    int fault() const { return fault_; }
    uint64_t wptrDw() const { return wptrDw_; }
    uint64_t rptrDw() const { return rptrDw_; }
    uint32_t retiredSeq() const { return retiredSeq_; }
    uint32_t vmFlushesEmitted() const { return vmFlushesEmitted_; }
    size_t inFlightCount() const { return inFlight_.size(); }
    const Buffer &ringBuffer() const { return ringBuf_; }
    const Buffer &fenceBuffer() const { return fenceBuf_; }

private:
    struct InFlight {
        uint32_t seq = 0;
        Buffer ibBuf{};
        uint64_t endWptrDw = 0;
    };

    int reclaimRetired();
    int fail(int err);
    void flushRingRange(uint64_t startDw, uint32_t countDw);
    bool placeFrameWithOptionalVmFlush(uint64_t ibVa, uint32_t ibDw, uint32_t seq, bool emitVmFlush,
                                       uint32_t &submittedDwOut, uint64_t &nextWptrDwOut);

    RingDevice &device_;
    Config cfg_{};
    bool open_ = false;
    bool ownsRingBuf_ = false;
    bool vmFlushPending_ = false;
    int fault_ = 0;
    Buffer ringBuf_{};
    Buffer fenceBuf_{};
    uint64_t wptrDw_ = 0;
    uint64_t rptrDw_ = 0;
    uint32_t nextSeq_ = 1;
    uint32_t retiredSeq_ = 0;
    uint32_t vmFlushesEmitted_ = 0;
    std::deque<InFlight> inFlight_;
};

} // namespace phx_vcn
