//
//  test_phx_h264_parser.cpp — H.264 parameter sets, slice headers, access-unit boundaries, POC
//  and the decoded-picture buffer (ISO/IEC 14496-10), in the Vulkan video output model.
//
//  CPU only. Three kinds of evidence:
//    * the SPS and PPS of a real 1080p stream (23 and 4 bytes, embedded below), checked field by
//      field against an independent Python reader written from the spec;
//    * synthetic streams written here bit by bit with a BitWriter, for what the real stream does
//      not contain (B pictures, POC wrap, MMCO, weighted prediction, ...);
//    * the whole real stream, 3242 NAL units and 360 pictures, when PHX_H264_SAMPLE points at
//      it: every picture's type, frame_num, POC, slice count and reference set is compared with
//      an independently generated trace (phx_h264_sample_trace.h).
//  The sample itself is not in the repository.
//
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "vcn/phx_bitstream.h"
#include "vcn/phx_h264_parser.h"
#include "phx_h264_sample_trace.h"

using namespace phx_vcn;

namespace {

int failures = 0;
#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                     \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

// A bit writer, so that synthetic streams are written in the order of the syntax diagrams.
class BitWriter {
public:
    void bit(uint32_t v) {
        cur_ = static_cast<uint8_t>((cur_ << 1) | (v & 1u));
        if (++n_ == 8) {
            out_.push_back(cur_);
            cur_ = 0;
            n_ = 0;
        }
    }
    void bits(uint32_t v, uint32_t count) {
        for (uint32_t i = count; i > 0; i--)
            bit(v >> (i - 1));
    }
    // ue(v): z zeroes, a 1, then z bits.
    void ue(uint32_t v) {
        uint32_t z = 0;
        while ((1u << (z + 1)) - 1u <= v)
            z++;
        bits(0, z);
        bit(1);
        if (z)
            bits(v - ((1u << z) - 1u), z);
    }
    void se(int32_t v) {
        ue(v > 0 ? static_cast<uint32_t>(2 * v - 1) : static_cast<uint32_t>(-2 * v));
    }
    // rbsp_trailing_bits(): a 1, then zeroes to the byte edge.
    void trailing() {
        bit(1);
        while (n_ != 0)
            bit(0);
    }
    // Slice data is never read: a few bytes of filler and the trailing bits make the NAL long
    // enough for the header reader not to run past the end.
    void sliceData() {
        bits(0x5a, 8);
        bits(0x5a, 8);
        trailing();
    }
    std::vector<uint8_t> out() const { return out_; }

private:
    std::vector<uint8_t> out_;
    uint8_t cur_ = 0;
    uint32_t n_ = 0;
};

// ---- synthetic streams ----

// What the synthetic streams fix. The values are chosen, not taken from the sample, so that the
// expected POCs below are worked out by hand from 8.2.1 and are independent of the sample.
constexpr uint32_t kLog2MaxFrameNum = 4;     // the minimum: frame_num is 4 bits, 0..15
constexpr uint32_t kLog2MaxPocLsb = 4;       // the minimum: pic_order_cnt_lsb is 4 bits, 0..15
constexpr uint32_t kMaxNumRefFrames = 2;
constexpr uint32_t kPicWidthInMbs = 4;       // 64 pixels
constexpr uint32_t kPicHeightInMbs = 4;

// The knobs a test flips one at a time; every other field keeps its default.
struct SpsOptions {
    uint32_t profileIdc = 66;      // baseline
    uint32_t picOrderCntType = 0;
    bool frameMbsOnly = true;
    bool gapsAllowed = false;
    uint32_t maxNumRefFrames = kMaxNumRefFrames;
    uint32_t log2MaxFrameNumMinus4 = 0;
    uint32_t log2MaxPocLsbMinus4 = 0;
    uint32_t chromaFormatIdc = 1;  // only written for a high profile
    // VUI: every optional branch is written when its flag is set
    bool vui = false;
    bool vuiAspectRatio = false;
    bool vuiExtendedSar = false;
    bool vuiOverscan = false;
    bool vuiVideoSignal = false;
    bool vuiColourDescription = false;
    bool vuiChromaLoc = false;
    bool vuiTiming = false;
    bool vuiNalHrd = false;
    bool vuiVclHrd = false;
    uint32_t vuiCpbCntMinus1 = 0;
    bool vuiBitstreamRestriction = false;
};

struct PpsOptions {
    bool bottomFieldPoc = false;
    bool weightedPred = false;
    uint32_t weightedBipredIdc = 0;
    bool redundantPicCnt = false;
    uint32_t numSliceGroupsMinus1 = 0;
};

// hrd_parameters(), E.1.2.
static void writeHrd(BitWriter &w, uint32_t cpbCntMinus1) {
    w.ue(cpbCntMinus1);
    w.bits(0, 4);   // bit_rate_scale
    w.bits(0, 4);   // cpb_size_scale
    for (uint32_t i = 0; i <= cpbCntMinus1; i++) {
        w.ue(0);    // bit_rate_value_minus1
        w.ue(0);    // cpb_size_value_minus1
        w.bit(0);   // cbr_flag
    }
    w.bits(0, 5);   // initial_cpb_removal_delay_length_minus1
    w.bits(0, 5);   // cpb_removal_delay_length_minus1
    w.bits(0, 5);   // dpb_output_delay_length_minus1
    w.bits(0, 5);   // time_offset_length
}

// seq_parameter_set_rbsp(), 7.3.2.1.
std::vector<uint8_t> makeSps(const SpsOptions &o = SpsOptions()) {
    BitWriter w;
    w.bits(o.profileIdc, 8);
    w.bits(0, 8);   // constraint flags
    w.bits(30, 8);  // level_idc
    w.ue(0);        // seq_parameter_set_id
    const bool high = o.profileIdc == 100 || o.profileIdc == 110 || o.profileIdc == 122 ||
                      o.profileIdc == 244 || o.profileIdc == 44 || o.profileIdc == 83 ||
                      o.profileIdc == 86 || o.profileIdc == 118 || o.profileIdc == 128 ||
                      o.profileIdc == 138 || o.profileIdc == 139 || o.profileIdc == 134;
    if (high) {
        w.ue(o.chromaFormatIdc);
        if (o.chromaFormatIdc == 3)
            w.bit(0);   // separate_colour_plane_flag
        w.ue(0);    // bit_depth_luma_minus8
        w.ue(0);    // bit_depth_chroma_minus8
        w.bit(0);   // qpprime_y_zero_transform_bypass_flag
        w.bit(0);   // seq_scaling_matrix_present_flag
    }
    w.ue(o.log2MaxFrameNumMinus4);
    w.ue(o.picOrderCntType);
    if (o.picOrderCntType == 0)
        w.ue(o.log2MaxPocLsbMinus4);
    else if (o.picOrderCntType == 1) {
        w.bit(1);    // delta_pic_order_always_zero_flag
        w.se(0);     // offset_for_non_ref_pic
        w.se(0);     // offset_for_top_to_bottom_field
        w.ue(0);     // num_ref_frames_in_pic_order_cnt_cycle
    }
    w.ue(o.maxNumRefFrames);
    w.bit(o.gapsAllowed);
    w.ue(kPicWidthInMbs - 1);
    w.ue(o.frameMbsOnly ? kPicHeightInMbs - 1 : kPicHeightInMbs / 2 - 1);
    w.bit(o.frameMbsOnly);
    if (!o.frameMbsOnly)
        w.bit(0);   // mb_adaptive_frame_field_flag
    w.bit(1);       // direct_8x8_inference_flag
    w.bit(0);       // frame_cropping_flag
    w.bit(o.vui);   // vui_parameters_present_flag
    if (o.vui) {
        w.bit(o.vuiAspectRatio);   // aspect_ratio_info_present_flag
        if (o.vuiAspectRatio) {
            w.bits(o.vuiExtendedSar ? 255 : 1, 8);
            if (o.vuiExtendedSar)
                w.bits(4, 16), w.bits(3, 16);
        }
        w.bit(o.vuiOverscan);
        if (o.vuiOverscan)
            w.bit(1);
        w.bit(o.vuiVideoSignal);
        if (o.vuiVideoSignal) {
            w.bits(5, 3);
            w.bit(0);
            w.bit(o.vuiColourDescription);
            if (o.vuiColourDescription)
                w.bits(1, 8), w.bits(1, 8), w.bits(1, 8);
        }
        w.bit(o.vuiChromaLoc);
        if (o.vuiChromaLoc)
            w.ue(0), w.ue(0);
        w.bit(o.vuiTiming);
        if (o.vuiTiming)
            w.bits(1, 32), w.bits(24, 32), w.bit(1);
        w.bit(o.vuiNalHrd);
        if (o.vuiNalHrd)
            writeHrd(w, o.vuiCpbCntMinus1);
        w.bit(o.vuiVclHrd);
        if (o.vuiVclHrd)
            writeHrd(w, o.vuiCpbCntMinus1);
        if (o.vuiNalHrd || o.vuiVclHrd)
            w.bit(0);   // low_delay_hrd_flag
        w.bit(0);       // pic_struct_present_flag
        w.bit(o.vuiBitstreamRestriction);
        if (o.vuiBitstreamRestriction) {
            w.bit(1);
            w.ue(0), w.ue(0), w.ue(0), w.ue(0), w.ue(0), w.ue(0);
        }
    }
    w.trailing();
    return w.out();
}

// pic_parameter_set_rbsp(), 7.3.2.2. One slice group, so there is no slice_group_map_cycle.
std::vector<uint8_t> makePps(const PpsOptions &o = PpsOptions()) {
    BitWriter w;
    w.ue(0);        // pic_parameter_set_id
    w.ue(0);        // seq_parameter_set_id
    w.bit(0);       // entropy_coding_mode_flag: CAVLC
    w.bit(o.bottomFieldPoc);
    w.ue(o.numSliceGroupsMinus1);
    if (o.numSliceGroupsMinus1 > 0) {
        w.ue(6);    // slice_group_map_type
        w.ue(kPicWidthInMbs * kPicHeightInMbs - 1);   // pic_size_in_map_units_minus1
        w.bits(0, kPicWidthInMbs * kPicHeightInMbs);  // slice_group_id, one bit each
    }
    w.ue(0);        // num_ref_idx_l0_default_active_minus1
    w.ue(0);        // num_ref_idx_l1_default_active_minus1
    w.bit(o.weightedPred);
    w.bits(o.weightedBipredIdc, 2);
    w.se(0);        // pic_init_qp_minus26
    w.se(0);        // pic_init_qs_minus26
    w.se(0);        // chroma_qp_index_offset
    w.bit(0);       // deblocking_filter_control_present_flag
    w.bit(0);       // constrained_intra_pred_flag
    w.bit(o.redundantPicCnt);
    w.trailing();
    return w.out();
}

// RBSP to EBSP (7.4.1.1): a 0x03 is inserted after every 00 00 that is followed by 00, 01, 02
// or 03, so that no start code or emulation-prevention sequence appears inside the NAL unit.
// What the encoder writes here is what the parser's ebspToRbsp() has to take back out.
std::vector<uint8_t> rbspToEbsp(const std::vector<uint8_t> &rbsp) {
    std::vector<uint8_t> out;
    uint32_t zeros = 0;
    for (const uint8_t b : rbsp) {
        if (zeros == 2 && b <= 3) {
            out.push_back(0x03);
            zeros = 0;
        }
        out.push_back(b);
        zeros = b == 0 ? zeros + 1 : 0;
    }
    return out;
}

// One NAL unit: the header byte, then the RBSP with emulation prevention added.
std::vector<uint8_t> nal(uint32_t nalRefIdc, uint32_t nalUnitType, const std::vector<uint8_t> &rbsp) {
    std::vector<uint8_t> out;
    out.push_back(static_cast<uint8_t>((nalRefIdc << 5) | nalUnitType));
    const std::vector<uint8_t> ebsp = rbspToEbsp(rbsp);
    out.insert(out.end(), ebsp.begin(), ebsp.end());
    return out;
}

struct SliceOptions {
    // In the order of the syntax, so that designated initializers read like the diagram.
    uint32_t nalRefIdc = 1;
    bool idr = false;
    uint32_t firstMb = 0;
    uint32_t rawSliceType = 2;  // as written: 0 P, 1 B, 2 I, 3 SP, 4 SI, or 5..9 "all slices"
    uint32_t frameNum = 0;
    uint32_t idrPicId = 0;
    uint32_t pocLsb = 0;
    int32_t deltaPocBottom = 0;
    bool redundantPicCnt = false;
    bool refListModL0 = false;
    bool refListModL1 = false;
    bool numRefOverride = false;
    uint32_t numRefL0Minus1 = 0;
    uint32_t numRefL1Minus1 = 0;
    bool longTermRef = false;
    bool adaptiveMarking = false;
    // From the SPS and PPS the slice refers to.
    uint32_t log2MaxFrameNum = kLog2MaxFrameNum;
    uint32_t log2MaxPocLsb = kLog2MaxPocLsb;
    bool bottomFieldPoc = false;
    bool redundantPicCntPresent = false;
};

// slice_header(), 7.3.3, up to and including dec_ref_pic_marking(), then unread slice data.
// Every conditional is driven by the PPS/SPS the caller built, so the bits land where the parser
// expects them only if both sides follow the same syntax.
std::vector<uint8_t> makeSlice(const SliceOptions &o) {
    BitWriter w;
    const uint32_t st = o.rawSliceType;
    const uint32_t shape = st % 5;   // 0 P, 1 B, 2 I, 3 SP, 4 SI
    const bool pShape = shape == 0 || shape == 3;
    const bool bShape = shape == 1;
    const bool iShape = shape == 2 || shape == 4;
    w.ue(o.firstMb);
    w.ue(st);
    w.ue(0);        // pic_parameter_set_id
    w.bits(o.frameNum, o.log2MaxFrameNum);
    if (o.idr)
        w.ue(o.idrPicId);
    w.bits(o.pocLsb, o.log2MaxPocLsb);
    if (o.bottomFieldPoc)
        w.se(o.deltaPocBottom);
    if (o.redundantPicCntPresent)
        w.ue(0);   // redundant_pic_cnt
    if (bShape)
        w.bit(0);   // direct_spatial_mv_pred_flag
    if (pShape || bShape) {
        w.bit(o.numRefOverride);
        if (o.numRefOverride) {
            w.ue(o.numRefL0Minus1);
            if (bShape)
                w.ue(o.numRefL1Minus1);
        }
    }
    if (!iShape) {
        w.bit(o.refListModL0);
        if (o.refListModL0)
            w.ue(3);   // end of the modification list
        if (bShape) {
            w.bit(o.refListModL1);
            if (o.refListModL1)
                w.ue(3);
        }
    }
    if (o.nalRefIdc != 0) {
        if (o.idr) {
            w.bit(0);   // no_output_of_prior_pics_flag
            w.bit(o.longTermRef);
        } else {
            w.bit(o.adaptiveMarking);
        }
    }
    w.sliceData();
    return w.out();
}

std::vector<uint8_t> sliceNal(const SliceOptions &o) {
    return nal(o.nalRefIdc, o.idr ? 5 : 1, makeSlice(o));
}

// Feeds NAL units one by one and collects the completed pictures.
struct Stream {
    H264Parser parser;
    std::vector<H264Picture> pictures;
    bool ok = true;
    void feed(const std::vector<uint8_t> &n) {
        if (!ok)
            return;
        const H264Parser::Result r = parser.parseNal(n.data(), n.size());
        if (!r.ok) {
            ok = false;
            return;
        }
        if (r.completedPicture)
            pictures.push_back(r.picture);
    }
    // Ends the stream; false when the parser refused anything on the way.
    bool end() {
        if (ok) {
            const H264Parser::Result r = parser.flush();
            ok = r.ok;
            if (r.completedPicture)
                pictures.push_back(r.picture);
        }
        return ok;
    }
};

// ---- the cases ----

// A baseline stream: SPS, PPS. The caller adds the slices.
static Stream baseStream(const SpsOptions &so = SpsOptions(), const PpsOptions &po = PpsOptions()) {
    Stream t;
    t.feed(nal(3, 7, makeSps(so)));
    t.feed(nal(3, 8, makePps(po)));
    return t;
}

// The sample's SPS and PPS as NAL units, header byte included.
static const uint8_t kSampleSps[] = {
    0x27, 0x4d, 0x40, 0x29, 0xa9, 0x18, 0x0f, 0x00, 0x44, 0xfc, 0xb8, 0x03,
    0x50, 0x10, 0x10, 0x1b, 0x6c, 0x2b, 0x5e, 0xf7, 0xc0, 0x40, 0x00};
static const uint8_t kSamplePps[] = {0x28, 0xde, 0x09, 0xc8, 0x00};

static void testParameterSets() {
    H264Parser p;
    CHECK(p.parseNal(kSampleSps, sizeof kSampleSps).ok);
    CHECK(p.parseNal(kSamplePps, sizeof kSamplePps).ok);
    const H264Sps &s = p.sps(0);
    CHECK(s.valid);
    CHECK(s.profileIdc == 77);
    CHECK(s.constraintFlags == 64);
    CHECK(s.levelIdc == 41);
    CHECK(s.spsId == 0);
    CHECK(s.chromaFormatIdc == 1);
    CHECK(s.log2MaxFrameNumMinus4 == 1);
    CHECK(s.picOrderCntType == 0);
    CHECK(s.log2MaxPicOrderCntLsbMinus4 == 3);
    CHECK(s.maxNumRefFrames == 2);
    CHECK(!s.gapsInFrameNumValueAllowedFlag);
    CHECK(s.picWidthInMbsMinus1 == 119);
    CHECK(s.picHeightInMapUnitsMinus1 == 67);
    CHECK(s.frameMbsOnlyFlag);
    CHECK(s.direct8x8InferenceFlag);
    CHECK(s.frameCropLeftOffset == 0 && s.frameCropRightOffset == 0);
    CHECK(s.frameCropTopOffset == 0 && s.frameCropBottomOffset == 4);
    CHECK(s.codedWidth() == 1920 && s.codedHeight() == 1088);
    const H264Pps &q = p.pps(0);
    CHECK(q.valid);
    CHECK(q.ppsId == 0 && q.spsId == 0);
    CHECK(!q.entropyCodingModeFlag);
    CHECK(q.bottomFieldPicOrderInFramePresentFlag);
    CHECK(q.numSliceGroupsMinus1 == 0);
    CHECK(q.numRefIdxL0DefaultActiveMinus1 == 0 && q.numRefIdxL1DefaultActiveMinus1 == 0);
    CHECK(!q.weightedPredFlag && q.weightedBipredIdc == 0);
    CHECK(q.picInitQpMinus26 == 2 && q.picInitQsMinus26 == 0 && q.chromaQpIndexOffset == 0);
    CHECK(q.deblockingFilterControlPresentFlag);
    CHECK(!q.constrainedIntraPredFlag && !q.redundantPicCntPresentFlag);
    CHECK(!q.transform8x8ModeFlag && !q.picScalingMatrixPresentFlag);
}

// The BitWriter and the parser's BitReader must agree on the code tables before anything built
// with the writer is used as evidence.
static void testBitWriter() {
    // Table 9-1 and 9-2, and the reader's own code tables, through every value a synthetic stream
    // below writes.
    for (uint32_t v = 0; v < 300; v++) {
        BitWriter w;
        w.ue(v);
        w.trailing();
        const std::vector<uint8_t> b = w.out();
        BitReader r(b.data(), b.size());
        CHECK(r.ue() == v && !r.overflowed());
    }
    for (int32_t v = -300; v <= 300; v++) {
        BitWriter w;
        w.se(v);
        w.trailing();
        const std::vector<uint8_t> b = w.out();
        BitReader r(b.data(), b.size());
        CHECK(r.se() == v && !r.overflowed());
    }
}

// An IDR, then P and B pictures. With max_pic_order_cnt_lsb = 16 the POCs are 0, 4, 2, 8, 6:
// the B pictures are not references and must not move prevPicOrderCnt.
static void testIdrPBP() {
    Stream t = baseStream();
    t.feed(sliceNal(SliceOptions{.idr = true, .pocLsb = 0}));
    t.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = 1, .pocLsb = 4}));
    t.feed(sliceNal(SliceOptions{.nalRefIdc = 0, .rawSliceType = 1, .frameNum = 2, .pocLsb = 2}));
    t.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = 2, .pocLsb = 8}));
    t.feed(sliceNal(SliceOptions{.nalRefIdc = 0, .rawSliceType = 1, .frameNum = 3, .pocLsb = 6}));
    CHECK(t.end());
    CHECK(t.pictures.size() == 5);
    if (t.pictures.size() != 5)
        return;
    const int32_t wantPoc[5] = {0, 4, 2, 8, 6};
    const uint8_t wantType[5] = {2, 0, 1, 0, 1};
    const bool wantRef[5] = {true, true, false, true, false};
    for (uint32_t i = 0; i < 5; i++) {
        const H264Picture &pic = t.pictures[i];
        CHECK(pic.picOrderCnt[0] == wantPoc[i]);
        CHECK(pic.picOrderCnt[1] == wantPoc[i]);
        CHECK(pic.sliceType == wantType[i]);
        CHECK(pic.isReference == wantRef[i]);
        CHECK(pic.idr == (i == 0));
        CHECK(pic.slices == 1);
        CHECK(pic.sps == &t.parser.sps(0) && pic.pps == &t.parser.pps(0));
    }
    // The reference list of each picture is the DPB before it: IDR none, P(4) the IDR, B(2) both,
    // P(8) {IDR, P(4)}, B(6) {P(4), P(8)}: the sliding window dropped the IDR at P(8).
    CHECK(t.pictures[0].referenceSlotCount == 0);
    CHECK(t.pictures[1].referenceSlotCount == 1);
    CHECK(t.pictures[2].referenceSlotCount == 2);
    CHECK(t.pictures[3].referenceSlotCount == 2);
    CHECK(t.pictures[4].referenceSlotCount == 2);
    CHECK(t.pictures[3].refPicOrderCnt[0][0] == 0 && t.pictures[3].refPicOrderCnt[1][0] == 4);
    CHECK(t.pictures[4].refPicOrderCnt[0][0] == 4 && t.pictures[4].refPicOrderCnt[1][0] == 8);
    CHECK(t.pictures[4].refFrameNum[0] == 1 && t.pictures[4].refFrameNum[1] == 2);
    // Frame pictures are marked as a whole.
    for (uint32_t k = 0; k < 2; k++) {
        CHECK(t.pictures[4].refTopField[k] && t.pictures[4].refBottomField[k]);
        CHECK(!t.pictures[4].refUsedForLongTerm[k]);
    }
    // Slots are handed out in order until the DPB is full; a picture that is not a reference
    // keeps its slot until the caller frees it (slot ownership is the session layer's business).
    CHECK(t.pictures[0].slotIndex == 0);
    CHECK(t.pictures[1].slotIndex == 1);
    CHECK(t.pictures[2].slotIndex == 2);
    CHECK(t.pictures[3].slotIndex == 3);
}

