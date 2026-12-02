//
//  test_phx_vcn_vram_device.cpp — unit & integration tests for:
//    - VramRingDevice free-list VRAM arena allocator, coalescing, alignment, readBackBuffer, HDP flush,
//      and UVD_RB_WPTR/RPTR register publishing
//    - UnifiedRingTransport external ring attachment + MMHUB VM-flush prefix emission & invalidation
//    - Unified VideoDecoder (H.264 & HEVC Main10) running end to end over VramRingDevice against a
//      simulated VCN 4.0.2 VRAM + MMIO register file.
//
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "vcn/phx_vcn_vram_device.h"
#include "vcn/phx_video_decoder.h"

using namespace phx_vcn;
using namespace phx_vcn_msg;

namespace {

struct BitWriter {
    std::vector<uint8_t> bytes;
    uint8_t cur = 0;
    uint32_t bits = 0;

    void bit(uint32_t v) {
        cur = static_cast<uint8_t>((cur << 1) | (v & 1u));
        if (++bits == 8) {
            bytes.push_back(cur);
            cur = 0;
            bits = 0;
        }
    }
    void u(uint32_t v, uint32_t n) {
        for (uint32_t i = n; i-- > 0;)
            bit((v >> i) & 1u);
    }
    void ue(uint32_t v) {
        const uint32_t code = v + 1u;
        uint32_t len = 0;
        for (uint32_t tmp = code; tmp > 1u; tmp >>= 1)
            len++;
        for (uint32_t i = 0; i < len; i++)
            bit(0);
        u(code, len + 1u);
    }
    void se(int32_t v) {
        const uint32_t mapped = (v <= 0) ? static_cast<uint32_t>(-2 * v) : static_cast<uint32_t>(2 * v - 1);
        ue(mapped);
    }
    void trailingBits() {
        bit(1);
        while (bits != 0)
            bit(0);
    }
};

std::vector<uint8_t> rbspWithEmulation(const std::vector<uint8_t> &rbsp) {
    std::vector<uint8_t> out;
    uint32_t zeros = 0;
    for (uint8_t byte : rbsp) {
        if (zeros == 2 && byte <= 3) {
            out.push_back(0x03);
            zeros = 0;
        }
        out.push_back(byte);
        zeros = (byte == 0) ? (zeros + 1u) : 0u;
    }
    return out;
}

void appendAnnexB(std::vector<uint8_t> &dst, const std::vector<uint8_t> &nal) {
    dst.push_back(0x00);
    dst.push_back(0x00);
    dst.push_back(0x00);
    dst.push_back(0x01);
    dst.insert(dst.end(), nal.begin(), nal.end());
}

// Minimal H.264 stream (320x240, IDR + P).
std::vector<uint8_t> buildH264Stream() {
    std::vector<uint8_t> stream;
    // SPS
    {
        BitWriter w;
        w.u(100, 8); w.u(0, 8); w.u(31, 8);
        w.ue(0); w.ue(1); w.ue(0); w.ue(0); w.bit(0); w.bit(0);
        w.ue(0); w.ue(0); w.ue(0);   // log2MaxFrameNum=4, pocType=0, log2MaxPocLsb=4
        w.ue(2); w.bit(0);           // maxNumRefFrames=2
        w.ue(19); w.ue(14);          // 320x240
        w.bit(1); w.bit(1); w.bit(0); w.bit(0);
        w.trailingBits();
        std::vector<uint8_t> nal = {0x67};
        const auto ebsp = rbspWithEmulation(w.bytes);
        nal.insert(nal.end(), ebsp.begin(), ebsp.end());
        appendAnnexB(stream, nal);
    }
    // PPS
    {
        BitWriter w;
        w.ue(0); w.ue(0); w.bit(1); w.bit(0); w.ue(0);
        w.ue(1); w.ue(0); w.bit(0); w.u(0, 2);
        w.se(0); w.se(0); w.se(0);
        w.bit(1); w.bit(0); w.bit(0);
        w.trailingBits();
        std::vector<uint8_t> nal = {0x68};
        const auto ebsp = rbspWithEmulation(w.bytes);
        nal.insert(nal.end(), ebsp.begin(), ebsp.end());
        appendAnnexB(stream, nal);
    }
    // IDR (frame_num=0, poc=0)
    {
        BitWriter w;
        w.ue(0); w.ue(2); w.ue(0); w.u(0, 4); w.ue(0); w.u(0, 4);
        w.bit(0); w.bit(0);
        w.trailingBits();
        std::vector<uint8_t> nal = {0x65};
        const auto ebsp = rbspWithEmulation(w.bytes);
        nal.insert(nal.end(), ebsp.begin(), ebsp.end());
        appendAnnexB(stream, nal);
    }
    // P (frame_num=1, poc=2)
    {
        BitWriter w;
        w.ue(0); w.ue(0); w.ue(0); w.u(1, 4); w.u(2, 4);
        w.bit(0); w.bit(0); w.bit(0);
        w.trailingBits();
        std::vector<uint8_t> nal = {0x41};
        const auto ebsp = rbspWithEmulation(w.bytes);
        nal.insert(nal.end(), ebsp.begin(), ebsp.end());
        appendAnnexB(stream, nal);
    }
    return stream;
}

// Minimal HEVC Main10 stream (320x256 cropped to 320x240, IDR + P).
std::vector<uint8_t> buildHevc10Stream() {
    std::vector<uint8_t> stream;
    auto emitHevc = [&](uint8_t nalType, const std::vector<uint8_t> &rbsp) {
        std::vector<uint8_t> nal;
        nal.push_back(static_cast<uint8_t>((nalType & 0x3fu) << 1));
        nal.push_back(0x01);
        const auto ebsp = rbspWithEmulation(rbsp);
        nal.insert(nal.end(), ebsp.begin(), ebsp.end());
        appendAnnexB(stream, nal);
    };
    // SPS
    {
        BitWriter w;
        w.u(0, 4); w.u(0, 3); w.bit(1);
        w.u(0, 2); w.bit(0); w.u(2, 5); w.u(0x60000000u, 32); w.u(0, 32); w.u(0, 16); w.u(93, 8);
        w.ue(0); w.ue(1); w.ue(320); w.ue(256);
        w.bit(1); w.ue(0); w.ue(0); w.ue(0); w.ue(8);   // crop 16 rows -> 240
        w.ue(2); w.ue(2); w.ue(4);                      // 10-bit, MaxPocLsb=256
        w.bit(0); w.ue(2); w.ue(0); w.ue(0);
        w.ue(0); w.ue(3); w.ue(0); w.ue(3); w.ue(2); w.ue(2);
        w.bit(0); w.bit(1); w.bit(1); w.bit(0);
        w.ue(1); w.ue(1); w.ue(0); w.ue(0); w.bit(1);   // RPS[0]: S0={-1}
        w.bit(0); w.bit(1); w.bit(1); w.bit(0); w.bit(0);
        w.trailingBits();
        emitHevc(33, w.bytes);
    }
    // PPS
    {
        BitWriter w;
        w.ue(0); w.ue(0); w.bit(0); w.bit(0); w.u(0, 3); w.bit(0); w.bit(0);
        w.ue(0); w.ue(0); w.se(0); w.bit(0); w.bit(0); w.bit(0);
        w.se(0); w.se(0); w.bit(0); w.bit(0); w.bit(0); w.bit(0);
        w.bit(0); w.bit(0); w.bit(1); w.bit(0); w.bit(0); w.bit(0);
        w.ue(0); w.bit(0); w.bit(0);
        w.trailingBits();
        emitHevc(34, w.bytes);
    }
    // IDR (POC 0)
    {
        BitWriter w;
        w.bit(1); w.bit(0); w.ue(0); w.ue(2);
        w.trailingBits();
        emitHevc(19, w.bytes);
    }
    // P (POC 1)
    {
        BitWriter w;
        w.bit(1); w.ue(0); w.ue(1); w.u(1, 8); w.bit(1);
        w.trailingBits();
        emitHevc(1, w.bytes);
    }
    return stream;
}

// Simulated VCN 4.0.2 VRAM + MMIO backend mirroring vcnboot's primitives.
class FakeVcnVramBackend final : public VramBackend {
public:
    static constexpr uint64_t kFbMcBase = 0x8000000000ull;
    static constexpr uint64_t kRingVramOff = 0x00000000ull;
    static constexpr uint32_t kRingDw = 256u;
    static constexpr uint64_t kArenaVramOff = 0x00010000ull;
    static constexpr uint64_t kArenaBytes = 16ull << 20;   // 16 MiB

