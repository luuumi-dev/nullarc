//
//  test_phx_hevc_parser.cpp — unit tests for HevcParser (VPS, SPS, PPS, scaling lists, short-term
//  RPS with inter-RPS prediction, inline slice RPS, long-term RPS, POC wrap, multi-slice, tiles,
//  and malformed/unsupported bitstream refusal).
//
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "vcn/phx_hevc_parser.h"

using namespace phx_vcn;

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
                                   uint8_t layerId = 0, uint8_t temporalIdPlus1 = 1) {
    std::vector<uint8_t> out;
    out.push_back(static_cast<uint8_t>(((nalType & 0x3fu) << 1) | ((layerId >> 5) & 0x01u)));
    out.push_back(static_cast<uint8_t>(((layerId & 0x1fu) << 3) | (temporalIdPlus1 & 0x07u)));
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

void writePtl(BitWriter &w, uint8_t profileIdc, uint8_t levelIdc) {
    w.u(0, 2);             // general_profile_space
    w.bit(0);              // general_tier_flag
    w.u(profileIdc, 5);    // general_profile_idc (1=Main, 2=Main10)
    w.u(0x60000000u, 32);  // general_profile_compatibility_flag
    w.u(0, 32);            // constraint flags hi
    w.u(0, 16);            // constraint flags lo
    w.u(levelIdc, 8);      // general_level_idc (120 = level 4.0)
}

std::vector<uint8_t> buildVps(uint8_t profileIdc = 1, uint8_t levelIdc = 120) {
    BitWriter w;
    w.u(0, 4);      // vps_video_parameter_set_id
    w.u(3, 2);      // base_layer_internal + available
    w.u(0, 6);      // vps_max_layers_minus1
    w.u(0, 3);      // vps_max_sub_layers_minus1
    w.bit(1);       // vps_temporal_id_nesting_flag
    w.u(0xffffu, 16);
    writePtl(w, profileIdc, levelIdc);
    w.bit(0);       // vps_sub_layer_ordering_info_present_flag
    w.ue(4);        // max_dec_pic_buffering_minus1
    w.ue(2);        // max_num_reorder_pics
    w.ue(0);        // max_latency_increase_plus1
    w.u(0, 6);      // vps_max_layer_id
    w.ue(0);        // vps_num_layer_sets_minus1
    w.bit(0);       // vps_timing_info_present_flag
    w.bit(0);       // vps_extension_flag
    w.trailingBits();
    return rbspToHevcNal(32, w.bytes);
}

struct SpsOptions {
    uint8_t profileIdc = 1;
    uint8_t chromaFormatIdc = 1;
    uint32_t width = 1920;
    uint32_t height = 1088;
    bool confWin = true;
    uint32_t cropBottom = 4;   // 1088 - 8 = 1080
    uint8_t bitDepthMinus8 = 0;
    uint8_t log2MaxPocLsbMinus4 = 4;   // MaxPocLsb = 256
    uint8_t maxDecBuffMinus1 = 4;
    uint8_t maxReorder = 2;
    bool scalingListEnabled = false;
    bool spsScalingListPresent = false;
    bool includeInterPredictedStRps = false;
    bool longTermPresent = false;
    uint32_t ltPocLsb0 = 0;
};

std::vector<uint8_t> buildSps(const SpsOptions &opt) {
    BitWriter w;
    w.u(0, 4);      // sps_video_parameter_set_id
    w.u(0, 3);      // sps_max_sub_layers_minus1
    w.bit(1);       // sps_temporal_id_nesting_flag
    writePtl(w, opt.profileIdc, 120);
    w.ue(0);        // sps_seq_parameter_set_id
    w.ue(opt.chromaFormatIdc);
    if (opt.chromaFormatIdc == 3)
        w.bit(0);
    w.ue(opt.width);
    w.ue(opt.height);
    w.bit(opt.confWin ? 1u : 0u);
    if (opt.confWin) {
        w.ue(0);
        w.ue(0);
        w.ue(0);
        w.ue(opt.cropBottom);
    }
    w.ue(opt.bitDepthMinus8);
    w.ue(opt.bitDepthMinus8);
    w.ue(opt.log2MaxPocLsbMinus4);
    w.bit(0);       // sps_sub_layer_ordering_info_present_flag
    w.ue(opt.maxDecBuffMinus1);
    w.ue(opt.maxReorder);
    w.ue(0);
    w.ue(0);        // log2_min_luma_coding_block_size_minus3 -> 8
    w.ue(3);        // log2_diff_max_min_luma_coding_block_size -> 64
    w.ue(0);        // log2_min_luma_transform_block_size_minus2 -> 4
    w.ue(3);        // log2_diff_max_min_luma_transform_block_size -> 32
    w.ue(2);        // max_transform_hierarchy_depth_inter
    w.ue(2);        // max_transform_hierarchy_depth_intra
    w.bit(opt.scalingListEnabled ? 1u : 0u);
    if (opt.scalingListEnabled) {
        w.bit(opt.spsScalingListPresent ? 1u : 0u);
        if (opt.spsScalingListPresent) {
            for (uint32_t sizeId = 0; sizeId < 4; sizeId++) {
                const uint32_t step = (sizeId == 3) ? 3u : 1u;
                for (uint32_t matrixId = 0; matrixId < 6; matrixId += step) {
                    if (sizeId == 0 && matrixId == 0) {
                        w.bit(1);   // explicit 4x4 list 0: constant 20
                        w.se(12);   // 8 + 12 = 20
                        for (uint32_t k = 1; k < 16; k++)
                            w.se(0);
                    } else if (sizeId == 0 && matrixId == 1) {
                        w.bit(0);
                        w.ue(1);    // copy from matrixId 0 -> all 20
                    } else if (sizeId == 2 && matrixId == 0) {
                        w.bit(1);   // explicit 16x16 list 0 with dc = 24
                        w.se(16);   // dc_minus8 = 16 -> 24
                        w.se(1);    // first coef = 25
                        for (uint32_t k = 1; k < 64; k++)
                            w.se(0);
                    } else if (sizeId == 3 && matrixId == 3) {
                        w.bit(1);   // explicit 32x32 inter list with dc = 30
                        w.se(22);   // dc_minus8 = 22 -> 30
                        w.se(2);    // first coef = 32
                        for (uint32_t k = 1; k < 64; k++)
                            w.se(0);
                    } else {
                        w.bit(0);
                        w.ue(0);    // default list
                    }
                }
            }
        }
    }
    w.bit(1);       // amp_enabled_flag
    w.bit(1);       // sample_adaptive_offset_enabled_flag
    w.bit(0);       // pcm_enabled_flag

    // Short-term RPS sets:
    // [0]: S0 = {-2}, S1 = {} (P-frame referencing POC - 2)
    // [1]: S0 = {-1}, S1 = {+1} (B-frame referencing POC - 1 and POC + 1)
    // [2] (optional): inter-RPS predicted from [1] with deltaRps = -1 -> S0 = {-1, -2}
    const uint32_t numStRps = opt.includeInterPredictedStRps ? 3u : 2u;
    w.ue(numStRps);
    // Set 0:
    w.ue(1); w.ue(0);
    w.ue(1); w.bit(1);   // delta_poc_s0 = -2, used = 1
    // Set 1:
    w.bit(0);            // inter_ref_pic_set_prediction_flag = 0
    w.ue(1); w.ue(1);
    w.ue(0); w.bit(1);   // delta_poc_s0 = -1, used = 1
    w.ue(0); w.bit(1);   // delta_poc_s1 = +1, used = 1
    if (opt.includeInterPredictedStRps) {
        w.bit(1);        // inter_ref_pic_set_prediction_flag = 1
        w.bit(1);        // delta_rps_sign = 1 (negative)
        w.ue(0);         // abs_delta_rps_minus1 = 0 -> deltaRps = -1
        w.bit(1);        // j=0: used=1 (-2)
        w.bit(0); w.bit(0); // j=1: used=0, use_delta=0 (drop 0)
        w.bit(1);        // j=2: used=1 (-1)
    }

    w.bit(opt.longTermPresent ? 1u : 0u);
    if (opt.longTermPresent) {
        w.ue(1);   // num_long_term_ref_pics_sps = 1
        w.u(opt.ltPocLsb0, opt.log2MaxPocLsbMinus4 + 4u);
        w.bit(1);  // used_by_curr_pic_lt_sps_flag[0]
    }
    w.bit(1);      // sps_temporal_mvp_enabled_flag
    w.bit(1);      // strong_intra_smoothing_enabled_flag
    w.bit(0);      // vui_parameters_present_flag
    w.bit(0);      // sps_extension_present_flag
    w.trailingBits();
    return rbspToHevcNal(33, w.bytes);
}

std::vector<uint8_t> buildPps(bool tiles = false, uint32_t tileColsMinus1 = 0, uint32_t tileRowsMinus1 = 0,
                              bool uniformTiles = true) {
    BitWriter w;
    w.ue(0);       // pps_pic_parameter_set_id
    w.ue(0);       // pps_seq_parameter_set_id
    w.bit(1);      // dependent_slice_segments_enabled_flag
    w.bit(0);      // output_flag_present_flag
    w.u(0, 3);     // num_extra_slice_header_bits
    w.bit(1);      // sign_data_hiding_enabled_flag
    w.bit(0);      // cabac_init_present_flag
    w.ue(2);       // num_ref_idx_l0_default_active_minus1
    w.ue(1);       // num_ref_idx_l1_default_active_minus1
    w.se(-2);      // init_qp_minus26
    w.bit(0);      // constrained_intra_pred_flag
    w.bit(1);      // transform_skip_enabled_flag
    w.bit(1);      // cu_qp_delta_enabled_flag
    w.ue(1);       // diff_cu_qp_delta_depth
    w.se(-1);      // pps_cb_qp_offset
    w.se(2);       // pps_cr_qp_offset
    w.bit(0);      // pps_slice_chroma_qp_offsets_present_flag
    w.bit(0);      // weighted_pred_flag
    w.bit(0);      // weighted_bipred_flag
    w.bit(0);      // transquant_bypass_enabled_flag
    w.bit(tiles ? 1u : 0u);
    w.bit(0);      // entropy_coding_sync_enabled_flag
    if (tiles) {
        w.ue(tileColsMinus1);
        w.ue(tileRowsMinus1);
        w.bit(uniformTiles ? 1u : 0u);
        if (!uniformTiles) {
            for (uint32_t c = 0; c < tileColsMinus1; c++)
                w.ue(7 + c);
            for (uint32_t r = 0; r < tileRowsMinus1; r++)
                w.ue(4 + r);
        }
        w.bit(1);  // loop_filter_across_tiles_enabled_flag
    }
    w.bit(1);      // pps_loop_filter_across_slices_enabled_flag
    w.bit(1);      // deblocking_filter_control_present_flag
    w.bit(0);      // deblocking_filter_override_enabled_flag
    w.bit(0);      // pps_deblocking_filter_disabled_flag
    w.se(-1);      // pps_beta_offset_div2
    w.se(1);       // pps_tc_offset_div2
    w.bit(0);      // pps_scaling_list_data_present_flag
    w.bit(0);      // lists_modification_present_flag
    w.ue(0);       // log2_parallel_merge_level_minus2
    w.bit(0);      // slice_segment_header_extension_present_flag
    w.bit(0);      // pps_extension_present_flag
    w.trailingBits();
    return rbspToHevcNal(34, w.bytes);
}

struct SliceOptions {
    uint8_t nalType = 1;           // TRAIL_R
    uint8_t temporalIdPlus1 = 1;
    bool firstSlice = true;
    bool dependent = false;
    uint32_t sliceAddr = 0;
    uint32_t addrBits = 9;         // ceil(log2(30 * 17 = 510)) = 9
    uint8_t sliceType = 1;         // 0=B, 1=P, 2=I
    uint32_t pocLsb = 0;
    uint32_t pocLsbBits = 8;
    bool useSpsStRps = true;
    uint32_t stRpsIdx = 0;
    uint32_t stRpsIdxBits = 1;
    bool inlineInterPred = false;
    int32_t inlineDeltaNeg = -2;
    bool longTermPresentInSps = false;
    uint32_t numLtSps = 0;
    uint32_t numLtPics = 0;
    uint32_t ltPicPocLsb = 0;
    bool ltDeltaMsbPresent = false;
    uint32_t ltDeltaMsbCycle = 0;
};

std::vector<uint8_t> buildSlice(const SliceOptions &opt) {
    BitWriter w;
    w.bit(opt.firstSlice ? 1u : 0u);
    if (opt.nalType >= 16 && opt.nalType <= 23)
        w.bit(0);  // no_output_of_prior_pics_flag
    w.ue(0);       // slice_pic_parameter_set_id
    if (!opt.firstSlice) {
        w.bit(opt.dependent ? 1u : 0u);
        if (opt.addrBits > 0)
            w.u(opt.sliceAddr, opt.addrBits);
    }
    if (!opt.dependent) {
        w.ue(opt.sliceType);
        if (opt.nalType != 19 && opt.nalType != 20) {
            w.u(opt.pocLsb, opt.pocLsbBits);
            w.bit(opt.useSpsStRps ? 1u : 0u);
            if (opt.useSpsStRps) {
                if (opt.stRpsIdxBits > 0)
                    w.u(opt.stRpsIdx, opt.stRpsIdxBits);
            } else if (opt.inlineInterPred) {
                w.bit(1);   // inter_ref_pic_set_prediction_flag = 1
                w.ue(1);    // delta_idx_minus1 = 1 -> refRpsIdx = 2 - 2 = 0 (S0={-2}, numDeltaPocs=1)
                w.bit(1);   // delta_rps_sign = 1
                w.ue(1);    // abs_delta_rps_minus1 = 1 -> deltaRps = -2
                w.bit(1);   // j=0 (-2 + -2 = -4): used=1
                w.bit(1);   // j=1 (0 + -2 = -2): used=1
            } else {
                w.bit(0);   // inter_ref_pic_set_prediction_flag = 0
                w.ue(1);    // num_negative_pics = 1
                w.ue(0);    // num_positive_pics = 0
                w.ue(static_cast<uint32_t>(-opt.inlineDeltaNeg - 1));
                w.bit(1);
            }
            if (opt.longTermPresentInSps) {
                w.ue(opt.numLtSps);
                w.ue(opt.numLtPics);
                for (uint32_t i = 0; i < opt.numLtSps; i++) {
                    w.bit(opt.ltDeltaMsbPresent ? 1u : 0u);
                    if (opt.ltDeltaMsbPresent)
                        w.ue(opt.ltDeltaMsbCycle);
                }
                for (uint32_t i = 0; i < opt.numLtPics; i++) {
                    w.u(opt.ltPicPocLsb, opt.pocLsbBits);
                    w.bit(1);
                    w.bit(opt.ltDeltaMsbPresent ? 1u : 0u);
                    if (opt.ltDeltaMsbPresent)
                        w.ue(opt.ltDeltaMsbCycle);
                }
            }
        }
    }
    w.trailingBits();
    return rbspToHevcNal(opt.nalType, w.bytes, 0, opt.temporalIdPlus1);
}

void testParameterSetsAndScalingLists() {
    HevcParser parser;
    const auto vps = buildVps(2, 123);
    SpsOptions sopt{};
    sopt.profileIdc = 2;
    sopt.bitDepthMinus8 = 2;
    sopt.scalingListEnabled = true;
    sopt.spsScalingListPresent = true;
    sopt.includeInterPredictedStRps = true;
    const auto sps = buildSps(sopt);
    const auto pps = buildPps(true, 2, 1, false);

    assert(parser.parseNal(vps.data(), vps.size()).ok);
    assert(parser.vps(0).valid);
    assert(parser.vps(0).generalProfileIdc == 2 && parser.vps(0).generalLevelIdc == 123);

    assert(parser.parseNal(sps.data(), sps.size()).ok);
    const HevcSps &s = parser.sps(0);
    assert(s.valid);
    assert(s.picWidthInLumaSamples == 1920 && s.picHeightInLumaSamples == 1088);
    assert(s.maxBitDepth() == 10);
    assert(s.scalingListEnabledFlag && s.spsScalingListDataPresentFlag && s.scalingListData.present);
    for (uint32_t k = 0; k < 16; k++) {
        assert(s.scalingListData.scalingList4x4[0][k] == 20);
        assert(s.scalingListData.scalingList4x4[1][k] == 20);
        assert(s.scalingListData.scalingList4x4[2][k] == 16);
    }
    assert(s.scalingListData.dcCoef16x16[0] == 24);
    assert(s.scalingListData.scalingList16x16[0][0] == 25);
    assert(s.scalingListData.dcCoef32x32[1] == 30);
    assert(s.scalingListData.scalingList32x32[1][0] == 32);

    // Verify inter-predicted short-term RPS [2]: S0 = {-1, -2}, S1 = {}.
    assert(s.numShortTermRefPicSets == 3);
    assert(s.shortTermRps[2].numNegativePics == 2 && s.shortTermRps[2].numPositivePics == 0);
    assert(s.shortTermRps[2].deltaPocS0[0] == -1 && s.shortTermRps[2].usedByCurrPicS0[0]);
    assert(s.shortTermRps[2].deltaPocS0[1] == -2 && s.shortTermRps[2].usedByCurrPicS0[1]);

    assert(parser.parseNal(pps.data(), pps.size()).ok);
    const HevcPps &p = parser.pps(0);
    assert(p.valid && p.tilesEnabledFlag && !p.uniformSpacingFlag);
    assert(p.numTileColumnsMinus1 == 2 && p.numTileRowsMinus1 == 1);
    assert(p.columnWidthMinus1[0] == 7 && p.columnWidthMinus1[1] == 8);
    assert(p.rowHeightMinus1[0] == 4);
    assert(p.initQpMinus26 == -2 && p.ppsCbQpOffset == -1 && p.ppsCrQpOffset == 2);
    assert(p.ppsBetaOffsetDiv2 == -1 && p.ppsTcOffsetDiv2 == 1);
}

void testGopBFramesInlineRpsMultiSliceAndLongTerm() {
    HevcParser parser;
    SpsOptions sopt{};
    sopt.longTermPresent = true;
    sopt.ltPocLsb0 = 0;   // IDR POC 0 as long-term candidate
    const auto vps = buildVps();
    const auto sps = buildSps(sopt);
    const auto pps = buildPps();
    assert(parser.parseNal(vps.data(), vps.size()).ok);
    assert(parser.parseNal(sps.data(), sps.size()).ok);
    assert(parser.parseNal(pps.data(), pps.size()).ok);

    // Frame 0: IDR_W_RADL (POC 0) with 2 slices (1 independent + 1 dependent).
    SliceOptions f0s0{};
    f0s0.nalType = 19; f0s0.sliceType = 2; f0s0.firstSlice = true;
    SliceOptions f0s1{};
    f0s1.nalType = 19; f0s1.firstSlice = false; f0s1.dependent = true; f0s1.sliceAddr = 250;
    const auto f0a = buildSlice(f0s0);
    const auto f0b = buildSlice(f0s1);
    auto r = parser.parseNal(f0a.data(), f0a.size());
    assert(r.ok && !r.completedPicture);
    r = parser.parseNal(f0b.data(), f0b.size());
    assert(r.ok && !r.completedPicture);

    // Frame 1: P-frame (POC 2) referencing POC 0 via SPS RPS[0] (S0={-2}). Completes Frame 0.
    SliceOptions f1{};
    f1.nalType = 1; f1.sliceType = 1; f1.pocLsb = 2; f1.useSpsStRps = true; f1.stRpsIdx = 0;
    f1.longTermPresentInSps = true;
    const auto n1 = buildSlice(f1);
    r = parser.parseNal(n1.data(), n1.size());
    assert(r.ok && r.completedPicture);
    assert(r.picture.idr && r.picture.irap && r.picture.isReference);
    assert(r.picture.picOrderCntVal == 0 && r.picture.slices == 2 && r.picture.slotIndex == 0);
    assert(r.picture.referenceSlotCount == 0);

    // Frame 2: B-frame non-ref (TRAIL_N, POC 1) referencing POC 0 (before) and POC 2 (after) via RPS[1].
    SliceOptions f2{};
    f2.nalType = 0; f2.temporalIdPlus1 = 2; f2.sliceType = 0; f2.pocLsb = 1;
    f2.useSpsStRps = true; f2.stRpsIdx = 1; f2.longTermPresentInSps = true;
    const auto n2 = buildSlice(f2);
    r = parser.parseNal(n2.data(), n2.size());
    assert(r.ok && r.completedPicture);
    assert(!r.picture.idr && r.picture.isReference && r.picture.picOrderCntVal == 2 && r.picture.slotIndex == 1);
    assert(r.picture.referenceSlotCount == 1 && r.picture.refSlotIndex[0] == 0);
    assert(r.picture.refPicSetStCurrBefore[0] == 0 && r.picture.refPicSetStCurrBefore[1] == 0xff);
    assert(r.picture.refPicSetStCurrAfter[0] == 0xff);

    // Frame 3: P-frame (POC 4) with inline inter-predicted RPS (referencing POC 2 and POC 0) + LT ref POC 0.
    SliceOptions f3{};
    f3.nalType = 1; f3.sliceType = 1; f3.pocLsb = 4; f3.useSpsStRps = false; f3.inlineInterPred = true;
    f3.longTermPresentInSps = true; f3.numLtSps = 1; f3.numLtPics = 0;
    const auto n3 = buildSlice(f3);
    r = parser.parseNal(n3.data(), n3.size());
    assert(r.ok && r.completedPicture);
    // Completed Frame 2 (B non-ref, POC 1):
    assert(!r.picture.isReference && r.picture.picOrderCntVal == 1 && r.picture.slotIndex == 2);
    assert(r.picture.referenceSlotCount == 2);
    assert(r.picture.refPicSetStCurrBefore[0] == 0);
    assert(r.picture.refPicSetStCurrAfter[0] == 1);

    // Release non-ref slot 2, then flush Frame 3.
    assert(parser.releaseSlot(2));
    r = parser.flush();
    assert(r.ok && r.completedPicture);
    assert(r.picture.picOrderCntVal == 4 && r.picture.slotIndex == 2);
    assert(r.picture.numBitsForStRefPicSetInSlice > 0);
    assert(r.picture.numDeltaPocsOfRefRpsIdx == 1);
    assert(r.picture.refPicSetStCurrBefore[0] == 1);
    assert(r.picture.refPicSetStCurrBefore[1] == 0);
    assert(r.picture.refPicSetLtCurr[0] == 0);
    assert(r.picture.refIsLongTerm[0]);
}

void testPocWrapAndRefusals() {
    HevcParser parser;
    SpsOptions sopt{};
    sopt.log2MaxPocLsbMinus4 = 0;   // MaxPocLsb = 16
    const auto sps = buildSps(sopt);
    const auto pps = buildPps();
    assert(parser.parseNal(sps.data(), sps.size()).ok);
    assert(parser.parseNal(pps.data(), pps.size()).ok);

    // IDR at POC 0, then POC LSBs 6, 12, 2 (wraps to 18).
    SliceOptions idr{};
    idr.nalType = 20; idr.sliceType = 2; idr.pocLsbBits = 4;
    const auto nIdr = buildSlice(idr);
    assert(parser.parseNal(nIdr.data(), nIdr.size()).ok);

    const uint32_t lsbs[3] = {6, 12, 2};
    const int32_t expectedPocs[3] = {0, 6, 12};
    for (int i = 0; i < 3; i++) {
        SliceOptions sl{};
        sl.nalType = 1; sl.sliceType = 1; sl.pocLsb = lsbs[i]; sl.pocLsbBits = 4;
        sl.useSpsStRps = false; sl.inlineDeltaNeg = -6;
        const auto nal = buildSlice(sl);
        auto res = parser.parseNal(nal.data(), nal.size());
        assert(res.ok && res.completedPicture);
        assert(res.picture.picOrderCntVal == expectedPocs[i]);
    }
    auto fin = parser.flush();
    assert(fin.ok && fin.completedPicture && fin.picture.picOrderCntVal == 18);

    // Refuse unsupported chroma 4:4:4 (sticky failure until reset).
    HevcParser bad;
    SpsOptions s444{};
    s444.chromaFormatIdc = 3;
    const auto badSps = buildSps(s444);
    assert(!bad.parseNal(badSps.data(), badSps.size()).ok);
    assert(!bad.parseNal(sps.data(), sps.size()).ok);   // sticky
    bad.reset();
    assert(bad.parseNal(sps.data(), sps.size()).ok);

    // Refuse invalid temporal_id_plus1 == 0 and non-zero layer_id.
    std::vector<uint8_t> badTid = sps;
    badTid[1] &= ~0x07u;
    assert(!bad.parseNal(badTid.data(), badTid.size()).ok);
    bad.reset();
    std::vector<uint8_t> badLayer = sps;
    badLayer[1] |= 0x08u;
    assert(!bad.parseNal(badLayer.data(), badLayer.size()).ok);

    // Refuse tile columns > 19 (VCN MessageHevc limit).
    bad.reset();
    assert(bad.parseNal(sps.data(), sps.size()).ok);
    const auto badTiles = buildPps(true, 19, 0, true);
    assert(!bad.parseNal(badTiles.data(), badTiles.size()).ok);
}

} // namespace

int main() {
    testParameterSetsAndScalingLists();
    testGopBFramesInlineRpsMultiSliceAndLongTerm();
    testPocWrapAndRefusals();
    printf("test_phx_hevc_parser: all checks passed\n");
    return 0;
}