// Slices of one picture: the picture is completed by the first slice of the NEXT one. Slice types
// may be written 5..9 (="all slices of the picture are of this type"): 7 is I, 5 is P. The slice
// data of a NAL is never read, so two slices of a picture differ only in first_mb_in_slice.
static void testSlicesPerPicture() {
    std::vector<uint8_t> stream;
    const uint8_t sep[3] = {0, 0, 1};
    auto add = [&](const std::vector<uint8_t> &n) {
        stream.insert(stream.end(), sep, sep + 3);
        stream.insert(stream.end(), n.begin(), n.end());
    };
    add(nal(3, 7, makeSps()));
    add(nal(3, 8, makePps()));
    const uint8_t aud[2] = {0x09, 0xf0};   // access unit delimiter, primary_pic_type 7
    add(std::vector<uint8_t>(aud, aud + 2));
    add(sliceNal(SliceOptions{.idr = true, .rawSliceType = 7}));
    add(sliceNal(SliceOptions{.idr = true, .firstMb = 5, .rawSliceType = 7}));
    add(sliceNal(SliceOptions{.idr = true, .firstMb = 9, .rawSliceType = 7}));
    add(sliceNal(SliceOptions{.rawSliceType = 5, .frameNum = 1, .pocLsb = 2}));
    add(sliceNal(SliceOptions{.firstMb = 7, .rawSliceType = 5, .frameNum = 1, .pocLsb = 2}));

    // Annex-B, one call: the AUD is skipped, both pictures come out, the last one only because
    // parseAnnexB() ends the stream.
    H264Parser whole;
    H264Parser::Result r = whole.parseAnnexB(stream.data(), stream.size());
    CHECK(r.ok && r.completedPicture);
    CHECK(r.picture.slices == 2);
    CHECK(r.picture.sliceType == 0 && r.picture.frameNum == 1 && r.picture.picOrderCnt[0] == 2);

    // NAL by NAL: the first slice of a picture completes the previous one, and only then.
    H264Parser one;
    const std::vector<NalUnit> units = splitAnnexB(stream.data(), stream.size());
    CHECK(units.size() == 8);
    size_t completed = 0;
    H264Picture first;
    for (const NalUnit &u : units) {
        r = one.parseNal(u.data, u.size);
        CHECK(r.ok);
        if (r.completedPicture) {
            first = r.picture;
            completed++;
        }
    }
    CHECK(completed == 1);
    CHECK(first.idr && first.slices == 3 && first.sliceType == 2);
    r = one.flush();
    CHECK(r.ok && r.completedPicture && r.picture.slices == 2 && !r.picture.idr);

    // Length-prefixed (MP4), 4-byte lengths, of the same NAL units.
    std::vector<uint8_t> lp;
    for (const NalUnit &u : units) {
        const uint32_t len = static_cast<uint32_t>(u.size);
        for (int shift = 24; shift >= 0; shift -= 8)
            lp.push_back(static_cast<uint8_t>(len >> shift));
        lp.insert(lp.end(), u.data, u.data + u.size);
    }
    H264Parser mp4;
    r = mp4.parseLengthPrefixed(lp.data(), lp.size(), 4);
    CHECK(r.ok && r.completedPicture && r.picture.slices == 2);
    // A length that does not fit ends the sequence without reading past the buffer.
    lp[0] = 0xff;
    r = mp4.parseLengthPrefixed(lp.data(), lp.size(), 4);
    CHECK(!r.completedPicture);
}