    FakeVcnVramBackend() : vram_(static_cast<size_t>(kArenaVramOff + kArenaBytes), 0) {}

    int readVramDwords(uint64_t vramByteOff, uint32_t *out, uint32_t dwordCount) override {
        if (failVramIo_ != 0)
            return failVramIo_;
        if ((vramByteOff & 3u) != 0 || !out || dwordCount == 0 || dwordCount > 256u)
            return -EINVAL;
        const uint64_t bytes = static_cast<uint64_t>(dwordCount) * 4u;
        if (vramByteOff > vram_.size() || bytes > vram_.size() - vramByteOff)
            return -EFAULT;
        memcpy(out, vram_.data() + vramByteOff, static_cast<size_t>(bytes));
        return 0;
    }

    int writeVramDwords(uint64_t vramByteOff, const uint32_t *in, uint32_t dwordCount) override {
        if (failVramIo_ != 0)
            return failVramIo_;
        if ((vramByteOff & 3u) != 0 || !in || dwordCount == 0 || dwordCount > 256u)
            return -EINVAL;
        const uint64_t bytes = static_cast<uint64_t>(dwordCount) * 4u;
        if (vramByteOff > vram_.size() || bytes > vram_.size() - vramByteOff)
            return -EFAULT;
        memcpy(vram_.data() + vramByteOff, in, static_cast<size_t>(bytes));
        return 0;
    }

