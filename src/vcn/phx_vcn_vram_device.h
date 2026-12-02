//
//  phx_vcn_vram_device.h — RingDevice implementation over a VRAM aperture + VCN 4.0.2 MMIO
//  register backend (mirroring vcnboot's VRAM read/write + register read/write primitives).
//
//  Pure CPU over an abstract VramBackend; touches no IOKit, kext, or live hardware by itself.
//  A future authorized macOS runner can implement VramBackend via PhxBringup selectors or a
//  mapped VRAM aperture without changing anything in DecodeSession, UnifiedRingTransport, or the
//  H.264/HEVC decoders.
//
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vector>

#include "../amd/phx_vcn40.h"
#include "phx_vcn_ring_transport.h"

namespace phx_vcn {

class VramBackend {
public:
    virtual ~VramBackend() = default;

    // Reads `dwordCount` little-endian dwords starting at VRAM byte offset `vramByteOff` (4-byte aligned).
    virtual int readVramDwords(uint64_t vramByteOff, uint32_t *out, uint32_t dwordCount) = 0;

    // Writes `dwordCount` little-endian dwords starting at VRAM byte offset `vramByteOff` (4-byte aligned).
    virtual int writeVramDwords(uint64_t vramByteOff, const uint32_t *in, uint32_t dwordCount) = 0;

    // Optional host-data-path flush after VRAM writes and before UVD_RB_WPTR publish.
    virtual int flushHdp() { return 0; }

    // Reads/writes an absolute GPU MMIO dword register index (e.g. phx_vcn40::reg1(kUvdRbWptr)).
    virtual int readReg32(uint32_t regIndex, uint32_t &valueOut) = 0;
    virtual int writeReg32(uint32_t regIndex, uint32_t value) = 0;

    virtual uint64_t nowMs() = 0;
    virtual void sleepMs(uint32_t ms) = 0;
};

class VramRingDevice final : public RingDevice {
public:
    struct Config {
        uint64_t fbMcBase = 0;           // GPU MC address of VRAM offset 0 (phx-fb-mc-base)
        uint64_t arenaVramOffset = 0;    // start byte offset of allocator pool inside VRAM (4 KiB aligned)
        uint64_t arenaBytes = 0;         // size of allocator pool in bytes (4 KiB aligned, > 0)
        // Optional pre-existing VCN ring window (outside [arenaVramOffset, arenaVramOffset + arenaBytes)).
        uint64_t ringVramOffset = 0;
        uint32_t ringDw = 0;
        uint32_t wptrRegIndex = phx_vcn40::reg1(phx_vcn40::kUvdRbWptr);
        uint32_t rptrRegIndex = phx_vcn40::reg1(phx_vcn40::kUvdRbRptr);
        // VCN 4.0.2 UVD_RB_WPTR wraps modulo ringDw when true, or holds monotonic dword count when false.
        bool wrapWptrToRing = true;
        // When false, allocate() still zero-initializes CPU shadow memory (and callers that require
        // zeroed VRAM still call flushCpuWrites()), avoiding multi-megabyte dword-by-dword VRAM
        // zero fills on large DPB/target video surfaces.
        bool zeroVramOnAllocate = true;
    };

    explicit VramRingDevice(VramBackend &backend) : backend_(backend) {}
    ~VramRingDevice() override = default;

    int open(const Config &cfg);
    int close();

    // Returns the external ring buffer descriptor when Config::ringDw != 0 (for
    // UnifiedRingTransport::Config::externalRing). Handle is 0 if no external ring was configured.
    Transport::Buffer externalRingBuffer() const;

    // Copies decoded output bytes back from VRAM into the buffer's CPU shadow [off, off + len).
    int readBackBuffer(const Transport::Buffer &buf, uint64_t off, uint64_t len);

    // Reads UVD_RB_RPTR from the backend.
    int readRptr(uint32_t &rptrOut);

    // RingDevice interface
    Transport::Buffer allocate(uint64_t size, uint32_t alignment) override;
    void release(const Transport::Buffer &buf) override;
    void flushCpuWrites(const Transport::Buffer &buf, uint64_t off, uint64_t len) override;
    int writeWptr(uint64_t wptrDw) override;
    int readFence32(const Transport::Buffer &fenceBuf, uint64_t offset, uint32_t &valueOut) override;
    uint64_t nowMs() override;
    void sleepMs(uint32_t ms) override;

    bool isOpen() const { return open_; }
    int lastIoError() const { return lastIoError_; }
    size_t liveAllocationCount() const;
    uint64_t allocatedBytes() const;
    uint64_t freeBytes() const;

private:
    struct FreeExtent {
        uint64_t offset = 0;
        uint64_t size = 0;
    };

    struct Allocation {
        uint32_t handle = 0;
        uint64_t vramOffset = 0;
        uint64_t size = 0;
        uint64_t va = 0;
        bool live = false;
        bool isExternalRing = false;
        std::vector<uint8_t> shadow;
    };

    Allocation *findAllocation(uint32_t handle);
    void returnExtent(uint64_t offset, uint64_t size);

    VramBackend &backend_;
    Config cfg_{};
    bool open_ = false;
    int lastIoError_ = 0;
    uint32_t nextHandle_ = 1;
    uint32_t externalRingHandle_ = 0;
    std::vector<FreeExtent> freeList_;
    std::vector<Allocation *> allocs_;
};

} // namespace phx_vcn