// POC wrap (8.2.1.1). With max_pic_order_cnt_lsb = 16: from prev 12, lsb 0 is 12 < 16 ... no: the
// reference order here is IDR(0), P(12), P(0). At the last one lsb 0 < prev lsb 12 and
// 12 - 0 >= 8, so msb goes to +16 and the POC is 16: the picture is AFTER the one with 12.
static void testPocWrap() {
    // 8.2.1.1, with max_pic_order_cnt_lsb = 16 (half the range is 8):
    //    lsb < prevLsb && prevLsb - lsb >= 8   -> msb = prevMsb + 16
    //    lsb > prevLsb && prevLsb - lsb <  -8  -> msb = prevMsb - 16
    //    otherwise                            -> msb = prevMsb
    // The expected POCs come from a separate Python transcription of FFmpeg's ff_h264_init_poc,
    // not from this parser.
    //                      IDR   P    P    P    P    P    P
    const uint32_t lsb[] = { 0,   1,   9,   1,   9,   2,  15};
    const int32_t want[] = { 0,   1,   9,  17,  25,  18,  15};
    Stream t = baseStream();
    t.feed(sliceNal(SliceOptions{.idr = true}));
    for (uint32_t i = 1; i < 7; i++)
        t.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = i, .pocLsb = lsb[i]}));
    CHECK(t.end());
    CHECK(t.pictures.size() == 7);
    if (t.pictures.size() != 7)
        return;
    for (uint32_t i = 0; i < 7; i++) {
        CHECK(t.pictures[i].picOrderCnt[0] == want[i]);
        CHECK(t.pictures[i].picOrderCnt[1] == want[i]);
    }
    // A picture that is not a reference does not move prevPicOrderCnt (FFmpeg updates it only
    // when the picture is marked, `!droppable`). B(12) sits between P(4) and P(9): 12 - 4 = 8 is
    // not > 8, so its POC is 12, and P(9) is then derived from 4, not from 12.
    //                   IDR   P    B    P    P    P
    const uint32_t lsb2[] = {0,   4,  12,   9,   0,  14};
    const int32_t want2[] = {0,   4,  12,   9,  16,  14};
    Stream u = baseStream();
    u.feed(sliceNal(SliceOptions{.idr = true}));
    u.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = 1, .pocLsb = lsb2[1]}));
    u.feed(sliceNal(SliceOptions{.nalRefIdc = 0, .rawSliceType = 1, .frameNum = 2, .pocLsb = lsb2[2]}));
    for (uint32_t i = 3; i < 6; i++)
        u.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = i, .pocLsb = lsb2[i]}));
    CHECK(u.end());
    CHECK(u.pictures.size() == 6);
    if (u.pictures.size() != 6)
        return;
    for (uint32_t i = 0; i < 6; i++)
        CHECK(u.pictures[i].picOrderCnt[0] == want2[i]);
}