    int flushHdp() override {
        hdpFlushes_++;
        return 0;
    }

    int readReg32(uint32_t regIndex, uint32_t &valueOut) override {
        if (regIndex == phx_vcn40::reg1(phx_vcn40::kUvdRbRptr)) {
            valueOut = rptr_;
            return 0;
        }
        if (regIndex == phx_vcn40::reg1(phx_vcn40::kUvdRbWptr)) {
            valueOut = wptr_;
            return 0;
        }
        return -EINVAL;
    }

    int writeReg32(uint32_t regIndex, uint32_t value) override {
        if (regIndex != phx_vcn40::reg1(phx_vcn40::kUvdRbWptr))
            return -EINVAL;
        assert(value < kRingDw && (value & (kUnifiedAlignDwords - 1u)) == 0);
        wptr_ = value;
        executeRing();
        return 0;
    }

    uint64_t nowMs() override { return nowMs_; }
    void sleepMs(uint32_t ms) override { nowMs_ += ms; }

    void setInitialRingPos(uint32_t dw) {
        rptr_ = dw;
        wptr_ = dw;
    }
    void setFailVramIo(int err) { failVramIo_ = err; }
    uint32_t hdpFlushes() const { return hdpFlushes_; }
    uint32_t vmFlushesObserved() const { return vmFlushesObserved_; }
    uint64_t lastFlushedPtBase() const { return lastFlushedPtBase_; }
    uint32_t ibsExecuted() const { return ibsExecuted_; }
    uint32_t lastDecodeStreamType() const { return lastDecodeStreamType_; }
    uint32_t signaturesVerified() const { return signaturesVerified_; }
    uint32_t lastObservedVmid() const { return lastObservedVmid_; }
    void setExpectVmid(uint32_t vmid) { expectVmid_ = vmid; }

private:
    uint32_t ringWord(uint32_t idx) const {
        uint32_t v = 0;
        memcpy(&v, vram_.data() + kRingVramOff + static_cast<size_t>(idx & (kRingDw - 1u)) * 4u, 4);
        return v;
    }

