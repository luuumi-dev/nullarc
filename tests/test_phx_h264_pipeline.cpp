//
//  test_phx_h264_pipeline.cpp — end-to-end CPU integration tests for:
//    Annex-B / AVCC H.264 -> H264Parser -> phx_h264_vcn -> H264Decoder ->
//    DecodeSession -> UnifiedRingTransport -> PhxVcnQueue unified ring frames.
//
//  A FakeVcnRingDevice decodes every VCN unified-ring packet (IB, FENCE, TRAP, END, 64-dw NOP
//  alignment) and follows GPU VAs into the Create/Decode IBs, embedded RDECODE messages, TIER2
//  dynamic DPB address table, IT scaling tables, and uploaded slice bitstreams.
//
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "vcn/phx_bitstream.h"
#include "vcn/phx_h264_decoder.h"
#include "vcn/phx_vcn_ring_transport.h"

using namespace phx_vcn;
using namespace phx_vcn_msg;

namespace {

// Minimal H.264 bitstream writer with emulation-prevention insertion for synthetic streams.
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
        const uint32_t code = v + 1;
        uint32_t len = 0;
        for (uint32_t tmp = code; tmp > 1; tmp >>= 1)
            len++;
        for (uint32_t i = 0; i < len; i++)
            bit(0);
        u(code, len + 1);
    }
    void se(int32_t v) {
        const uint32_t mapped = v <= 0 ? static_cast<uint32_t>(-2 * v) : static_cast<uint32_t>(2 * v - 1);
        ue(mapped);
    }
    void trailingBits() {
        bit(1);
        while (bits != 0)
            bit(0);
    }
    std::vector<uint8_t> ebsp() const {
        std::vector<uint8_t> out;
        uint32_t zeros = 0;
        for (uint8_t b : bytes) {
            if (zeros == 2 && b <= 3) {
                out.push_back(0x03);
                zeros = 0;
            }
            out.push_back(b);
            zeros = (b == 0) ? (zeros + 1) : 0;
        }
        return out;
    }
};