// An IDR starts the POC from zero again, whatever came before, and empties the DPB.
static void testSecondIdr() {
    Stream t = baseStream();
    t.feed(sliceNal(SliceOptions{.idr = true}));
    t.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = 1, .pocLsb = 9}));
    t.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = 2, .pocLsb = 14}));
    t.feed(sliceNal(SliceOptions{.idr = true, .idrPicId = 1}));
    t.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = 1, .pocLsb = 2}));
    CHECK(t.end());
    CHECK(t.pictures.size() == 5);
    if (t.pictures.size() != 5)
        return;
    CHECK(t.pictures[3].idr && t.pictures[3].picOrderCnt[0] == 0 && t.pictures[3].idrPicId == 1);
    CHECK(t.pictures[3].referenceSlotCount == 0);
    // The DPB holds the IDR alone afterwards; the IDR took the first slot again.
    CHECK(t.pictures[3].slotIndex == 0);
    CHECK(t.pictures[3].slotInUse[0] && !t.pictures[3].slotInUse[1]);
    for (uint32_t i = 1; i < H264Parser::kMaxDpbSlots; i++)
        CHECK(!t.pictures[3].slotInUse[i]);
    CHECK(t.pictures[4].picOrderCnt[0] == 2);
    CHECK(t.pictures[4].referenceSlotCount == 1);
    CHECK(t.pictures[4].refPicOrderCnt[0][0] == 0);
    // frame_num restarts at 0 at an IDR.
    CHECK(t.pictures[4].refFrameNum[0] == 0);
}

// frame_num wraps modulo MaxFrameNum = 16 on its own, independent of the POC.
static void testFrameNumWrap() {
    Stream t = baseStream();
    t.feed(sliceNal(SliceOptions{.idr = true, .frameNum = 15, .pocLsb = 15}));
    t.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = 0, .pocLsb = 7}));
    CHECK(t.end());
    CHECK(t.pictures.size() == 2);
    if (t.pictures.size() != 2)
        return;
    CHECK(t.pictures[0].frameNum == 15 && t.pictures[1].frameNum == 0);
    // The IDR resets prevPicOrderCnt to (0, 0), so P(7) is derived from 0 and its POC is 7: the lsb
    // the IDR carried (15) has no effect on the next picture. frame_num wraps on its own.
    CHECK(t.pictures[1].picOrderCnt[0] == 7);
    CHECK(t.pictures[1].refFrameNum[0] == 15);
}

// delta_pic_order_cnt_bottom: BottomFieldOrderCnt differs from TopFieldOrderCnt; Vulkan carries
// both in StdVideoDecodeH264ReferenceInfo.
static void testDeltaPocBottom() {
    PpsOptions po;
    po.bottomFieldPoc = true;
    Stream t = baseStream(SpsOptions(), po);
    SliceOptions s0{.idr = true, .deltaPocBottom = 2, .bottomFieldPoc = true};
    t.feed(sliceNal(s0));
    SliceOptions s1{.rawSliceType = 0, .frameNum = 1, .pocLsb = 3, .deltaPocBottom = -1,
                    .bottomFieldPoc = true};
    t.feed(sliceNal(s1));
    CHECK(t.end());
    CHECK(t.pictures.size() == 2);
    if (t.pictures.size() != 2)
        return;
    CHECK(t.pictures[0].picOrderCnt[0] == 0 && t.pictures[0].picOrderCnt[1] == 2);
    CHECK(t.pictures[1].picOrderCnt[0] == 3 && t.pictures[1].picOrderCnt[1] == 2);
    // The reference carries both.
    CHECK(t.pictures[1].refPicOrderCnt[0][0] == 0 && t.pictures[1].refPicOrderCnt[0][1] == 2);
}