    uint8_t *mcToPtr(uint64_t mc, size_t len) {
        if (mc < kFbMcBase)
            return nullptr;
        const uint64_t off = mc - kFbMcBase;
        if (off > vram_.size() || len > vram_.size() - off)
            return nullptr;
        return vram_.data() + off;
    }

    void executeRing() {
        while (rptr_ != wptr_) {
            const uint32_t op = ringWord(rptr_);
            if (op == kUnifiedNoop) {
                rptr_ = (rptr_ + 1u) & (kRingDw - 1u);
                continue;
            }
            if (op == kUnifiedRegWait) {
                // Verify 24-dword MMHUB VM-flush core sequence:
                // REG_WAIT(sem) + REG_WRITE(ptLo) + REG_WRITE(ptHi) + REG_WRITE(req) + REG_WAIT(ack)
                // + REG_WRITE(sem=0) + REG_WAIT(ptLo)
                assert(ringWord(rptr_ + 4) == kUnifiedRegWrite);
                const uint32_t ptLo = ringWord(rptr_ + 6);
                assert(ringWord(rptr_ + 7) == kUnifiedRegWrite);
                const uint32_t ptHi = ringWord(rptr_ + 9);
                assert(ringWord(rptr_ + 10) == kUnifiedRegWrite);
                assert(ringWord(rptr_ + 13) == kUnifiedRegWait);
                assert(ringWord(rptr_ + 17) == kUnifiedRegWrite);
                assert(ringWord(rptr_ + 20) == kUnifiedRegWait);
                lastFlushedPtBase_ = (static_cast<uint64_t>(ptHi) << 32) | ptLo;
                vmFlushesObserved_++;
                rptr_ = (rptr_ + 24u) & (kRingDw - 1u);
                continue;
            }
            if (op == kUnifiedIndirectBuffer) {
                const uint32_t vmid = ringWord(rptr_ + 1);
                const uint64_t ibMc = static_cast<uint64_t>(ringWord(rptr_ + 2)) |
                                      (static_cast<uint64_t>(ringWord(rptr_ + 3)) << 32);
                const uint32_t ibDw = ringWord(rptr_ + 4);
                assert(vmid == expectVmid_);
                lastObservedVmid_ = vmid;
                inspectAndStampIb(ibMc, ibDw);
                ibsExecuted_++;
                rptr_ = (rptr_ + 5u) & (kRingDw - 1u);
                continue;
            }
            if (op == kUnifiedFence) {
                const uint64_t fenceMc = static_cast<uint64_t>(ringWord(rptr_ + 1)) |
                                         (static_cast<uint64_t>(ringWord(rptr_ + 2)) << 32);
                const uint32_t seq = ringWord(rptr_ + 3);
                uint8_t *dst = mcToPtr(fenceMc, 4);
                assert(dst != nullptr);
                memcpy(dst, &seq, 4);
                rptr_ = (rptr_ + 4u) & (kRingDw - 1u);
                continue;
            }
            if (op == kUnifiedTrap || op == kUnifiedEnd) {
                rptr_ = (rptr_ + 1u) & (kRingDw - 1u);
                continue;
            }
            assert(false && "unexpected VCN ring opcode");
        }
    }