std::vector<uint8_t> makeNal(uint8_t refIdc, uint8_t type, const std::vector<uint8_t> &payload) {
    std::vector<uint8_t> out;
    out.reserve(1 + payload.size());
    out.push_back(static_cast<uint8_t>(((refIdc & 3u) << 5) | (type & 0x1fu)));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::vector<uint8_t> makeSpsNal(uint32_t widthMbs, uint32_t heightMbs, uint32_t maxNumRef,
                                uint32_t cropBottom = 0) {
    BitWriter w;
    w.u(100, 8);          // High profile
    w.u(0, 8);            // constraints
    w.u(41, 8);           // level 4.1
    w.ue(0);              // sps_id
    w.ue(1);              // chroma_format_idc = 4:2:0
    w.ue(0);              // bit_depth_luma_minus8
    w.ue(0);              // bit_depth_chroma_minus8
    w.bit(0);             // qpprime_y_zero_transform_bypass_flag
    w.bit(0);             // seq_scaling_matrix_present_flag
    w.ue(2);              // log2_max_frame_num_minus4 -> 6 bits (0..63)
    w.ue(0);              // pic_order_cnt_type = 0
    w.ue(4);              // log2_max_pic_order_cnt_lsb_minus4 -> 8 bits (0..255)
    w.ue(maxNumRef);      // max_num_ref_frames
    w.bit(0);             // gaps_in_frame_num_value_allowed_flag
    w.ue(widthMbs - 1);
    w.ue(heightMbs - 1);
    w.bit(1);             // frame_mbs_only_flag
    w.bit(1);             // direct_8x8_inference_flag
    if (cropBottom > 0) {
        w.bit(1);
        w.ue(0);
        w.ue(0);
        w.ue(0);
        w.ue(cropBottom);
    } else {
        w.bit(0);
    }
    w.bit(0);             // vui_parameters_present_flag
    w.trailingBits();
    return makeNal(3, 7, w.ebsp());
}

std::vector<uint8_t> makePpsNal() {
    BitWriter w;
    w.ue(0);   // pps_id
    w.ue(0);   // sps_id
    w.bit(1);  // entropy_coding_mode_flag (CABAC)
    w.bit(0);  // bottom_field_pic_order_in_frame_present_flag
    w.ue(0);   // num_slice_groups_minus1
    w.ue(1);   // num_ref_idx_l0_default_active_minus1
    w.ue(0);   // num_ref_idx_l1_default_active_minus1
    w.bit(0);  // weighted_pred_flag
    w.u(0, 2); // weighted_bipred_idc
    w.se(0);   // pic_init_qp_minus26
    w.se(0);   // pic_init_qs_minus26
    w.se(0);   // chroma_qp_index_offset
    w.bit(1);  // deblocking_filter_control_present_flag
    w.bit(0);  // constrained_intra_pred_flag
    w.bit(0);  // redundant_pic_cnt_present_flag
    w.trailingBits();
    return makeNal(3, 8, w.ebsp());
}

std::vector<uint8_t> makeSliceNal(bool idr, uint8_t sliceType, uint8_t refIdc,
                                  uint32_t firstMb, uint32_t frameNum, uint32_t pocLsb,
                                  uint32_t idrPicId = 0, uint8_t payloadTag = 0x55) {
    BitWriter w;
    w.ue(firstMb);
    w.ue(sliceType);
    w.ue(0);               // pps_id
    w.u(frameNum, 6);      // log2_max_frame_num = 6
    if (idr)
        w.ue(idrPicId);
    w.u(pocLsb, 8);        // log2_max_pic_order_cnt_lsb = 8
    if (sliceType == 1)
        w.bit(0);          // direct_spatial_mv_pred_flag
    if (sliceType == 0 || sliceType == 1) {
        w.bit(0);          // num_ref_idx_active_override_flag
        w.bit(0);          // ref_pic_list_modification_flag_l0
        if (sliceType == 1)
            w.bit(0);      // ref_pic_list_modification_flag_l1
    }
    if (refIdc != 0) {
        if (idr) {
            w.bit(0);      // no_output_of_prior_pics_flag
            w.bit(0);      // long_term_reference_flag
        } else {
            w.bit(0);      // adaptive_ref_pic_marking_mode_flag (sliding window)
        }
    }
    w.u(payloadTag, 8);
    w.trailingBits();
    return makeNal(refIdc, idr ? 5u : 1u, w.ebsp());
}

void appendAnnexB(std::vector<uint8_t> &stream, const std::vector<uint8_t> &nal) {
    stream.push_back(0x00);
    stream.push_back(0x00);
    stream.push_back(0x00);
    stream.push_back(0x01);
    stream.insert(stream.end(), nal.begin(), nal.end());
}

void appendAvcc4(std::vector<uint8_t> &stream, const std::vector<uint8_t> &nal) {
    const uint32_t len = static_cast<uint32_t>(nal.size());
    stream.push_back(static_cast<uint8_t>(len >> 24));
    stream.push_back(static_cast<uint8_t>(len >> 16));
    stream.push_back(static_cast<uint8_t>(len >> 8));
    stream.push_back(static_cast<uint8_t>(len));
    stream.insert(stream.end(), nal.begin(), nal.end());
}

// ---- Fake VCN 4.0 unified-ring GPU device ----
struct FakeVcnRingDevice final : RingDevice {
    struct Allocation {
        Transport::Buffer buf{};
        std::vector<uint8_t> backing;
        bool live = true;
    };
    struct ObservedDecode {
        uint32_t seq = 0;
        uint32_t msgType = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t decodedPicIdx = 0;
        uint32_t refCount = 0;
        uint32_t dpbArraySize = 0;
        uint32_t dpbChromaAlignedHeight = 0;
        uint64_t targetVa = 0;
        uint64_t dpbCurrVa = 0;
        uint64_t refVas[16] = {};
        uint8_t refFrameList[16] = {};
        std::vector<uint8_t> bitstream;
    };

    std::vector<Allocation> allocs;
    uint32_t nextHandle = 1;
    uint64_t nextVa = 0x8000100000ull;
    uint64_t clockMs = 0;
    uint32_t ringDw = 0;
    uint32_t expectedVmid = kVmidMin;
    uint64_t ringVa = 0;
    uint64_t consumedRptrDw = 0;
    bool autoComplete = true;
    int writeWptrError = 0;
    int readFenceError = 0;
    bool overrideFence = false;
    uint32_t overrideFenceVal = 0;
    std::vector<ObservedDecode> observed;

    Transport::Buffer allocate(uint64_t size, uint32_t alignment) override {
        Allocation a;
        a.backing.assign(static_cast<size_t>(size) + alignment + 64, 0xaa);
        const uintptr_t raw = reinterpret_cast<uintptr_t>(a.backing.data()) + 64;
        const uintptr_t alignedCpu = (raw + alignment - 1) & ~uintptr_t(alignment - 1);
        a.buf.cpu = reinterpret_cast<uint8_t *>(alignedCpu);
        a.buf.va = (nextVa + alignment - 1) & ~uint64_t(alignment - 1);
        nextVa = a.buf.va + size + 4096;
        a.buf.size = size;
        a.buf.handle = nextHandle++;
        allocs.push_back(std::move(a));
        return allocs.back().buf;
    }

    void release(const Transport::Buffer &buf) override {
        for (auto &a : allocs) {
            if (a.buf.handle == buf.handle && a.live) {
                a.live = false;
                return;
            }
        }
        assert(false && "double or unknown release");
    }

    void flushCpuWrites(const Transport::Buffer &, uint64_t, uint64_t) override {}

    size_t liveBufferCount() const {
        size_t count = 0;
        for (const auto &a : allocs)
            if (a.live)
                count++;
        return count;
    }

    uint8_t *mapVa(uint64_t va, uint64_t bytes) {
        for (auto &a : allocs) {
            if (!a.live)
                continue;
            if (va >= a.buf.va && va + bytes <= a.buf.va + a.buf.size)
                return a.buf.cpu + (va - a.buf.va);
        }
        return nullptr;
    }

    void inspectIb(uint64_t ibVa, uint32_t ibDw, uint32_t fenceSeq) {
        const uint8_t *raw = mapVa(ibVa, static_cast<uint64_t>(ibDw) * 4u);
        assert(raw != nullptr);
        const uint32_t *ib = reinterpret_cast<const uint32_t *>(raw);
        assert(ibDw == 39);
        assert(ib[0] == kEngineInfoSize && ib[1] == kEngineInfo && ib[2] == kEngineTypeDecode);
        assert(ib[3] == 39u * 4u);
        assert(ib[4] == sizeof(DecodeBuffer) + sizeof(DecodeIbPackage));
        assert(ib[5] == kIbParamDecodeBuffer);
        const DecodeBuffer &db = *reinterpret_cast<const DecodeBuffer *>(&ib[6]);
        const uint64_t msgVa = (static_cast<uint64_t>(db.msgBufferAddressHi) << 32) | db.msgBufferAddressLo;
        const uint8_t *emb = mapVa(msgVa, sizeof(MessageHeader));
        assert(emb != nullptr);
        const MessageHeader &hdr = *reinterpret_cast<const MessageHeader *>(emb);

        ObservedDecode rec{};
        rec.seq = fenceSeq;
        rec.msgType = hdr.msgType;
        if (hdr.msgType == kMsgCreate) {
            assert(hdr.numBuffers == 1);
            const MessageCreate &cr = *reinterpret_cast<const MessageCreate *>(emb + sizeof(MessageHeader));
            assert(cr.streamType == kCodecH264Perf);
            rec.width = cr.widthInSamples;
            rec.height = cr.heightInSamples;
        } else if (hdr.msgType == kMsgDecode) {
            assert(hdr.numBuffers == 3);
            const uint8_t *fullEmb = mapVa(msgVa, hdr.totalSize);
            assert(fullEmb != nullptr);
            const MessageDecode &dec = *reinterpret_cast<const MessageDecode *>(fullEmb + embeddedDecodeOffset());
            const MessageDynamicDpb &dpb = *reinterpret_cast<const MessageDynamicDpb *>(fullEmb + embeddedDpbOffset());
            const MessageAvc &avc = *reinterpret_cast<const MessageAvc *>(fullEmb + embeddedCodecOffset());
            assert(dec.streamType == kCodecH264Perf);
            assert((dec.decodeFlags & kDecodeUseDynamicDpb) != 0);
            assert(dpb.dpbChromaAlignedHeight == dpb.dpbLumaAlignedHeight / 2);
            rec.width = dec.widthInSamples;
            rec.height = dec.heightInSamples;
            rec.decodedPicIdx = avc.decodedPicIdx;
            rec.refCount = avc.currPicRefFrameNum;
            rec.dpbArraySize = dpb.dpbArraySize;
            rec.dpbChromaAlignedHeight = dpb.dpbChromaAlignedHeight;
            rec.targetVa = (static_cast<uint64_t>(db.targetBufferAddressHi) << 32) | db.targetBufferAddressLo;
            rec.dpbCurrVa = (static_cast<uint64_t>(dpb.dpbCurrHi) << 32) | dpb.dpbCurrLo;
            assert(rec.targetVa != 0 && rec.dpbCurrVa != 0 && rec.targetVa != rec.dpbCurrVa);
            memcpy(rec.refFrameList, avc.refFrameList, 16);
            for (uint32_t j = 0; j < 16; j++)
                rec.refVas[j] = (static_cast<uint64_t>(dpb.dpbAddrHi[j]) << 32) | dpb.dpbAddrLo[j];

            // Verify every declared reference in refFrameList[0..dpbArraySize) has a live GPU VA,
            // and unused entries are zero.
            for (uint32_t j = 0; j < dpb.dpbArraySize; j++) {
                if (avc.refFrameList[j] != 0xffu) {
                    assert(rec.refVas[j] != 0);
                    assert(mapVa(rec.refVas[j], dpb.dpbLumaAlignedSize) != nullptr);
                } else {
                    assert(rec.refVas[j] == 0);
                }
            }

            // Verify IT scaling table buffer is live and non-zero.
            const uint64_t itsVa = (static_cast<uint64_t>(db.itSclrTableBufferAddressHi) << 32) |
                                   db.itSclrTableBufferAddressLo;
            const uint8_t *itsRaw = mapVa(itsVa, sizeof(AvcIts));
            assert(itsRaw != nullptr);
            const AvcIts &its = *reinterpret_cast<const AvcIts *>(itsRaw);
            assert(its.scalingList4x4[0][0] != 0);

            // Snapshot the bitstream bytes uploaded to GPU memory.
            const uint64_t bsdVa = (static_cast<uint64_t>(db.bitstreamBufferAddressHi) << 32) |
                                   db.bitstreamBufferAddressLo;
            const uint8_t *bsdRaw = mapVa(bsdVa, dec.bsdSize);
            assert(bsdRaw != nullptr);
            rec.bitstream.assign(bsdRaw, bsdRaw + dec.bsdSize);

            // Write a deterministic marker into the target NV12 buffer to simulate VCN DMA output.
            uint8_t *dstCpu = mapVa(rec.targetVa, dec.dtSize);
            assert(dstCpu != nullptr);
            dstCpu[0] = static_cast<uint8_t>(avc.decodedPicIdx);
            dstCpu[1] = static_cast<uint8_t>(avc.currFieldOrderCntList[0] & 0xff);
        } else {
            assert(false && "unexpected VCN message type");
        }
        observed.push_back(std::move(rec));
    }

    int writeWptr(uint64_t wptrDw) override {
        if (writeWptrError != 0)
            return writeWptrError;
        assert(ringDw > 0 && ringVa != 0);
        assert(wptrDw >= consumedRptrDw);
        assert((wptrDw & (kUnifiedAlignDwords - 1)) == 0);
        const uint32_t *ring = reinterpret_cast<const uint32_t *>(mapVa(ringVa, static_cast<uint64_t>(ringDw) * 4u));
        assert(ring != nullptr);

        const uint32_t mask = ringDw - 1u;
        uint64_t cur = consumedRptrDw;
        while (cur < wptrDw) {
            const uint32_t op = ring[cur & mask];
            assert(op == kUnifiedIndirectBuffer);
            const uint32_t vmid = ring[(cur + 1) & mask];
            const uint32_t ibLo = ring[(cur + 2) & mask];
            const uint32_t ibHi = ring[(cur + 3) & mask];
            const uint32_t ibDw = ring[(cur + 4) & mask];
            assert(vmid == expectedVmid);
            assert(ring[(cur + 5) & mask] == kUnifiedFence);
            const uint32_t fenceLo = ring[(cur + 6) & mask];
            const uint32_t fenceHi = ring[(cur + 7) & mask];
            const uint32_t fenceSeq = ring[(cur + 8) & mask];
            assert(ring[(cur + 9) & mask] == kUnifiedTrap);
            assert(ring[(cur + 10) & mask] == kUnifiedEnd);
            const uint64_t ibVa = (static_cast<uint64_t>(ibHi) << 32) | ibLo;
            const uint64_t fenceVa = (static_cast<uint64_t>(fenceHi) << 32) | fenceLo;

            inspectIb(ibVa, ibDw, fenceSeq);

            cur += 11;
            while (cur < wptrDw && (cur & (kUnifiedAlignDwords - 1)) != 0) {
                assert(ring[cur & mask] == kUnifiedNoop);
                cur++;
            }

            if (autoComplete) {
                uint8_t *fencePtr = mapVa(fenceVa, 4);
                assert(fencePtr != nullptr);
                memcpy(fencePtr, &fenceSeq, 4);
            }
        }
        consumedRptrDw = wptrDw;
        return 0;
    }

    int readFence32(const Transport::Buffer &fenceBuf, uint64_t offset, uint32_t &valueOut) override {
        clockMs++;
        if (readFenceError != 0)
            return readFenceError;
        if (overrideFence) {
            valueOut = overrideFenceVal;
            return 0;
        }
        memcpy(&valueOut, fenceBuf.cpu + offset, 4);
        return 0;
    }

    uint64_t nowMs() override { return clockMs; }
    void sleepMs(uint32_t ms) override { clockMs += ms; }
};

// ---- 1. End-to-end B-frame reordering, multi-slice, multi-GOP, 40-frame ring wrap ----
static void testFullPipelineReorderAndRingWrap() {
    FakeVcnRingDevice dev;
    UnifiedRingTransport ring(dev);
    UnifiedRingTransport::Config rcfg{};
    rcfg.ringDw = 128;   // small ring so 40+ submissions exercise multiple ring wraps
    rcfg.vmid = 9;
    rcfg.maxInFlight = 4;
    assert(ring.open(rcfg) == 0);
    dev.ringDw = rcfg.ringDw;
    dev.expectedVmid = rcfg.vmid;
    dev.ringVa = ring.ringBuffer().va;

    std::vector<int32_t> outPocs;
    std::vector<bool> outIdrs;
    std::vector<uint8_t> outSlots;

    H264Decoder::Config dcfg{};
    dcfg.streamHandle = 0x55aa;
    dcfg.waitTimeoutMs = 500;
    dcfg.maxReorderFrames = 2;
    H264Decoder decoder(ring, dcfg, [&](const DecodedFrame &f) {
        assert(f.cpu != nullptr);
        assert(f.crop.left == 0 && f.crop.top == 0 && f.crop.width == 1920 && f.crop.height == 1080);
        assert(f.surface.alignedHeight == 1088 && f.surface.chromaAlignedHeight == 544);
        // Check the marker written by FakeVcnRingDevice into the decoded NV12 buffer.
        assert(f.cpu[0] == f.slotIndex);
        assert(f.cpu[1] == static_cast<uint8_t>(f.poc & 0xff));
        outPocs.push_back(f.poc);
        outIdrs.push_back(f.idr);
        outSlots.push_back(f.slotIndex);
    });

    std::vector<uint8_t> annexB;
    // 1920x1088 coded with cropBottom=4 -> 1920x1080 display, max_num_ref_frames=3.
    appendAnnexB(annexB, makeSpsNal(120, 68, 3, 4));
    appendAnnexB(annexB, makePpsNal());

    // GOP 1: IDR(0, 2 slices), P(4), B(2, non-ref), P(8), B(6, non-ref)
    const std::vector<uint8_t> idrSlice0 = makeSliceNal(true, 2, 3, 0, 0, 0, 0, 0xa1);
    const std::vector<uint8_t> idrSlice1 = makeSliceNal(true, 2, 3, 4080, 0, 0, 0, 0xa2);
    appendAnnexB(annexB, idrSlice0);
    appendAnnexB(annexB, idrSlice1);
    appendAnnexB(annexB, makeSliceNal(false, 0, 2, 0, 1, 4, 0, 0xb1));
    appendAnnexB(annexB, makeSliceNal(false, 1, 0, 0, 2, 2, 0, 0xb2));
    appendAnnexB(annexB, makeSliceNal(false, 0, 2, 0, 2, 8, 0, 0xb3));
    appendAnnexB(annexB, makeSliceNal(false, 1, 0, 0, 3, 6, 0, 0xb4));

    // GOP 2..5: 4 more GOPs of 9 frames each (36 frames) -> 41 frames total (>16 DPB slots, wraps ring 20+ times)
    for (uint32_t gop = 1; gop <= 4; gop++) {
        appendAnnexB(annexB, makeSliceNal(true, 2, 3, 0, 0, 0, gop, 0xc0));
        for (uint32_t step = 0; step < 4; step++) {
            const uint32_t pFrameNum = step + 1;
            const uint32_t pPoc = (step + 1) * 4;
            const uint32_t bPoc = pPoc - 2;
            appendAnnexB(annexB, makeSliceNal(false, 0, 2, 0, pFrameNum, pPoc, 0, 0xc1));
            appendAnnexB(annexB, makeSliceNal(false, 1, 0, 0, pFrameNum + 1, bPoc, 0, 0xc2));
        }
    }

    assert(decoder.feedAnnexB(annexB.data(), annexB.size()) == 0);
    assert(decoder.flush() == 0);
    assert(decoder.picturesDecoded() == 41);
    assert(decoder.framesOutput() == 41);
    assert(outPocs.size() == 41);

    // Check GOP 1 display order: 0, 2, 4, 6, 8.
    assert(outIdrs[0] && outPocs[0] == 0);
    assert(!outIdrs[1] && outPocs[1] == 2);
    assert(!outIdrs[2] && outPocs[2] == 4);
    assert(!outIdrs[3] && outPocs[3] == 6);
    assert(!outIdrs[4] && outPocs[4] == 8);

    // Check each subsequent GOP (9 frames): IDR(0), 2, 4, 6, 8, 10, 12, 14, 16.
    for (uint32_t gop = 0; gop < 4; gop++) {
        const size_t base = 5 + gop * 9;
        assert(outIdrs[base] && outPocs[base] == 0);
        for (uint32_t k = 1; k < 9; k++)
            assert(!outIdrs[base + k] && outPocs[base + k] == static_cast<int32_t>(k * 2));
    }

    // Check VCN ring observations: 1 Create IB + 41 Decode IBs = 42 submissions, ring wrapped multiple times.
    assert(dev.observed.size() == 42);
    assert(dev.observed[0].msgType == kMsgCreate && dev.observed[0].width == 1920 && dev.observed[0].height == 1088);
    // First decode IB (IDR with 2 slices): bitstream must be exactly 00 00 00 01 + idrSlice0 + 00 00 00 01 + idrSlice1.
    std::vector<uint8_t> expectedIdrBsd;
    appendAnnexB(expectedIdrBsd, idrSlice0);
    appendAnnexB(expectedIdrBsd, idrSlice1);
    assert(dev.observed[1].msgType == kMsgDecode);
    assert(dev.observed[1].refCount == 0);
    assert(dev.observed[1].bitstream == expectedIdrBsd);
    // Second decode IB (P frame): 1 reference pointing to IDR's slot 0.
    assert(dev.observed[2].refCount == 1 && dev.observed[2].refFrameList[0] == 0);
    assert(dev.observed[2].refVas[0] == dev.observed[1].dpbCurrVa);
    // Third decode IB (B frame): 2 references pointing to IDR (slot 0) and P (slot 1).
    assert(dev.observed[3].refCount == 2);
    assert(dev.observed[3].refFrameList[0] == 0 && dev.observed[3].refFrameList[1] == 1);
    assert(dev.observed[3].refVas[0] == dev.observed[1].dpbCurrVa);
    assert(dev.observed[3].refVas[1] == dev.observed[2].dpbCurrVa);
    assert(ring.wptrDw() == 42u * 64u);
    assert(ring.retiredSeq() == 42);
    assert(ring.inFlightCount() == 0);

    assert(decoder.close() == 0);
    assert(ring.close() == 0);
    assert(dev.liveBufferCount() == 0);
}

// ---- 2. AVCC 4-byte length-prefixed input + queue-mode popFrame/releaseFrame + EBUSY protection ----
static void testAvccAndQueueModeProtection() {
    FakeVcnRingDevice dev;
    UnifiedRingTransport ring(dev);
    UnifiedRingTransport::Config rcfg{};
    rcfg.ringDw = 256;
    assert(ring.open(rcfg) == 0);
    dev.ringDw = rcfg.ringDw;
    dev.ringVa = ring.ringBuffer().va;

    H264Decoder::Config dcfg{};
    dcfg.lowLatency = true;   // immediate output into readyFrames_
    H264Decoder decoder(ring, dcfg);

    std::vector<uint8_t> avcc;
    appendAvcc4(avcc, makeSpsNal(20, 15, 2));
    appendAvcc4(avcc, makePpsNal());
    appendAvcc4(avcc, makeSliceNal(true, 2, 3, 0, 0, 0, 0));
    appendAvcc4(avcc, makeSliceNal(false, 0, 2, 0, 1, 2, 0));
    assert(decoder.feedLengthPrefixed(avcc.data(), avcc.size(), 4) == 0);
    assert(decoder.flush() == 0);
    assert(decoder.queuedFrameCount() == 2);

    DecodedFrame f0{}, f1{};
    assert(decoder.popFrame(f0) && f0.idr && f0.poc == 0 && f0.slotIndex == 0);
    assert(decoder.popFrame(f1) && !f1.idr && f1.poc == 2 && f1.slotIndex == 1);
    assert(!decoder.popFrame(f1));

    // Do NOT release f0 (slot 0) yet, then feed a second IDR (which wants slot 0): must refuse with -EBUSY!
    std::vector<uint8_t> secondIdr;
    appendAvcc4(secondIdr, makeSliceNal(true, 2, 3, 0, 0, 0, 1));
    assert(decoder.feedLengthPrefixed(secondIdr.data(), secondIdr.size(), 4) == 0);
    assert(decoder.flush() == -EBUSY);

    assert(decoder.releaseFrame(f0.slotIndex));
    assert(!decoder.releaseFrame(f0.slotIndex));
    assert(decoder.releaseFrame(f1.slotIndex));
    assert(decoder.close() == 0);
    assert(ring.close() == 0);
    assert(dev.liveBufferCount() == 0);
}

// ---- 3. UnifiedRingTransport fault & lifetime safety ----
static void testRingFaultsAndRetention() {
    // 3a. Timeout on stalled fence: decoder/session/ring MUST retain buffers (no DMA UAF).
    {
        FakeVcnRingDevice dev;
        dev.autoComplete = false;
        UnifiedRingTransport ring(dev);
        assert(ring.open(UnifiedRingTransport::Config{128, kVmidMin, 8}) == 0);
        dev.ringDw = 128;
        dev.ringVa = ring.ringBuffer().va;

        H264Decoder::Config dcfg{};
        dcfg.waitTimeoutMs = 10;
        H264Decoder decoder(ring, dcfg);

        std::vector<uint8_t> s;
        appendAnnexB(s, makeSpsNal(20, 15, 2));
        appendAnnexB(s, makePpsNal());
        appendAnnexB(s, makeSliceNal(true, 2, 3, 0, 0, 0, 0));
        assert(decoder.feedAnnexB(s.data(), s.size()) == 0);
        assert(decoder.flush() == -ETIMEDOUT);
        assert(decoder.isFaulted() && decoder.fault() == -ETIMEDOUT);
        assert(decoder.close() == -ETIMEDOUT);
        // In-flight work has not retired -> ring.close() refuses with -EBUSY and buffers stay live!
        assert(ring.close() == -EBUSY);
        assert(dev.liveBufferCount() > 0);

        // Once hardware finally writes the last fence, draining succeeds cleanly.
        // Because DecodeSession::decode() waits for Create (seq 1) before overwriting embedded_,
        // only seq 1 was submitted before the timeout.
        const uint32_t doneSeq = 1;
        memcpy(ring.fenceBuffer().cpu, &doneSeq, 4);
        assert(decoder.close() == 0);
        assert(ring.close() == 0);
        assert(dev.liveBufferCount() == 0);
    }

    // 3a-2. Decode IB timeout (after Create retired) and writeWptr error both retain all buffers.
    {
        FakeVcnRingDevice dev;
        UnifiedRingTransport ring(dev);
        assert(ring.open(UnifiedRingTransport::Config{256, kVmidMin, 8}) == 0);
        dev.ringDw = 256;
        dev.ringVa = ring.ringBuffer().va;

        H264Decoder::Config dcfg{};
        dcfg.waitTimeoutMs = 10;
        dcfg.lowLatency = true;
        H264Decoder decoder(ring, dcfg);

        std::vector<uint8_t> gop;
        appendAnnexB(gop, makeSpsNal(20, 15, 2));
        appendAnnexB(gop, makePpsNal());
        appendAnnexB(gop, makeSliceNal(true, 2, 3, 0, 0, 0, 0));
        assert(decoder.feedAnnexB(gop.data(), gop.size()) == 0);
        assert(decoder.flush() == 0);   // Create (seq 1) + IDR Decode (seq 2) both retired
        DecodedFrame fr{};
        assert(decoder.popFrame(fr) && decoder.releaseFrame(fr.slotIndex));

        // Stall next Decode IB (seq 3).
        dev.autoComplete = false;
        std::vector<uint8_t> pFrame;
        appendAnnexB(pFrame, makeSliceNal(false, 0, 2, 0, 1, 2, 0));
        assert(decoder.feedAnnexB(pFrame.data(), pFrame.size()) == 0);
        assert(decoder.flush() == -ETIMEDOUT);
        assert(decoder.isFaulted() && decoder.fault() == -ETIMEDOUT);
        assert(decoder.close() == -ETIMEDOUT);
        assert(ring.close() == -EBUSY);
        assert(dev.liveBufferCount() > 0);

        const uint32_t doneSeq = 3;
        memcpy(ring.fenceBuffer().cpu, &doneSeq, 4);
        assert(decoder.close() == 0);
        assert(ring.close() == 0);
        assert(dev.liveBufferCount() == 0);
    }

    // 3a-3. writeWptr failure faults transport and retains the staged IB buffer.
    {
        FakeVcnRingDevice dev;
        dev.writeWptrError = -EIO;
        UnifiedRingTransport ring(dev);
        assert(ring.open(UnifiedRingTransport::Config{256, kVmidMin, 8}) == 0);
        dev.ringDw = 256;
        dev.ringVa = ring.ringBuffer().va;

        DecodeSession sess(ring, 10);
        assert(sess.open(SessionParams{Codec::H264, 320, 240, 2, 1}) == 0);
        assert(sess.submitCreate() == -EIO);
        assert(ring.fault() == -EIO);
        assert(ring.inFlightCount() == 1);
        assert(ring.close() == -EIO);
        assert(dev.liveBufferCount() > 0);
    }

    // 3b. Regressing or future bogus fence value triggers sticky -EIO.
    {
        FakeVcnRingDevice dev;
        UnifiedRingTransport ring(dev);
        assert(ring.open(UnifiedRingTransport::Config{128, kVmidMin, 8}) == 0);
        dev.ringDw = 128;
        dev.ringVa = ring.ringBuffer().va;
        dev.autoComplete = false;

        uint32_t dummyIb[39] = {};
        dummyIb[0] = kEngineInfoSize;
        dummyIb[1] = kEngineInfo;
        dummyIb[2] = kEngineTypeDecode;
        dummyIb[3] = 39u * 4u;
        dummyIb[4] = sizeof(DecodeBuffer) + sizeof(DecodeIbPackage);
        dummyIb[5] = kIbParamDecodeBuffer;
        // Use a small ring-only test without inspectIb by setting writeWptrError=0 and providing valid Create IB.
        DecodeSession sess(ring, 10);
        assert(sess.open(SessionParams{Codec::H264, 320, 240, 2, 7}) == 0);
        assert(sess.submitCreate() == 0);
        dev.overrideFence = true;
        dev.overrideFenceVal = 99;   // > nextSeq - 1: impossible hardware fence
        assert(ring.isComplete(1) == -EIO);
        assert(ring.fault() == -EIO);
        assert(ring.close() == -EIO);
        assert(dev.liveBufferCount() > 0);
    }

    // 3c. Ring capacity exhaustion refuses before advancing wptr and leaks no IB buffer.
    {
        FakeVcnRingDevice dev;
        dev.autoComplete = false;
        UnifiedRingTransport ring(dev);
        // ringDw = 128 -> at most 1 aligned 64-dw submission fits (128 - 1 reserved = 127 < 128).
        assert(ring.open(UnifiedRingTransport::Config{128, kVmidMin, 8}) == 0);
        dev.ringDw = 128;
        dev.ringVa = ring.ringBuffer().va;

        DecodeSession sess(ring, 5);
        assert(sess.open(SessionParams{Codec::H264, 320, 240, 2, 1}) == 0);
        assert(sess.submitCreate() == 0);
        assert(ring.wptrDw() == 64);
        const size_t liveBefore = dev.liveBufferCount();
        // Second submit while first is still unretired must fail with -ENOSPC and not leak IB buffer.
        uint32_t seq2 = 0;
        uint32_t bogusIb[4] = {1, 2, 3, 4};
        assert(ring.submit(bogusIb, 4, seq2) == -ENOSPC);
        assert(seq2 == 0 && ring.wptrDw() == 64 && dev.liveBufferCount() == liveBefore);

        // Retire seq 1 and clean up cleanly.
        const uint32_t doneSeq = 1;
        memcpy(ring.fenceBuffer().cpu, &doneSeq, 4);
        assert(sess.close() == 0);
        assert(ring.close() == 0);
        assert(dev.liveBufferCount() == 0);
    }
}

// ---- 4. Optional real 1080p stream through the entire decoder + unified ring pipeline ----
static void testRealStreamPipeline() {
    const char *path = getenv("PHX_H264_SAMPLE");
    if (!path || !*path) {
        printf("test_phx_h264_pipeline: PHX_H264_SAMPLE not set, real-stream pipeline skipped\n");
        return;
    }
    FILE *f = fopen(path, "rb");
    assert(f != nullptr);
    std::vector<uint8_t> data;
    uint8_t buf[1 << 16];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        data.insert(data.end(), buf, buf + n);
    fclose(f);

    FakeVcnRingDevice dev;
    UnifiedRingTransport ring(dev);
    UnifiedRingTransport::Config rcfg{};
    rcfg.ringDw = 1024;
    rcfg.vmid = kVmidMin;
    assert(ring.open(rcfg) == 0);
    dev.ringDw = rcfg.ringDw;
    dev.ringVa = ring.ringBuffer().va;

    uint32_t outCount = 0;
    int32_t lastPoc = -1;
    H264Decoder decoder(ring, H264Decoder::Config{}, [&](const DecodedFrame &fr) {
        if (fr.idr)
            lastPoc = -1;
        assert(fr.poc > lastPoc);
        lastPoc = fr.poc;
        assert(fr.crop.width == 1920 && fr.crop.height == 1080);
        outCount++;
    });
    assert(decoder.feedAnnexB(data.data(), data.size()) == 0);
    assert(decoder.flush() == 0);
    assert(decoder.picturesDecoded() == 360 && outCount == 360);
    assert(decoder.close() == 0);
    assert(ring.close() == 0);
    assert(dev.liveBufferCount() == 0);
    printf("test_phx_h264_pipeline: real stream decoded 360 pictures through unified ring\n");
}

} // namespace

int main() {
    testFullPipelineReorderAndRingWrap();
    testAvccAndQueueModeProtection();
    testRingFaultsAndRetention();
    testRealStreamPipeline();
    printf("test_phx_h264_pipeline: ok\n");
    return 0;
}