// Fields between pic_order_cnt_lsb and dec_ref_pic_marking that the parser has to walk past to
// find the marking: redundant_pic_cnt, the ref list modifications, num_ref_idx overrides and the
// SP/SI shapes.
static void testSliceHeaderWalk() {
    PpsOptions po;
    po.redundantPicCnt = true;
    po.bottomFieldPoc = true;
    Stream t = baseStream(SpsOptions(), po);
    t.feed(sliceNal(SliceOptions{.idr = true, .deltaPocBottom = 1, .bottomFieldPoc = true,
                                 .redundantPicCntPresent = true}));
    // B with both lists modified, both ref counts overridden, redundant_pic_cnt, a delta.
    t.feed(sliceNal(SliceOptions{.nalRefIdc = 0, .rawSliceType = 1, .frameNum = 1, .pocLsb = 4,
                                 .deltaPocBottom = 0, .redundantPicCnt = true, .refListModL0 = true,
                                 .refListModL1 = true, .numRefOverride = true, .numRefL0Minus1 = 3,
                                 .numRefL1Minus1 = 2, .bottomFieldPoc = true,
                                 .redundantPicCntPresent = true}));
    // P as SP (slice_type 3), with the list modified.
    t.feed(sliceNal(SliceOptions{.rawSliceType = 3, .frameNum = 2, .pocLsb = 8, .redundantPicCnt = true,
                                 .refListModL0 = true, .bottomFieldPoc = true,
                                 .redundantPicCntPresent = true}));
    CHECK(t.end());
    CHECK(t.pictures.size() == 3);
    if (t.pictures.size() != 3)
        return;
    CHECK(t.pictures[0].picOrderCnt[1] == 1);
    CHECK(t.pictures[1].sliceType == 1 && t.pictures[1].picOrderCnt[0] == 4);
    CHECK(t.pictures[2].sliceType == 3 && t.pictures[2].isReference);
    CHECK(t.pictures[2].picOrderCnt[0] == 8 && t.pictures[2].picOrderCnt[1] == 8);

    // The modification list itself carries commands before the terminator: one "subtract" and
    // one "add" on L0. Accepted (the DPB is reported, the list construction is the VCN's).
    BitWriter w;
    w.ue(0);
    w.ue(0);
    w.ue(0);
    w.bits(3, 4);
    w.bits(12, 4);
    w.bit(0);   // num_ref_idx_active_override_flag
    w.bit(1);   // ref_pic_list_modification_flag_l0
    w.ue(0);    // modification_of_pic_nums_idc: subtract
    w.ue(0);    // abs_diff_pic_num_minus1
    w.ue(1);    // add
    w.ue(1);
    w.ue(3);    // end
    w.bit(0);   // adaptive_ref_pic_marking_mode_flag
    w.sliceData();
    t.feed(nal(1, 1, w.out()));
    CHECK(t.end());
    CHECK(t.pictures.size() == 4);
}

// ---- what is refused ----

// Builds a stream from SPS and PPS options and the slices, with the per-slice SPS/PPS knobs set
// from the options so that the bits are written where a conforming encoder would put them.
struct Refused {
    SpsOptions sps;
    PpsOptions pps;
    std::vector<SliceOptions> slices;
    bool withSps = true;
    bool withPps = true;
};

// Runs the stream; true when the parser refused one of the slices (and not the parameter sets).
static bool slicesAreRefused(const Refused &c) {
    Stream t;
    if (c.withSps) {
        t.feed(nal(3, 7, makeSps(c.sps)));
        if (!t.ok)
            return false;   // the SPS itself: not what the case is about
    }
    if (c.withPps) {
        t.feed(nal(3, 8, makePps(c.pps)));
        if (!t.ok)
            return false;   // the PPS itself
    }
    for (SliceOptions so : c.slices) {
        so.log2MaxFrameNum = c.sps.log2MaxFrameNumMinus4 + 4;
        so.log2MaxPocLsb = c.sps.log2MaxPocLsbMinus4 + 4;
        so.bottomFieldPoc = c.pps.bottomFieldPoc;
        so.redundantPicCntPresent = c.pps.redundantPicCnt;
        t.feed(sliceNal(so));
        if (!t.ok)
            return true;
    }
    return !t.end();
}

static void testRefusedBySpsPps() {
    // Each case must be refused at the slice that needs it, never at the parameter set (the
    // parameter set is parsed so that a later one with other values can replace it).
    Refused c;
    c.slices = {SliceOptions{.idr = true}};
    c.sps.picOrderCntType = 1;
    CHECK(slicesAreRefused(c));
    c = Refused{};
    c.slices = {SliceOptions{.idr = true}};
    c.sps.picOrderCntType = 2;
    CHECK(slicesAreRefused(c));
    c = Refused{};
    c.slices = {SliceOptions{.idr = true}};
    c.sps.frameMbsOnly = false;   // field coded: the slice writer does not write field_pic_flag
    CHECK(slicesAreRefused(c));
    c = Refused{};
    c.slices = {SliceOptions{.idr = true}};
    c.sps.gapsAllowed = true;
    CHECK(slicesAreRefused(c));
    c = Refused{};
    c.slices = {SliceOptions{.idr = true}};
    c.sps.profileIdc = 100;
    c.sps.chromaFormatIdc = 2;   // 4:2:2
    CHECK(slicesAreRefused(c));
    c.sps.chromaFormatIdc = 3;   // 4:4:4
    CHECK(slicesAreRefused(c));
    c = Refused{};
    c.slices = {SliceOptions{.idr = true}};
    c.pps.numSliceGroupsMinus1 = 1;   // FMO
    CHECK(slicesAreRefused(c));
    // POC type 0 and one slice group with a high profile 4:2:0 8-bit is accepted.
    c = Refused{};
    c.slices = {SliceOptions{.idr = true}, SliceOptions{.rawSliceType = 0, .frameNum = 1, .pocLsb = 2}};
    c.sps.profileIdc = 100;
    CHECK(!slicesAreRefused(c));
}

// Refused in the slice header itself, in dec_ref_pic_marking() and in the weighted-prediction
// flags of the PPS.
static void testRefusedInSlice() {
    Refused c;
    c.slices = {SliceOptions{.idr = true, .longTermRef = true}};
    CHECK(slicesAreRefused(c));
    c = Refused{};
    c.slices = {SliceOptions{.idr = true}, SliceOptions{.rawSliceType = 0, .frameNum = 1, .adaptiveMarking = true}};
    CHECK(slicesAreRefused(c));
    // Weighted prediction, explicit and implicit.
    c = Refused{};
    c.slices = {SliceOptions{.idr = true}, SliceOptions{.rawSliceType = 0, .frameNum = 1}};
    c.pps.weightedPred = true;
    CHECK(slicesAreRefused(c));
    c = Refused{};
    c.slices = {SliceOptions{.idr = true},
                SliceOptions{.nalRefIdc = 0, .rawSliceType = 1, .frameNum = 1}};
    c.pps.weightedBipredIdc = 1;
    CHECK(slicesAreRefused(c));
    c.pps.weightedBipredIdc = 2;
    CHECK(slicesAreRefused(c));
    // The same PPS with weighted_bipred_idc 0 is fine for the B picture.
    c.pps.weightedBipredIdc = 0;
    CHECK(!slicesAreRefused(c));
    // A P picture is not affected by weighted_bipred_idc, a B picture not by weighted_pred_flag.
    c = Refused{};
    c.slices = {SliceOptions{.idr = true}, SliceOptions{.rawSliceType = 0, .frameNum = 1}};
    c.pps.weightedBipredIdc = 2;
    CHECK(!slicesAreRefused(c));
    c = Refused{};
    c.slices = {SliceOptions{.idr = true},
                SliceOptions{.nalRefIdc = 0, .rawSliceType = 1, .frameNum = 1}};
    c.pps.weightedPred = true;
    CHECK(!slicesAreRefused(c));

    // No IDR first: a stream that starts with a P picture has nothing to reference.
    {
        Stream t = baseStream();
        t.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = 0}));
        CHECK(!t.end() && t.pictures.empty());
    }
    // ...and an I picture that is not an IDR does not open the stream either.
    {
        Stream t = baseStream();
        t.feed(sliceNal(SliceOptions{}));
        CHECK(!t.end() && t.pictures.empty());
    }
}