    void inspectAndStampIb(uint64_t ibMc, uint32_t ibDw) {
        const uint8_t *ibBytes = mcToPtr(ibMc, static_cast<size_t>(ibDw) * 4u);
        assert(ibBytes != nullptr);
        const uint32_t *ib = reinterpret_cast<const uint32_t *>(ibBytes);
        uint32_t base = 0;
        if (ibDw >= 4 && ib[0] == kSignatureSize && ib[1] == kSignature) {
            const uint32_t expectedChecksum = ib[2];
            const uint32_t packDw = ib[3];
            assert(packDw + 4u == ibDw);
            uint32_t sum = 0;
            for (uint32_t i = 0; i < packDw; i++)
                sum += ib[4u + i];
            assert(sum == expectedChecksum);
            signaturesVerified_++;
            base = 4u;
        }
        assert(ib[base + 0] == kEngineInfoSize && ib[base + 1] == kEngineInfo && ib[base + 2] == kEngineTypeDecode);
        assert(ib[base + 3] == (ibDw - base) * 4u);
        assert(ib[base + 5] == kIbParamDecodeBuffer);
        DecodeBuffer db{};
        memcpy(&db, &ib[base + 6], sizeof(db));

        const uint64_t msgMc = (static_cast<uint64_t>(db.msgBufferAddressHi) << 32) | db.msgBufferAddressLo;
        const uint8_t *msgPtr = mcToPtr(msgMc, sizeof(MessageHeader));
        assert(msgPtr != nullptr);
        MessageHeader hdr{};
        memcpy(&hdr, msgPtr, sizeof(hdr));
        if (hdr.msgType == kMsgDecode) {
            const uint8_t *decPtr = mcToPtr(msgMc + embeddedDecodeOffset(), sizeof(MessageDecode));
            assert(decPtr != nullptr);
            MessageDecode md{};
            memcpy(&md, decPtr, sizeof(md));
            lastDecodeStreamType_ = md.streamType;
            // Simulate VCN DMA writing deterministic luma marker bytes into target VRAM.
            const uint64_t dstMc = (static_cast<uint64_t>(db.targetBufferAddressHi) << 32) | db.targetBufferAddressLo;
            uint8_t *dst = mcToPtr(dstMc, 16);
            assert(dst != nullptr);
            dst[0] = 0x5Au;
            dst[1] = static_cast<uint8_t>(ibsExecuted_ & 0xffu);
            dst[2] = static_cast<uint8_t>(md.streamType & 0xffu);
            dst[3] = 0xA5u;
        }
    }

