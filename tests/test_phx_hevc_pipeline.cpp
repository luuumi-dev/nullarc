//
//  test_phx_hevc_pipeline.cpp — end-to-end CPU integration tests for:
//    Annex-B / hvcC HEVC -> HevcParser -> phx_hevc_vcn -> HevcDecoder ->
//    DecodeSession -> UnifiedRingTransport -> PhxVcnQueue unified ring frames.
//
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "vcn/phx_bitstream.h"
#include "vcn/phx_hevc_decoder.h"
#include "vcn/phx_vcn_ring_transport.h"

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

std::vector<uint8_t> rbspToHevcNal(uint8_t nalType, const std::vector<uint8_t> &rbsp,
                                   uint8_t temporalIdPlus1 = 1) {
    std::vector<uint8_t> out;
    out.push_back(static_cast<uint8_t>((nalType & 0x3fu) << 1));
    out.push_back(temporalIdPlus1 & 0x07u);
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

void appendHvcc(std::vector<uint8_t> &dst, const std::vector<uint8_t> &nal) {
    const uint32_t sz = static_cast<uint32_t>(nal.size());
    dst.push_back(static_cast<uint8_t>((sz >> 24) & 0xffu));
    dst.push_back(static_cast<uint8_t>((sz >> 16) & 0xffu));
    dst.push_back(static_cast<uint8_t>((sz >> 8) & 0xffu));
    dst.push_back(static_cast<uint8_t>(sz & 0xffu));
    dst.insert(dst.end(), nal.begin(), nal.end());
}

void writePtl(BitWriter &w, uint8_t profileIdc, uint8_t levelIdc) {
    w.u(0, 2);
    w.bit(0);
    w.u(profileIdc, 5);
    w.u(0x60000000u, 32);
    w.u(0, 32);
    w.u(0, 16);
    w.u(levelIdc, 8);
}

std::vector<uint8_t> makeVps(bool tenBit) {
    BitWriter w;
    w.u(0, 4); w.u(3, 2); w.u(0, 6); w.u(0, 3); w.bit(1); w.u(0xffffu, 16);
    writePtl(w, tenBit ? 2u : 1u, 120);
    w.bit(0); w.ue(4); w.ue(2); w.ue(0);
    w.u(0, 6); w.ue(0); w.bit(0); w.bit(0);
    w.trailingBits();
    return rbspToHevcNal(32, w.bytes);
}

std::vector<uint8_t> makeSps(uint32_t width, uint32_t height, uint32_t cropBottom, bool tenBit) {
    BitWriter w;
    w.u(0, 4); w.u(0, 3); w.bit(1);
    writePtl(w, tenBit ? 2u : 1u, 120);
    w.ue(0);   // sps_id
    w.ue(1);   // 4:2:0
    w.ue(width);
    w.ue(height);
    w.bit(cropBottom > 0 ? 1u : 0u);
    if (cropBottom > 0) {
        w.ue(0); w.ue(0); w.ue(0); w.ue(cropBottom);
    }
    w.ue(tenBit ? 2u : 0u);
    w.ue(tenBit ? 2u : 0u);
    w.ue(4);   // log2_max_poc_lsb_minus4 = 4 (MaxPocLsb = 256)
    w.bit(0);
    w.ue(4);   // max_dec_pic_buffering_minus1 = 4 (5 DPB refs)
    w.ue(2);   // max_num_reorder_pics = 2
    w.ue(0);
    w.ue(0); w.ue(3);   // min CB 8, CTB 64
    w.ue(0); w.ue(3);   // min TB 4, max TB 32
    w.ue(2); w.ue(2);
    w.bit(1); w.bit(0); // scaling_list_enabled=1, sps_scaling_list_data_present=0 (default tables)
    w.bit(1); w.bit(1); w.bit(0);
    // 2 short-term RPS sets:
    // [0]: S0 = {-2}, S1 = {} (P-frame)
    // [1]: S0 = {-1}, S1 = {+1} (B-frame)
    w.ue(2);
    w.ue(1); w.ue(0); w.ue(1); w.bit(1);
    w.bit(0); w.ue(1); w.ue(1); w.ue(0); w.bit(1); w.ue(0); w.bit(1);
    w.bit(0);   // long_term_ref_pics_present_flag
    w.bit(1); w.bit(1); w.bit(0); w.bit(0);
    w.trailingBits();
    return rbspToHevcNal(33, w.bytes);
}

std::vector<uint8_t> makePps() {
    BitWriter w;
    w.ue(0); w.ue(0);
    w.bit(1); w.bit(0); w.u(0, 3); w.bit(1); w.bit(0);
    w.ue(2); w.ue(1); w.se(-2);
    w.bit(0); w.bit(1); w.bit(1); w.ue(1);
    w.se(-1); w.se(1);
    w.bit(0); w.bit(0); w.bit(0); w.bit(0);
    w.bit(0); w.bit(0);   // tiles=0, wpp=0
    w.bit(1); w.bit(1); w.bit(0); w.bit(0); w.se(0); w.se(0);
    w.bit(0); w.bit(0); w.ue(0); w.bit(0); w.bit(0);
    w.trailingBits();
    return rbspToHevcNal(34, w.bytes);
}

std::vector<uint8_t> makeIdrSlice(bool first, uint32_t addr, uint32_t addrBits) {
    BitWriter w;
    w.bit(first ? 1u : 0u);
    w.bit(0);   // no_output_of_prior_pics_flag
    w.ue(0);
    if (!first) {
        w.bit(1);   // dependent
        w.u(addr, addrBits);
    } else {
        w.ue(2);    // I slice
    }
    w.trailingBits();
    return rbspToHevcNal(19, w.bytes, 1);
}

std::vector<uint8_t> makeInterSlice(uint8_t nalType, uint8_t tidPlus1, uint8_t sliceType,
                                    uint32_t pocLsb, uint32_t stRpsIdx) {
    BitWriter w;
    w.bit(1);   // first_slice_segment_in_pic_flag
    w.ue(0);    // pps_id
    w.ue(sliceType);
    w.u(pocLsb, 8);
    w.bit(1);   // short_term_ref_pic_set_sps_flag
    w.u(stRpsIdx, 1);
    w.trailingBits();
    return rbspToHevcNal(nalType, w.bytes, tidPlus1);
}

// Fake VCN unified-ring device decoding every packet and validating HEVC messages.
struct DecodedSubmission {
    uint32_t msgType = 0;
    uint32_t streamType = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t dpbArraySize = 0;
    uint32_t dpbLumaPitch = 0;
    uint32_t dpbAlignedHeight = 0;
    uint32_t dpbChromaAlignedHeight = 0;
    uint64_t dpbCurrVa = 0;
    uint64_t dpbRefVa[16] = {};
    uint32_t bitstreamSize = 0;
    MessageHevc hevc{};
    HevcIts its{};
};

class FakeVcnRingDevice final : public RingDevice {
public:
    struct Allocation {
        Transport::Buffer buf{};
        std::vector<uint8_t> storage;
        bool released = false;
    };

    uint32_t ringDw = 0;
    uint32_t expectedVmid = kVmidMin;
    uint64_t ringVa = 0;

    Transport::Buffer allocate(uint64_t size, uint32_t alignment) override {
        if (size == 0 || alignment == 0 || (alignment & (alignment - 1u)) != 0)
            return Transport::Buffer{};
        const uint64_t va = (nextVa_ + alignment - 1u) & ~static_cast<uint64_t>(alignment - 1u);
        nextVa_ = va + ((size + 4095u) & ~4095ull);
        auto alloc = new Allocation{};
        alloc->storage.assign(static_cast<size_t>(size) + alignment + 64, 0);
        const uintptr_t raw = reinterpret_cast<uintptr_t>(alloc->storage.data()) + 64;
        const uintptr_t alignedCpu = (raw + alignment - 1u) & ~static_cast<uintptr_t>(alignment - 1u);
        alloc->buf.va = va;
        alloc->buf.cpu = reinterpret_cast<uint8_t *>(alignedCpu);
        alloc->buf.size = size;
        alloc->buf.handle = nextHandle_++;
        allocs_.push_back(alloc);
        liveBuffers_++;
        return alloc->buf;
    }

    void release(const Transport::Buffer &b) override {
        for (Allocation *a : allocs_) {
            if (a->buf.handle == b.handle) {
                assert(!a->released);
                a->released = true;
                assert(liveBuffers_ > 0);
                liveBuffers_--;
                return;
            }
        }
        assert(false && "release of unknown handle");
    }

    ~FakeVcnRingDevice() override {
        for (Allocation *a : allocs_)
            delete a;
    }

    void flushCpuWrites(const Transport::Buffer &, uint64_t, uint64_t) override {}

    int writeWptr(uint64_t wptrDw) override {
        assert(ringDw > 0 && ringVa != 0);
        assert(wptrDw >= consumedRptrDw_);
        assert((wptrDw & (kUnifiedAlignDwords - 1)) == 0);
        const uint8_t *ringBytes = resolveVa(ringVa, static_cast<size_t>(ringDw) * 4u);
        assert(ringBytes != nullptr);
        const uint32_t *ring = reinterpret_cast<const uint32_t *>(ringBytes);
        const uint32_t mask = ringDw - 1u;

        uint64_t cur = consumedRptrDw_;
        while (cur < wptrDw) {
            assert(ring[cur & mask] == kUnifiedIndirectBuffer);
            assert(ring[(cur + 1) & mask] == expectedVmid);
            const uint64_t ibVa = static_cast<uint64_t>(ring[(cur + 2) & mask]) |
                                  (static_cast<uint64_t>(ring[(cur + 3) & mask]) << 32);
            const uint32_t ibDw = ring[(cur + 4) & mask];
            assert(ring[(cur + 5) & mask] == kUnifiedFence);
            const uint64_t fenceVa = static_cast<uint64_t>(ring[(cur + 6) & mask]) |
                                     (static_cast<uint64_t>(ring[(cur + 7) & mask]) << 32);
            const uint32_t fenceSeq = ring[(cur + 8) & mask];
            assert(ring[(cur + 9) & mask] == kUnifiedTrap);
            assert(ring[(cur + 10) & mask] == kUnifiedEnd);

            cur += 11;
            while (cur < wptrDw && (cur & (kUnifiedAlignDwords - 1)) != 0) {
                assert(ring[cur & mask] == kUnifiedNoop);
                cur++;
            }

            const bool stall = (stallAtSubmission_ >= 0 &&
                                static_cast<int>(submissions_.size()) >= stallAtSubmission_);
            inspectIb(ibVa, ibDw);
            if (!stall) {
                uint8_t *fencePtr = resolveVaMutable(fenceVa, 4);
                assert(fencePtr != nullptr);
                memcpy(fencePtr, &fenceSeq, 4);
            }
        }
        consumedRptrDw_ = wptrDw;
        return 0;
    }

    int readFence32(const Transport::Buffer &fenceBuf, uint64_t offset, uint32_t &valueOut) override {
        nowMs_++;
        memcpy(&valueOut, fenceBuf.cpu + offset, 4);
        return 0;
    }

    uint64_t nowMs() override { return nowMs_; }
    void sleepMs(uint32_t ms) override { nowMs_ += ms; }

    uint32_t liveBuffers() const { return liveBuffers_; }
    const std::vector<DecodedSubmission> &submissions() const { return submissions_; }
    void setStallAtSubmission(int idx) { stallAtSubmission_ = idx; }

private:
    const uint8_t *resolveVa(uint64_t va, size_t len) const {
        for (const Allocation *a : allocs_) {
            if (a->released)
                continue;
            if (va >= a->buf.va && va + len <= a->buf.va + a->buf.size)
                return a->buf.cpu + (va - a->buf.va);
        }
        return nullptr;
    }

    uint8_t *resolveVaMutable(uint64_t va, size_t len) {
        for (Allocation *a : allocs_) {
            if (a->released)
                continue;
            if (va >= a->buf.va && va + len <= a->buf.va + a->buf.size)
                return a->buf.cpu + (va - a->buf.va);
        }
        return nullptr;
    }

    void inspectIb(uint64_t ibVa, uint32_t ibDwords) {
        const uint8_t *ibBytes = resolveVa(ibVa, ibDwords * 4u);
        assert(ibBytes != nullptr);
        const uint32_t *ib = reinterpret_cast<const uint32_t *>(ibBytes);
        assert(ib[0] == kEngineInfoSize && ib[1] == kEngineInfo && ib[2] == kEngineTypeDecode);
        assert(ib[5] == kIbParamDecodeBuffer);
        DecodeBuffer db{};
        memcpy(&db, &ib[6], sizeof(db));

        const uint64_t msgVa = (static_cast<uint64_t>(db.msgBufferAddressHi) << 32) | db.msgBufferAddressLo;
        const uint8_t *msgBuf = resolveVa(msgVa, sizeof(MessageHeader));
        assert(msgBuf != nullptr);
        MessageHeader hdr{};
        memcpy(&hdr, msgBuf, sizeof(hdr));

        DecodedSubmission sub{};
        sub.msgType = hdr.msgType;
        if (hdr.msgType == kMsgCreate) {
            MessageCreate mc{};
            const uint8_t *createPtr = resolveVa(msgVa + hdr.index[0].offset, sizeof(mc));
            assert(createPtr != nullptr);
            memcpy(&mc, createPtr, sizeof(mc));
            sub.streamType = mc.streamType;
            sub.width = mc.widthInSamples;
            sub.height = mc.heightInSamples;
        } else if (hdr.msgType == kMsgDecode) {
            assert(hdr.numBuffers == 3);
            const uint8_t *decPtr = resolveVa(msgVa + embeddedDecodeOffset(), sizeof(MessageDecode));
            const uint8_t *dpbPtr = resolveVa(msgVa + embeddedDpbOffset(), sizeof(MessageDynamicDpb));
            const uint8_t *hevcPtr = resolveVa(msgVa + embeddedCodecOffset(), sizeof(MessageHevc));
            assert(decPtr && dpbPtr && hevcPtr);
            MessageDecode md{};
            MessageDynamicDpb dpb{};
            memcpy(&md, decPtr, sizeof(md));
            memcpy(&dpb, dpbPtr, sizeof(dpb));
            memcpy(&sub.hevc, hevcPtr, sizeof(sub.hevc));
            sub.streamType = md.streamType;
            sub.width = md.widthInSamples;
            sub.height = md.heightInSamples;
            sub.bitstreamSize = md.bsdSize;
            sub.dpbArraySize = dpb.dpbArraySize;
            sub.dpbLumaPitch = dpb.dpbLumaPitch;
            sub.dpbAlignedHeight = dpb.dpbLumaAlignedHeight;
            sub.dpbChromaAlignedHeight = dpb.dpbChromaAlignedHeight;
            sub.dpbCurrVa = (static_cast<uint64_t>(dpb.dpbCurrHi) << 32) | dpb.dpbCurrLo;
            for (uint32_t j = 0; j < 16; j++)
                sub.dpbRefVa[j] = (static_cast<uint64_t>(dpb.dpbAddrHi[j]) << 32) | dpb.dpbAddrLo[j];

            const uint64_t itsVa = (static_cast<uint64_t>(db.itSclrTableBufferAddressHi) << 32) |
                                   db.itSclrTableBufferAddressLo;
            const uint8_t *itsPtr = resolveVa(itsVa, sizeof(HevcIts));
            assert(itsPtr != nullptr);
            memcpy(&sub.its, itsPtr, sizeof(HevcIts));

            const uint64_t bsVa = (static_cast<uint64_t>(db.bitstreamBufferAddressHi) << 32) |
                                  db.bitstreamBufferAddressLo;
            const uint8_t *bsPtr = resolveVa(bsVa, md.bsdSize);
            assert(bsPtr != nullptr && bsPtr[0] == 0x00 && bsPtr[1] == 0x00 && bsPtr[2] == 0x00 && bsPtr[3] == 0x01);
        }
        submissions_.push_back(sub);
    }

    std::vector<Allocation *> allocs_;
    std::vector<DecodedSubmission> submissions_;
    uint64_t nextVa_ = 0x100000000ull;
    uint32_t nextHandle_ = 1;
    uint32_t liveBuffers_ = 0;
    uint64_t consumedRptrDw_ = 0;
    uint64_t nowMs_ = 0;
    int stallAtSubmission_ = -1;
};

std::vector<uint8_t> buildMultiGopStream(bool tenBit, bool hvcc) {
    std::vector<uint8_t> out;
    auto emit = [&](const std::vector<uint8_t> &nal) {
        if (hvcc)
            appendHvcc(out, nal);
        else
            appendAnnexB(out, nal);
    };
    emit(makeVps(tenBit));
    emit(makeSps(1920, 1088, 4, tenBit));
    emit(makePps());
    // 3 GOPs, each with: IDR (2 slices, POC 0), P(2), B(1), P(4), B(3), P(6), B(5), P(8), B(7) -> 27 frames.
    // Exercises ring wrap (256-dw ring wraps every ~4 submissions) and multi-GOP epoch draining.
    for (int gop = 0; gop < 3; gop++) {
        emit(makeIdrSlice(true, 0, 9));
        emit(makeIdrSlice(false, 255, 9));
        for (uint32_t pair = 0; pair < 4; pair++) {
            const uint32_t pPoc = 2u * (pair + 1u);
            const uint32_t bPoc = pPoc - 1u;
            emit(makeInterSlice(1, 1, 1, pPoc, 0));   // TRAIL_R P
            emit(makeInterSlice(0, 2, 0, bPoc, 1));   // TRAIL_N B
        }
    }
    return out;
}

void openRing(FakeVcnRingDevice &dev, UnifiedRingTransport &transport, uint32_t ringDw = 128) {
    UnifiedRingTransport::Config rcfg{};
    rcfg.ringDw = ringDw;
    rcfg.vmid = 10;
    rcfg.maxInFlight = 4;
    assert(transport.open(rcfg) == 0);
    dev.ringDw = rcfg.ringDw;
    dev.expectedVmid = rcfg.vmid;
    dev.ringVa = transport.ringBuffer().va;
}

void testMain8BitAnnexBMultiGopAndRingWrap() {
    FakeVcnRingDevice dev;
    UnifiedRingTransport transport(dev);
    openRing(dev, transport, 128);
    HevcDecoder::Config cfg{};
    cfg.streamHandle = 0x55;

    std::vector<int32_t> displayPocs;
    HevcDecoder dec(transport, cfg, [&](const DecodedFrame &f) {
        assert(f.crop.width == 1920 && f.crop.height == 1080);
        assert(f.surface.lumaPitch == 2048);
        assert(f.surface.alignedHeight == 1088);
        assert(f.surface.chromaAlignedHeight == 544);
        displayPocs.push_back(f.poc);
    });

    const auto stream = buildMultiGopStream(false, false);
    assert(dec.feedAnnexB(stream.data(), stream.size()) == 0);
    assert(dec.flush() == 0);
    assert(dec.picturesDecoded() == 27);
    assert(dec.framesOutput() == 27);
    assert(dec.outputFormat() == HevcOutputFormat::Nv12);
    assert(dec.dpbAlignment() == 32);

    // Each GOP must output POCs 0..8 strictly in display order.
    assert(displayPocs.size() == 27);
    for (int gop = 0; gop < 3; gop++) {
        for (int k = 0; k < 9; k++)
            assert(displayPocs[gop * 9 + k] == k);
    }

    // 1 Create + 27 Decodes = 28 ring submissions (multiple wraps on 256-dw ring).
    assert(dev.submissions().size() == 28);
    assert(dev.submissions()[0].msgType == kMsgCreate);
    assert(dev.submissions()[0].streamType == kCodecH265);
    // Check first B-frame (submission index 3: Create=0, IDR=1, P(2)=2, B(1)=3).
    const DecodedSubmission &bSub = dev.submissions()[3];
    assert(bSub.msgType == kMsgDecode && bSub.hevc.currPoc == 1);
    assert(bSub.hevc.isNonRef == 1 && bSub.hevc.highestTid == 0xff);
    assert(bSub.hevc.p010Mode == 0 && bSub.hevc.luma10to8 == 0);
    assert(bSub.hevc.refPicSetStCurrBefore[0] == 0);
    assert(bSub.hevc.refPicSetStCurrAfter[0] == 1);
    assert(bSub.dpbRefVa[0] != 0 && bSub.dpbRefVa[1] != 0);
    assert(bSub.dpbCurrVa != bSub.dpbRefVa[0] && bSub.dpbCurrVa != bSub.dpbRefVa[1]);
    // Default H.265 intra 8x8 last diagonal coefficient is 115.
    assert(bSub.its.scalingList8x8[0][63] == 115);

    assert(dec.close() == 0);
    assert(transport.close() == 0);
    assert(dev.liveBuffers() == 0);
}

void testMain10P010And10To8DitherHvcc() {
    // 1) Main10 -> P010 via hvcC (length-prefixed).
    {
        FakeVcnRingDevice dev;
        UnifiedRingTransport transport(dev);
        openRing(dev, transport, 128);
        HevcDecoder::Config cfg{};
        cfg.preferP010For10Bit = true;
        HevcDecoder dec(transport, cfg);
        const auto stream = buildMultiGopStream(true, true);
        const auto units = splitLengthPrefixed(stream.data(), stream.size(), 4);
        uint32_t popped = 0;
        auto drainQueue = [&]() {
            DecodedFrame f{};
            while (dec.popFrame(f)) {
                assert(f.surface.lumaPitch == 3840);
                assert(f.surface.alignedHeight == 1088);
                assert(dec.releaseFrame(f.slotIndex));
                popped++;
            }
        };
        for (const NalUnit &u : units) {
            std::vector<uint8_t> framed;
            appendHvcc(framed, std::vector<uint8_t>(u.data, u.data + u.size));
            assert(dec.feedLengthPrefixed(framed.data(), framed.size(), 4) == 0);
            drainQueue();
        }
        assert(dec.flush() == 0);
        drainQueue();
        assert(dec.outputFormat() == HevcOutputFormat::P010);
        assert(dec.dpbAlignment() == 64);
        assert(dec.sessionParams().maxBitDepth == 10);
        assert(popped == 27);
        const DecodedSubmission &firstDec = dev.submissions()[1];
        assert(firstDec.hevc.p010Mode == 1 && firstDec.hevc.msbMode == 1);
        assert(firstDec.hevc.luma10to8 == 0 && firstDec.hevc.chroma10to8 == 0);
        assert(dec.close() == 0);
        assert(transport.close() == 0);
        assert(dev.liveBuffers() == 0);
    }

    // 2) Main10 -> NV12 (10-to-8 random dithering).
    {
        FakeVcnRingDevice dev;
        UnifiedRingTransport transport(dev);
        openRing(dev, transport, 128);
        HevcDecoder::Config cfg{};
        cfg.preferP010For10Bit = false;
        HevcDecoder dec(transport, cfg, [](const DecodedFrame &f) {
            assert(f.surface.lumaPitch == 2048);
            assert(f.surface.alignedHeight == 1088);
        });
        const auto stream = buildMultiGopStream(true, false);
        assert(dec.feedAnnexB(stream.data(), stream.size()) == 0);
        assert(dec.flush() == 0);
        assert(dec.outputFormat() == HevcOutputFormat::Nv12);
        const DecodedSubmission &firstDec = dev.submissions()[1];
        assert(firstDec.hevc.p010Mode == 0 && firstDec.hevc.msbMode == 0);
        assert(firstDec.hevc.luma10to8 == 5 && firstDec.hevc.chroma10to8 == 5);
        assert(dec.close() == 0);
        assert(transport.close() == 0);
        assert(dev.liveBuffers() == 0);
    }
}

void testBusySlotProtectionAndTimeoutRetention() {
    // 1) Queue mode without releasing frames must refuse slot reuse with -EBUSY.
    {
        FakeVcnRingDevice dev;
        UnifiedRingTransport transport(dev);
        openRing(dev, transport, 128);
        HevcDecoder::Config cfg{};
        cfg.lowLatency = true;
        HevcDecoder dec(transport, cfg);
        std::vector<uint8_t> stream;
        appendAnnexB(stream, makeVps(false));
        appendAnnexB(stream, makeSps(1920, 1088, 4, false));
        appendAnnexB(stream, makePps());
        // 20 IDRs without caller popping/releasing -> 16 slots fill up, 17th hits -EBUSY.
        for (int i = 0; i < 20; i++)
            appendAnnexB(stream, makeIdrSlice(true, 0, 9));
        const int rc = dec.feedAnnexB(stream.data(), stream.size());
        assert(rc == -EBUSY);
        assert(dec.close() == 0);
        assert(transport.close() == 0);
        assert(dev.liveBuffers() == 0);
    }

    // 2) Device stall during decode times out and retains DMA buffers on close().
    {
        FakeVcnRingDevice dev;
        dev.setStallAtSubmission(1);   // allow Create (0), stall first Decode (1)
        UnifiedRingTransport transport(dev);
        openRing(dev, transport, 128);
        HevcDecoder::Config cfg{};
        cfg.waitTimeoutMs = 10;
        HevcDecoder dec(transport, cfg);
        std::vector<uint8_t> stream;
        appendAnnexB(stream, makeVps(false));
        appendAnnexB(stream, makeSps(1920, 1088, 4, false));
        appendAnnexB(stream, makePps());
        appendAnnexB(stream, makeIdrSlice(true, 0, 9));
        assert(dec.feedAnnexB(stream.data(), stream.size()) == 0);
        assert(dec.flush() == -ETIMEDOUT);
        assert(dec.isFaulted() && dec.fault() == -ETIMEDOUT);
        assert(dec.close() == -ETIMEDOUT);
        assert(dev.liveBuffers() > 0);   // retained: GPU may still DMA
    }
}

} // namespace

int main() {
    testMain8BitAnnexBMultiGopAndRingWrap();
    testMain10P010And10To8DitherHvcc();
    testBusySlotProtectionAndTimeoutRetention();
    printf("test_phx_hevc_pipeline: all checks passed\n");
    return 0;
}