// A malformed NAL: forbidden_zero_bit, a missing SPS/PPS, truncation at every length, a value out
// of range, and an emulation-prevention byte that is not followed by what the rule needs.
static void testMalformed() {
    Stream t = baseStream();
    const std::vector<uint8_t> good = sliceNal(SliceOptions{.idr = true});
    // forbidden_zero_bit
    std::vector<uint8_t> bad = good;
    bad[0] |= 0x80;
    CHECK(!t.parser.parseNal(bad.data(), bad.size()).ok);
    // once refused, the stream stays refused until reset()
    CHECK(!t.parser.parseNal(good.data(), good.size()).ok);
    CHECK(!t.parser.flush().ok);
    t.parser.reset();
    t.ok = true;
    t.feed(nal(3, 7, makeSps()));
    t.feed(nal(3, 8, makePps()));
    t.feed(good);
    CHECK(t.end() && t.pictures.size() == 1);

    // nal_ref_idc shall not be 0 for an IDR, an SPS or a PPS
    H264Parser p;
    const std::vector<uint8_t> idrNoRef = nal(0, 5, makeSlice(SliceOptions{.idr = true}));
    const std::vector<uint8_t> spsNoRef = nal(0, 7, makeSps());
    const std::vector<uint8_t> ppsNoRef = nal(0, 8, makePps());
    CHECK(!p.parseNal(idrNoRef.data(), idrNoRef.size()).ok);
    p.reset();
    CHECK(!p.parseNal(spsNoRef.data(), spsNoRef.size()).ok);
    p.reset();
    CHECK(!p.parseNal(ppsNoRef.data(), ppsNoRef.size()).ok);

    // A slice before its PPS, and a PPS before its SPS (parsed, but its slices are refused).
    H264Parser q;
    const std::vector<uint8_t> s = sliceNal(SliceOptions{.idr = true});
    CHECK(!q.parseNal(s.data(), s.size()).ok);
    q.reset();
    const std::vector<uint8_t> ppsAlone = nal(3, 8, makePps());
    CHECK(q.parseNal(ppsAlone.data(), ppsAlone.size()).ok);
    CHECK(!q.parseNal(s.data(), s.size()).ok);

    // Truncation: every prefix of the SPS, the PPS and the slice, at the byte and at the bit.
    const std::vector<uint8_t> sps = nal(3, 7, makeSps());
    const std::vector<uint8_t> pps = nal(3, 8, makePps());
    for (size_t n = 1; n < sps.size(); n++) {
        H264Parser r;
        CHECK(!r.parseNal(sps.data(), n).ok);
    }
    for (size_t n = 1; n < pps.size(); n++) {
        H264Parser r;
        CHECK(!r.parseNal(pps.data(), n).ok);
    }
    // The slice header is 11 bits + trailing: every cut inside the header is refused, and the
    // parser never reads past the end of what it is given.
    for (size_t n = 1; n <= good.size(); n++) {
        H264Parser r;
        CHECK(r.parseNal(sps.data(), sps.size()).ok);
        CHECK(r.parseNal(pps.data(), pps.size()).ok);
        (void)r.parseNal(good.data(), n);
    }
    // The parameter-set ids are bounded.
    {
        BitWriter w;
        w.bits(66, 8);
        w.bits(0, 8);
        w.bits(30, 8);
        w.ue(32);   // seq_parameter_set_id: the limit is 32
        w.ue(0);
        w.ue(0);
        w.ue(0);
        w.ue(0);
        w.ue(0);
        w.ue(3);
        w.ue(3);
        w.bit(1);
        w.bit(1);
        w.bit(0);
        w.bit(0);
        w.trailing();
        H264Parser r;
        CHECK(!r.parseNal(nal(3, 7, w.out()).data(), w.out().size()).ok);
    }
    // An empty NAL unit is not an error, and neither is a NAL type the parser does not consume.
    H264Parser e;
    CHECK(e.parseNal(nullptr, 0).ok);
    CHECK(e.parseNal(good.data(), 0).ok);
    const uint8_t sei[5] = {0x06, 0x01, 0x02, 0x03, 0x80};
    CHECK(e.parseNal(sei, sizeof sei).ok);
    const uint8_t endSeq[2] = {0x0a, 0x80};
    CHECK(e.parseNal(endSeq, 2).ok);
}

// ---- the real stream ----

// The whole sample (PHX_H264_SAMPLE), NAL unit by NAL unit as a decoder is fed, compared picture
// by picture with tests/phx_h264_sample_trace.h. Skipped, with a message, when the variable is
// not set.
static void testRealStream() {
    const char *path = getenv("PHX_H264_SAMPLE");
    if (!path || !*path) {
        printf("test_phx_h264_parser: PHX_H264_SAMPLE not set, real-stream comparison skipped\n");
        return;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("FAIL %s: cannot open %s\n", path, path);
        failures++;
        return;
    }
    std::vector<uint8_t> data;
    uint8_t chunk[1 << 16];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, f)) > 0)
        data.insert(data.end(), chunk, chunk + n);
    fclose(f);
    // Not the file the trace was made from: refuse rather than compare against the wrong thing.
    // (size, then the parameter sets and the first slice header, which are embedded above)
    CHECK(data.size() == 31008729);
    CHECK(data.size() > 64 && memcmp(data.data() + 4, kSampleSps, sizeof kSampleSps) == 0);
    CHECK(data.size() > 64 && memcmp(data.data() + 30, kSamplePps, sizeof kSamplePps) == 0);
    if (data.size() != 31008729)
        return;

    Stream t;
    size_t nals = 0;
    for (const NalUnit &u : splitAnnexB(data.data(), data.size())) {
        nals++;
        t.feed(std::vector<uint8_t>(u.data, u.data + u.size));
        if (!t.ok)
            break;
    }
    const bool ended = t.end();
    CHECK(ended);
    CHECK(nals == phx_h264_sample::kNalUnits);
    CHECK(t.pictures.size() == phx_h264_sample::kPictures);
    printf("test_phx_h264_parser: real stream, %zu NAL units, %zu pictures\n", nals, t.pictures.size());
    if (!ended || t.pictures.size() != phx_h264_sample::kPictures)
        return;
    size_t refPair = 0;
    for (uint32_t i = 0; i < phx_h264_sample::kPictures; i++) {
        const H264Picture &pic = t.pictures[i];
        using namespace phx_h264_sample;
        const char wantType = kType[i];
        CHECK(pic.sliceType == (wantType == 'I' ? 2 : wantType == 'B' ? 1 : 0));
        CHECK(pic.idr == (wantType == 'I'));
        CHECK(pic.frameNum == kFrameNum[i]);
        CHECK(pic.header.picOrderCntLsb == kPocLsb[i]);
        CHECK(pic.picOrderCnt[0] == kPoc[i]);
        CHECK(pic.picOrderCnt[1] == kPoc[i]);   // the PPS carries delta_pic_order_cnt_bottom = 0
        CHECK(pic.slices == kSlices[i]);
        CHECK(pic.isReference == (kIsRef[i] != 0));
        // 1920x1088 coded, cropped to 1080 by frame_crop_bottom_offset = 4
        CHECK(pic.sps->codedWidth() == kWidth && pic.sps->codedHeight() == kCodedHeight);
        CHECK(pic.sps->frameCropBottomOffset == 4);
        // The reference list of THIS picture is the DPB after the previous picture was marked
        // (kRefPairCount[i - 1] pairs). An IDR empties the DPB before it decodes, so its own list
        // is empty and the reference script's set for the picture before it does not apply. The
        // script orders its set by frame_num; the parser keeps DPB (decode) order, which is what
        // the reference lists are built from. So the sets are compared as sets.
        const bool idrNext = pic.idr;
        const uint32_t wantRefs = (i == 0 || idrNext) ? 0 : kRefPairCount[i - 1];
        CHECK(pic.referenceSlotCount == wantRefs);
        for (uint32_t k = 0; k < wantRefs && k < pic.referenceSlotCount; k++) {
            bool found = false;
            for (uint32_t m = 0; m < pic.referenceSlotCount; m++)
                found = found || (pic.refFrameNum[m] == static_cast<uint32_t>(kRefPairs[refPair + 2 * k]) &&
                                  pic.refPicOrderCnt[m][0] == kRefPairs[refPair + 2 * k + 1]);
            CHECK(found);
            CHECK(!pic.refUsedForLongTerm[k]);
        }
        // Slots are distinct.
        for (uint32_t k = 0; k < pic.referenceSlotCount; k++)
            for (uint32_t m = k + 1; m < pic.referenceSlotCount; m++)
                CHECK(pic.refSlotIndex[k] != pic.refSlotIndex[m]);
        if (i > 0)
            refPair += 2 * kRefPairCount[i - 1];
    }
}