    std::vector<uint8_t> vram_;
    uint32_t rptr_ = 0;
    uint32_t wptr_ = 0;
    uint64_t nowMs_ = 0;
    int failVramIo_ = 0;
    uint32_t hdpFlushes_ = 0;
    uint32_t vmFlushesObserved_ = 0;
    uint64_t lastFlushedPtBase_ = 0;
    uint32_t ibsExecuted_ = 0;
    uint32_t lastDecodeStreamType_ = 0;
    uint32_t signaturesVerified_ = 0;
    uint32_t expectVmid_ = 8u;
    uint32_t lastObservedVmid_ = 0xffffffffu;
};

void testArenaCoalescingAndRefusals() {
    FakeVcnVramBackend backend;
    VramRingDevice dev(backend);
    VramRingDevice::Config cfg{};
    cfg.fbMcBase = FakeVcnVramBackend::kFbMcBase;
    cfg.arenaVramOffset = FakeVcnVramBackend::kArenaVramOff;
    cfg.arenaBytes = 64u * 1024u;
    cfg.ringVramOffset = FakeVcnVramBackend::kRingVramOff;
    cfg.ringDw = FakeVcnVramBackend::kRingDw;
    assert(dev.open(cfg) == 0);
    assert(dev.freeBytes() == 64u * 1024u);
    assert(dev.liveAllocationCount() == 0);

    auto a = dev.allocate(16u * 1024u, 4096);
    auto b = dev.allocate(16u * 1024u, 4096);
    auto c = dev.allocate(16u * 1024u, 4096);
    assert(a.handle != 0 && b.handle != 0 && c.handle != 0);
    assert((a.va & 4095u) == 0 && (b.va & 4095u) == 0 && (c.va & 4095u) == 0);
    assert(dev.liveAllocationCount() == 3);
    assert(dev.allocatedBytes() == 48u * 1024u);
    assert(dev.freeBytes() == 16u * 1024u);
    // Cannot close while buffers remain live.
    assert(dev.close() == -EBUSY);

    // Release middle, then first, then third -> must coalesce back to one 64 KiB block.
    dev.release(b);
    dev.release(a);
    dev.release(c);
    assert(dev.freeBytes() == 64u * 1024u);
    auto full = dev.allocate(64u * 1024u, 4096);
    assert(full.handle != 0);
    assert(dev.freeBytes() == 0);
    // Oversized / empty allocation refused.
    assert(dev.allocate(256, 256).handle == 0);
    dev.release(full);
    assert(dev.close() == 0);

    // Overlapping ring and arena must be refused on open.
    VramRingDevice::Config bad = cfg;
    bad.ringVramOffset = cfg.arenaVramOffset;
    assert(dev.open(bad) == -EINVAL);
}

void testExternalRingVmFlushAndUnifiedVideoDecoder() {
    FakeVcnVramBackend backend;
    // Pretend vcnboot ringtest already advanced the ring to dword 64.
    backend.setInitialRingPos(64);

    VramRingDevice vramDev(backend);
    VramRingDevice::Config dcfg{};
    dcfg.fbMcBase = FakeVcnVramBackend::kFbMcBase;
    dcfg.arenaVramOffset = FakeVcnVramBackend::kArenaVramOff;
    dcfg.arenaBytes = FakeVcnVramBackend::kArenaBytes;
    dcfg.ringVramOffset = FakeVcnVramBackend::kRingVramOff;
    dcfg.ringDw = FakeVcnVramBackend::kRingDw;
    assert(vramDev.open(dcfg) == 0);

    UnifiedRingTransport transport(vramDev);
    UnifiedRingTransport::Config rcfg{};
    rcfg.ringDw = FakeVcnVramBackend::kRingDw;
    rcfg.vmid = 8;
    rcfg.maxInFlight = 4;
    rcfg.externalRing = vramDev.externalRingBuffer();
    rcfg.initialWptrDw = 64;
    rcfg.initialRptrDw = 64;
    rcfg.vmFlush.enabled = true;
    rcfg.vmFlush.flushEverySubmit = false;
    rcfg.vmFlush.pageTableBase = 0x8004000000ull;
    // MMHUB 3.0.1 ENG16 register indexes (from phx_dcn_zerocopy.h) + VMID8 PT base regs.
    rcfg.vmFlush.invSemRegIndex = 0x1a761u;
    rcfg.vmFlush.ptBaseLoRegIndex = 0x1a700u;
    rcfg.vmFlush.ptBaseHiRegIndex = 0x1a701u;
    rcfg.vmFlush.invReqRegIndex = 0x1a773u;
    rcfg.vmFlush.invAckRegIndex = 0x1a785u;
    rcfg.vmFlush.invRequestValue = 0x00f80100u;
    assert(transport.open(rcfg) == 0);

    // 1) Decode H.264 stream through unified VideoDecoder -> DecodeSession -> UnifiedRingTransport -> VramRingDevice.
    {
        VideoDecoder::Config vcfg{};
        vcfg.codec = Codec::H264;
        vcfg.streamHandle = 0x10;
        vcfg.lowLatency = true;
        uint32_t outCount = 0;
        VideoDecoder dec(transport, vcfg, [&](const VideoFrame &vf) {
            assert(vf.codec == Codec::H264);
            assert(vf.format == PixelFormat::Nv12);
            assert(vf.frame.crop.width == 320 && vf.frame.crop.height == 240);
            outCount++;
        });
        const auto h264 = buildH264Stream();
        assert(dec.feedAnnexB(h264.data(), h264.size()) == 0);
        assert(dec.flush() == 0);
        assert(outCount == 2);
        assert(dec.close() == 0);
    }
    // Initial submit emitted 1 VM flush; subsequent submits skipped until invalidateVm().
    assert(transport.vmFlushesEmitted() == 1);
    assert(backend.vmFlushesObserved() == 1);
    assert(backend.lastFlushedPtBase() == 0x8004000000ull);
    assert(backend.lastDecodeStreamType() == kCodecH264Perf);

    // 2) Trigger explicit VM invalidation with updated PT base, then decode HEVC Main10 -> P010
    //    and read back VCN-written VRAM bytes via VramRingDevice::readBackBuffer().
    transport.invalidateVm(0x8005000000ull);
    {
        VideoDecoder::Config vcfg{};
        vcfg.codec = Codec::Hevc;
        vcfg.streamHandle = 0x20;
        vcfg.preferP010For10Bit = true;
        VideoDecoder dec(transport, vcfg);
        const auto hevc10 = buildHevc10Stream();
        assert(dec.feedAnnexB(hevc10.data(), hevc10.size()) == 0);
        assert(dec.flush() == 0);
        assert(dec.pixelFormat() == PixelFormat::P010);

        VideoFrame vf{};
        uint32_t popped = 0;
        while (dec.popFrame(vf)) {
            assert(vf.codec == Codec::Hevc);
            assert(vf.format == PixelFormat::P010);
            assert(vf.frame.crop.width == 320 && vf.frame.crop.height == 240);
            // Verify VRAM DMA output matches simulated VCN stamp.
            uint32_t word = 0;
            assert(backend.readVramDwords(vf.frame.surface.lumaVa - FakeVcnVramBackend::kFbMcBase, &word, 1) == 0);
            assert((word & 0xffu) == 0x5Au);
            assert(((word >> 16) & 0xffu) == kCodecH265);
            assert(((word >> 24) & 0xffu) == 0xA5u);
            assert(dec.releaseFrame(vf.frame.slotIndex));
            popped++;
        }
        assert(popped == 2);
        assert(dec.close() == 0);
    }

    assert(transport.vmFlushesEmitted() == 2);
    assert(backend.vmFlushesObserved() == 2);
    assert(backend.lastFlushedPtBase() == 0x8005000000ull);
    assert(backend.lastDecodeStreamType() == kCodecH265);
    // 2 Create + 4 Decode = 6 IBs; HDP flushed before every WPTR publish.
    assert(backend.ibsExecuted() == 6);
    assert(backend.hdpFlushes() == 6);
    uint32_t hwRptr = 0;
    assert(vramDev.readRptr(hwRptr) == 0);
    assert(hwRptr == (transport.wptrDw() & (FakeVcnVramBackend::kRingDw - 1u)));

    assert(transport.close() == 0);
    assert(vramDev.liveAllocationCount() == 0);
    assert(vramDev.freeBytes() == FakeVcnVramBackend::kArenaBytes);
    assert(vramDev.close() == 0);
}

void testReadBackBufferAndIoFailureRefusal() {
    FakeVcnVramBackend backend;
    VramRingDevice dev(backend);
    VramRingDevice::Config cfg{};
    cfg.fbMcBase = FakeVcnVramBackend::kFbMcBase;
    cfg.arenaVramOffset = FakeVcnVramBackend::kArenaVramOff;
    cfg.arenaBytes = 64u * 1024u;
    assert(dev.open(cfg) == 0);

    auto buf = dev.allocate(4096, 256);
    assert(buf.handle != 0);
    const uint32_t pattern[4] = {0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u};
    assert(backend.writeVramDwords(buf.va - FakeVcnVramBackend::kFbMcBase, pattern, 4) == 0);
    assert(dev.readBackBuffer(buf, 0, 16) == 0);
    uint32_t readback[4] = {};
    memcpy(readback, buf.cpu, 16);
    assert(memcmp(readback, pattern, 16) == 0);

    // Backend I/O failure propagates cleanly to writeWptr and refuses allocation.
    backend.setFailVramIo(-EIO);
    assert(dev.allocate(4096, 256).handle == 0);
    assert(dev.lastIoError() == -EIO);
    assert(dev.writeWptr(64) == -EIO);
    backend.setFailVramIo(0);
    dev.release(buf);
    assert(dev.close() == 0);
}

void testSignatureAndVmid0Bringup() {
    FakeVcnVramBackend backend;
    backend.setExpectVmid(0u);
    VramRingDevice vramDev(backend);
    VramRingDevice::Config devCfg{};
    devCfg.fbMcBase = FakeVcnVramBackend::kFbMcBase;
    devCfg.arenaVramOffset = FakeVcnVramBackend::kArenaVramOff;
    devCfg.arenaBytes = FakeVcnVramBackend::kArenaBytes;
    devCfg.ringVramOffset = FakeVcnVramBackend::kRingVramOff;
    devCfg.ringDw = FakeVcnVramBackend::kRingDw;
    assert(vramDev.open(devCfg) == 0);

    UnifiedRingTransport transport(vramDev);
    {
        UnifiedRingTransport::Config bad{};
        bad.ringDw = FakeVcnVramBackend::kRingDw;
        bad.vmid = 0u;
        bad.externalRing = vramDev.externalRingBuffer();
        assert(transport.open(bad) == -EINVAL);
    }
    {
        UnifiedRingTransport::Config bad{};
        bad.ringDw = FakeVcnVramBackend::kRingDw;
        bad.vmid = 0u;
        bad.allowVmid0Bringup = true;
        bad.externalRing = vramDev.externalRingBuffer();
        bad.vmFlush.enabled = true;
        bad.vmFlush.pageTableBase = 0x8004000000ull;
        bad.vmFlush.invSemRegIndex = 0x100u;
        bad.vmFlush.ptBaseLoRegIndex = 0x104u;
        bad.vmFlush.ptBaseHiRegIndex = 0x108u;
        bad.vmFlush.invReqRegIndex = 0x10cu;
        bad.vmFlush.invAckRegIndex = 0x110u;
        bad.vmFlush.invRequestValue = 0x101u;
        assert(transport.open(bad) == -EINVAL);
    }

    UnifiedRingTransport::Config tCfg{};
    tCfg.ringDw = FakeVcnVramBackend::kRingDw;
    tCfg.vmid = 0u;
    tCfg.allowVmid0Bringup = true;
    tCfg.prependSignature = true;
    tCfg.externalRing = vramDev.externalRingBuffer();
    assert(transport.open(tCfg) == 0);

    VideoDecoder::Config dCfg{};
    dCfg.codec = Codec::H264;
    dCfg.streamHandle = 0x2001u;
    dCfg.lowLatency = true;
    VideoDecoder dec(transport, dCfg);
    const auto stream = buildH264Stream();
    assert(dec.feedAnnexB(stream.data(), stream.size()) == 0);
    assert(dec.flush() == 0);

    uint32_t popped = 0;
    VideoFrame vf{};
    while (dec.popFrame(vf)) {
        assert(dec.releaseFrame(vf.frame.slotIndex));
        popped++;
    }
    assert(popped == 2u);
    assert(dec.close() == 0);

    assert(backend.ibsExecuted() == 3u);
    assert(backend.signaturesVerified() == 3u);
    assert(backend.lastObservedVmid() == 0u);
    assert(transport.close() == 0);
    assert(vramDev.close() == 0);
}

} // namespace

int main() {
    testArenaCoalescingAndRefusals();
    testExternalRingVmFlushAndUnifiedVideoDecoder();
    testReadBackBufferAndIoFailureRefusal();
    testSignatureAndVmid0Bringup();
    printf("test_phx_vcn_vram_device: all checks passed\n");
    return 0;
}