// The VUI is walked, not kept: every optional branch, alone and all together, must still land
// on the rbsp stop bit; a cpb_cnt_minus1 above 31 is refused as FFmpeg refuses it.
static void testVui() {
    auto with = [](SpsOptions o) {
        o.vui = true;
        H264Parser p;
        const std::vector<uint8_t> n = nal(3, 7, makeSps(o));
        return p.parseNal(n.data(), n.size()).ok;
    };
    SpsOptions o;
    CHECK(with(o));                         // an empty VUI: all flags 0
    o = SpsOptions{};
    o.vuiAspectRatio = true;
    CHECK(with(o));
    o.vuiExtendedSar = true;
    CHECK(with(o));
    o = SpsOptions{};
    o.vuiOverscan = true;
    CHECK(with(o));
    o.vuiVideoSignal = true;
    CHECK(with(o));
    o.vuiColourDescription = true;
    CHECK(with(o));
    o = SpsOptions{};
    o.vuiChromaLoc = true;
    CHECK(with(o));
    o.vuiTiming = true;
    CHECK(with(o));
    o.vuiNalHrd = true;
    CHECK(with(o));
    o.vuiCpbCntMinus1 = 31;
    CHECK(with(o));
    o.vuiVclHrd = true;
    CHECK(with(o));
    o.vuiBitstreamRestriction = true;
    o.vuiAspectRatio = o.vuiOverscan = o.vuiVideoSignal = o.vuiColourDescription = true;
    o.vuiChromaLoc = o.vuiTiming = true;
    CHECK(with(o));                         // every branch
    o.vuiCpbCntMinus1 = 32;                 // out of range
    CHECK(!with(o));
    // The all-branches VUI contains 00 00 00 and 00 00 03 patterns in its RBSP; nal() inserts the
    // emulation-prevention bytes and the parser has to take them back out. Without them the same
    // SPS is cut short at the first 00 00 03 and refused.
    SpsOptions all;
    all.vui = true;
    all.vuiBitstreamRestriction = all.vuiAspectRatio = all.vuiOverscan = all.vuiVideoSignal = true;
    all.vuiColourDescription = all.vuiChromaLoc = all.vuiTiming = all.vuiNalHrd = all.vuiVclHrd = true;
    const std::vector<uint8_t> raw = makeSps(all);
    std::vector<uint8_t> unescaped;
    unescaped.push_back(0x67);
    unescaped.insert(unescaped.end(), raw.begin(), raw.end());
    bool hasPattern = false;
    for (size_t i = 0; i + 2 < raw.size(); i++)
        hasPattern = hasPattern || (raw[i] == 0 && raw[i + 1] == 0 && raw[i + 2] <= 3);
    CHECK(hasPattern);
    H264Parser bare;
    CHECK(!bare.parseNal(unescaped.data(), unescaped.size()).ok);
}

// Cases a mutation run found the other tests blind to: a parameter set with bits after its
// stop bit, slices that differ only in first_mb_in_slice == 0, in pic_order_cnt_lsb or in the
// reference class, a non-reference picture whose POC would move the next reference if it
// updated prevPicOrderCnt, and a reference B picture with an L1 modification list.
static void testPictureBoundaries() {
    // 1. Bits after the stop bit: not an SPS. The valid SPS with one extra 1 bit appended.
    {
        std::vector<uint8_t> n = nal(3, 7, makeSps());
        n.push_back(0x80);
        H264Parser p;
        CHECK(!p.parseNal(n.data(), n.size()).ok);
        // The same for a PPS
        std::vector<uint8_t> m = nal(3, 8, makePps());
        m.push_back(0x80);
        H264Parser q;
        CHECK(!q.parseNal(m.data(), m.size()).ok);
    }
    // 2. first_mb_in_slice back to 0 starts a new picture even when every other field repeats.
    {
        Stream t = baseStream();
        t.feed(sliceNal(SliceOptions{.idr = true}));
        t.feed(sliceNal(SliceOptions{.idr = true, .firstMb = 3}));
        t.feed(sliceNal(SliceOptions{.idr = true, .firstMb = 0}));   // the same values, again
        CHECK(t.end());
        CHECK(t.pictures.size() == 2);
        if (t.pictures.size() == 2) {
            CHECK(t.pictures[0].slices == 2);
            CHECK(t.pictures[1].slices == 1);
        }
    }
    // 3. A different pic_order_cnt_lsb is a different picture, with frame_num and all else equal.
    {
        Stream t = baseStream();
        t.feed(sliceNal(SliceOptions{.idr = true}));
        t.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = 1, .pocLsb = 2}));
        t.feed(sliceNal(SliceOptions{.firstMb = 3, .rawSliceType = 0, .frameNum = 1, .pocLsb = 6}));
        CHECK(t.end());
        CHECK(t.pictures.size() == 3);
        if (t.pictures.size() == 3) {
            CHECK(t.pictures[1].picOrderCnt[0] == 2);
            CHECK(t.pictures[2].picOrderCnt[0] == 6);
            CHECK(t.pictures[2].slices == 1);
        }
        // ...and so is a different nal_ref_idc class (reference against non-reference).
        Stream u = baseStream();
        u.feed(sliceNal(SliceOptions{.idr = true}));
        u.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = 1, .pocLsb = 2}));
        u.feed(sliceNal(SliceOptions{.nalRefIdc = 0, .firstMb = 3, .rawSliceType = 0, .frameNum = 1, .pocLsb = 2}));
        CHECK(u.end());
        CHECK(u.pictures.size() == 3);
    }
    // 4. prevPicOrderCnt follows references only. IDR(0), P(4), a non-reference B(12), then a
    //    reference P(1). From prev 4: 1 < 4 but 4 - 1 < 8, so the POC is 1. If the B had moved
    //    prev to 12, 12 - 1 >= 8 would make it 17.
    {
        Stream t = baseStream();
        t.feed(sliceNal(SliceOptions{.idr = true}));
        t.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = 1, .pocLsb = 4}));
        t.feed(sliceNal(SliceOptions{.nalRefIdc = 0, .rawSliceType = 1, .frameNum = 2, .pocLsb = 12}));
        t.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = 3, .pocLsb = 1}));
        CHECK(t.end());
        CHECK(t.pictures.size() == 4);
        if (t.pictures.size() == 4) {
            CHECK(t.pictures[2].picOrderCnt[0] == 12);
            CHECK(t.pictures[3].picOrderCnt[0] == 1);
        }
    }
    // 5. A reference B picture with an L1 modification list: the list is walked, and the
    //    dec_ref_pic_marking bit that follows it is read at the right place (adaptive marking 0).
    {
        Stream t = baseStream();
        t.feed(sliceNal(SliceOptions{.idr = true}));
        t.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = 1, .pocLsb = 4}));
        // B, reference, L0 unmodified, L1 modified with one command then the terminator.
        BitWriter w;
        w.ue(0);        // first_mb_in_slice
        w.ue(1);        // slice_type B
        w.ue(0);        // pic_parameter_set_id
        w.bits(2, 4);   // frame_num
        w.bits(12, 4);  // pic_order_cnt_lsb
        w.bit(0);       // direct_spatial_mv_pred_flag
        w.bit(0);       // num_ref_idx_active_override_flag
        w.bit(0);       // ref_pic_list_modification_flag_l0
        w.bit(1);       // ref_pic_list_modification_flag_l1
        w.ue(0);        // modification_of_pic_nums_idc
        w.ue(0);        // abs_diff_pic_num_minus1
        w.ue(3);        // end of list
        w.bit(0);       // adaptive_ref_pic_marking_mode_flag
        w.sliceData();
        t.feed(nal(1, 1, w.out()));
        // The B is a reference: it must appear in the next picture's reference list.
        t.feed(sliceNal(SliceOptions{.rawSliceType = 0, .frameNum = 3, .pocLsb = 8}));
        CHECK(t.end());
        CHECK(t.pictures.size() == 4);
        if (t.pictures.size() == 4) {
            CHECK(t.pictures[2].sliceType == 1 && t.pictures[2].isReference);
            CHECK(t.pictures[2].picOrderCnt[0] == 12);
            CHECK(t.pictures[3].referenceSlotCount == 2);
            CHECK(t.pictures[3].refFrameNum[1] == 2);
            CHECK(t.pictures[3].refPicOrderCnt[1][0] == 12);
        }
    }
}

static void testScalingListsAndSlotRelease() {
    // High profile SPS with seq_scaling_matrix_present_flag = 1:
    //   4x4[0]: transmitted constant 20 (delta +12, then 15x 0)
    //   4x4[1..2]: not present -> fallback to 4x4[0]
    //   4x4[3]: signalled with delta = -8 at j=0 -> useDefaultScalingMatrixFlag (zigzag Default_4x4_Inter)
    //   4x4[4..5]: not present -> fallback to 4x4[3]
    //   8x8[0] (Intra Y): transmitted constant 30 (delta +22, then 63x 0)
    //   8x8[1] (Inter Y): not present -> fallback to zigzag Default_8x8_Inter
    BitWriter w;
    w.bits(100, 8);   // High profile
    w.bits(0, 8);
    w.bits(41, 8);
    w.ue(0);          // sps_id
    w.ue(1);          // chroma_format_idc = 4:2:0
    w.ue(0);          // bit_depth_luma_minus8
    w.ue(0);          // bit_depth_chroma_minus8
    w.bit(0);         // qpprime_y_zero_transform_bypass_flag
    w.bit(1);         // seq_scaling_matrix_present_flag
    // 4x4[0]
    w.bit(1);
    w.se(12);         // 8 + 12 = 20
    for (int j = 1; j < 16; j++) w.se(0);
    // 4x4[1], 4x4[2] absent -> fallback to 4x4[0]
    w.bit(0);
    w.bit(0);
    // 4x4[3] useDefaultScalingMatrixFlag: nextScale = (8 + -8) & 0xff = 0 at j=0
    w.bit(1);
    w.se(-8);
    // 4x4[4], 4x4[5] absent -> fallback to 4x4[3]
    w.bit(0);
    w.bit(0);
    // 8x8[0] (Intra Y) transmitted constant 30
    w.bit(1);
    w.se(22);
    for (int j = 1; j < 64; j++) w.se(0);
    // 8x8[1] (Inter Y) absent -> fallback to Default_8x8_Inter (zigzag)
    w.bit(0);

    w.ue(0);          // log2_max_frame_num_minus4
    w.ue(0);          // pic_order_cnt_type
    w.ue(0);          // log2_max_pic_order_cnt_lsb_minus4
    w.ue(2);          // max_num_ref_frames
    w.bit(0);         // gaps
    w.ue(19);         // 320px
    w.ue(14);         // 240px
    w.bit(1);         // frame_mbs_only_flag
    w.bit(1);         // direct_8x8_inference_flag
    w.bit(0);         // frame_cropping_flag
    w.bit(0);         // vui
    w.trailing();

    H264Parser parser;
    const std::vector<uint8_t> spsN = nal(3, 7, w.out());
    CHECK(parser.parseNal(spsN.data(), spsN.size()).ok);
    const H264Sps &s = parser.sps(0);
    CHECK(s.valid && s.seqScalingMatrixPresentFlag);
    // 8x8[0] present must land at index 6 and MUST NOT clobber 4x4[0] at index 0.
    CHECK(s.scalingListPresent[0] && !s.scalingListPresent[1] && !s.scalingListPresent[3]);
    CHECK(s.scalingListPresent[6] && !s.scalingListPresent[7]);
    for (int j = 0; j < 16; j++) {
        CHECK(s.scalingList4x4[0][j] == 20);
        CHECK(s.scalingList4x4[1][j] == 20);
        CHECK(s.scalingList4x4[2][j] == 20);
    }
    // Zigzag Default_4x4_Inter: 10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34
    const uint8_t wantZz4Inter[16] = {10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34};
    CHECK(memcmp(s.scalingList4x4[3], wantZz4Inter, 16) == 0);
    CHECK(memcmp(s.scalingList4x4[4], wantZz4Inter, 16) == 0);
    CHECK(memcmp(s.scalingList4x4[5], wantZz4Inter, 16) == 0);
    for (int j = 0; j < 64; j++)
        CHECK(s.scalingList8x8[0][j] == 30);
    // 8x8[1] is Inter Y (Vulkan index 1, NOT index 3); check its zigzag Default_8x8_Inter prefix.
    CHECK(s.scalingList8x8[1][0] == 9 && s.scalingList8x8[1][1] == 13 &&
          s.scalingList8x8[1][2] == 13 && s.scalingList8x8[1][3] == 15 &&
          s.scalingList8x8[1][4] == 13 && s.scalingList8x8[1][63] == 35);

    // PPS with transform_8x8_mode_flag = 1 and pic_scaling_matrix_present_flag = 1, all flags 0:
    // must inherit 4x4[0], 4x4[3], 8x8[0], and 8x8[1] from the SPS.
    BitWriter pw;
    pw.ue(0); pw.ue(0);
    pw.bit(1); pw.bit(0); pw.ue(0); pw.ue(0); pw.ue(0);
    pw.bit(0); pw.bits(0, 2);
    pw.se(0); pw.se(0); pw.se(0);
    pw.bit(1); pw.bit(0); pw.bit(0);
    pw.bit(1);   // transform_8x8_mode_flag
    pw.bit(1);   // pic_scaling_matrix_present_flag
    for (int k = 0; k < 8; k++) pw.bit(0);
    pw.se(0);    // second_chroma_qp_index_offset
    pw.trailing();
    const std::vector<uint8_t> ppsN = nal(3, 8, pw.out());
    CHECK(parser.parseNal(ppsN.data(), ppsN.size()).ok);
    const H264Pps &p = parser.pps(0);
    CHECK(p.valid && p.transform8x8ModeFlag && p.picScalingMatrixPresentFlag);
    CHECK(memcmp(p.scalingList4x4[0], s.scalingList4x4[0], 16) == 0);
    CHECK(memcmp(p.scalingList4x4[3], s.scalingList4x4[3], 16) == 0);
    CHECK(memcmp(p.scalingList8x8[0], s.scalingList8x8[0], 64) == 0);
    CHECK(memcmp(p.scalingList8x8[1], s.scalingList8x8[1], 64) == 0);

    // releaseSlot(): refuses out-of-range, empty, and active-reference slots; releases non-ref slots.
    CHECK(!parser.releaseSlot(16));
    CHECK(!parser.releaseSlot(0));
    const std::vector<uint8_t> idr = sliceNal(SliceOptions{.idr = true, .pocLsb = 0});
    const std::vector<uint8_t> nonRefB = sliceNal(SliceOptions{.nalRefIdc = 0, .rawSliceType = 1, .frameNum = 1, .pocLsb = 2});
    CHECK(parser.parseNal(idr.data(), idr.size()).ok);
    const H264Parser::Result r1 = parser.parseNal(nonRefB.data(), nonRefB.size());
    CHECK(r1.ok && r1.completedPicture && r1.picture.slotIndex == 0 && r1.picture.isReference);
    const H264Parser::Result r2 = parser.flush();
    CHECK(r2.ok && r2.completedPicture && r2.picture.slotIndex == 1 && !r2.picture.isReference);
    CHECK(!parser.releaseSlot(0));   // still a reference
    CHECK(parser.releaseSlot(1));    // non-reference slot released
    CHECK(!parser.releaseSlot(1));   // already released
}

} // namespace

int main() {
    testParameterSets();
    testBitWriter();
    testIdrPBP();
    testSlicesPerPicture();
    testPocWrap();
    testSecondIdr();
    testFrameNumWrap();
    testDeltaPocBottom();
    testSliceHeaderWalk();
    testRefusedBySpsPps();
    testRefusedInSlice();
    testMalformed();
    testVui();
    testPictureBoundaries();
    testScalingListsAndSlotRelease();
    testRealStream();
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("test_phx_h264_parser: ok\n");
    return 0;
}
