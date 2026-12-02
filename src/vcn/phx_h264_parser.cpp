//
//  phx_h264_parser.cpp — H.264 parameter sets, slice headers and decoded-picture buffer.
//
//  Syntax follows ISO/IEC 14496-10 (2014): 7.3.2.1 sequence_parameter_set_rbsp, 7.3.2.2
//  pic_parameter_set_rbsp, 7.3.3 slice_header, 8.2.1 POC derivation, 8.2.5.3 sliding window and
//  7.4.1.2.4 detection of the first slice of a picture. Every read is checked: a value that does
//  not fit, a range the syntax does not allow, or a feature this parser does not implement
//  fails the NAL, and a failed stream stays failed until reset().
//
#include "phx_h264_parser.h"
#include "phx_bitstream.h"

#include <string.h>

namespace phx_vcn {

namespace {

// ISO/IEC 14496-10 Table 7-3 / 7-4: Default_4x4_Intra, Default_4x4_Inter, Default_8x8_Intra,
// Default_8x8_Inter in zigzag scan order (the bitstream and Vulkan StdVideoH264ScalingLists order).
const uint8_t kDefault4x4Intra[16] = {
    6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42};
const uint8_t kDefault4x4Inter[16] = {
    10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34};
const uint8_t kDefault8x8Intra[64] = {
    6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23,
    23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
    27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31,
    31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42};
const uint8_t kDefault8x8Inter[64] = {
    9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21,
    21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
    24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27,
    27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35};

// scaling_list() (7.3.2.1.1.1) as FFmpeg's decode_scaling_list does it. The list is kept in the
// order it is transmitted, the zigzag order, which is the order of Vulkan's StdVideoH264ScalingLists;
// radv applies vl_zscan itself before the VCN message.
//   flag == 0                          -> the fallback list (a default one, or the SPS's in a PPS)
//   flag == 1 and nextScale == 0 at j=0 -> useDefaultScalingMatrixFlag: the default (jvt) list
//   otherwise                          -> the parsed values; the sum wraps modulo 256
bool scalingList(BitReader &r, uint8_t *dst, uint32_t sizeOfScalingList, const uint8_t *defaultList,
                 const uint8_t *fallbackList, bool &transmitted) {
    transmitted = r.bit() != 0;
    if (!transmitted) {
        memcpy(dst, fallbackList, sizeOfScalingList);
        return true;
    }
    uint32_t lastScale = 8;
    uint32_t nextScale = 8;
    for (uint32_t j = 0; j < sizeOfScalingList; j++) {
        if (nextScale != 0) {
            const int32_t delta = r.se();
            if (r.overflowed() || delta < -128 || delta > 127)
                return false;
            nextScale = (lastScale + static_cast<uint32_t>(delta)) & 0xffu;
        }
        if (j == 0 && nextScale == 0) {
            // useDefaultScalingMatrixFlag: signalled, but the default list is used
            memcpy(dst, defaultList, sizeOfScalingList);
            transmitted = false;
            return !r.overflowed();
        }
        dst[j] = static_cast<uint8_t>(nextScale == 0 ? lastScale : nextScale);
        lastScale = dst[j];
    }
    return !r.overflowed();
}

// The whole set, in the order the syntax and FFmpeg's decode_scaling_matrices use. `fallback4/8`
// are the SPS's lists for a PPS (nullptr in an SPS). In the SPS the fallback of a list is the
// default of its kind; the 8x8 fallbacks in a PPS are the SPS's Intra Y and Inter Y. Every list
// that is not the first of its group (Intra Y,Cr,Cb / Inter Y,Cr,Cb) takes the PREVIOUS list of
// the group as fallback, whatever the SPS had.
bool scalingMatrix(BitReader &r, uint32_t chromaFormatIdc, const uint8_t (*fallback4)[16],
                   const uint8_t (*fallback8)[64], bool *present, uint8_t list4x4[6][16],
                   uint8_t list8x8[6][64]) {
    const uint32_t n8 = chromaFormatIdc != 3 ? 2 : 6;
    const bool inPps = fallback4 != nullptr;
    const uint8_t *fb[4] = {
        inPps ? fallback4[0] : kDefault4x4Intra,
        inPps ? fallback4[3] : kDefault4x4Inter,
        inPps ? fallback8[0] : kDefault8x8Intra,
        inPps ? fallback8[1] : kDefault8x8Inter,
    };
    for (uint32_t i = 0; i < 12; i++)
        present[i] = false;
    // (list, size, default, fallback) in ISO/IEC 14496-10 Table 7-2 and Vulkan
    // StdVideoH264ScalingLists transmission order: 4x4 is 0..5, 8x8 is 0..5 (0 Intra Y, 1 Inter Y,
    // 2 Intra Cb, 3 Inter Cb, 4 Intra Cr, 5 Inter Cr).
    struct Step { uint32_t list; uint32_t size; const uint8_t *def; const uint8_t *fallback; };
    Step steps[12] = {
        {0, 16, kDefault4x4Intra, fb[0]},
        {1, 16, kDefault4x4Intra, list4x4[0]},
        {2, 16, kDefault4x4Intra, list4x4[1]},
        {3, 16, kDefault4x4Inter, fb[1]},
        {4, 16, kDefault4x4Inter, list4x4[3]},
        {5, 16, kDefault4x4Inter, list4x4[4]},
        {0, 64, kDefault8x8Intra, fb[2]},
        {1, 64, kDefault8x8Inter, fb[3]},
        {2, 64, kDefault8x8Intra, list8x8[0]},
        {3, 64, kDefault8x8Inter, list8x8[1]},
        {4, 64, kDefault8x8Intra, list8x8[2]},
        {5, 64, kDefault8x8Inter, list8x8[3]},
    };
    for (uint32_t k = 0; k < 6 + n8; k++) {
        const Step &st = steps[k];
        uint8_t *dst = st.size == 16 ? list4x4[st.list] : list8x8[st.list];
        // The fallback of a later list is the previous list of its group as it stands NOW, which
        // is what the pointer into list4x4/list8x8 already refers to.
        bool transmitted = false;
        if (!scalingList(r, dst, st.size, st.def, st.fallback, transmitted))
            return false;
        present[k] = transmitted;
    }
    return !r.overflowed();
}

// The six 4x4 lists alone: a PPS without transform_8x8_mode_flag has no 8x8 flags at all.
bool scalingMatrix4x4Only(BitReader &r, const uint8_t (*fallback4)[16], bool *present,
                          uint8_t list4x4[6][16]) {
    const bool inPps = fallback4 != nullptr;
    struct Step { uint32_t list; const uint8_t *def; const uint8_t *fallback; };
    const Step steps[6] = {
        {0, kDefault4x4Intra, inPps ? fallback4[0] : kDefault4x4Intra},
        {1, kDefault4x4Intra, list4x4[0]},
        {2, kDefault4x4Intra, list4x4[1]},
        {3, kDefault4x4Inter, inPps ? fallback4[3] : kDefault4x4Inter},
        {4, kDefault4x4Inter, list4x4[3]},
        {5, kDefault4x4Inter, list4x4[4]},
    };
    for (uint32_t k = 0; k < 6; k++) {
        bool transmitted = false;
        if (!scalingList(r, list4x4[steps[k].list], 16, steps[k].def, steps[k].fallback, transmitted))
            return false;
        present[steps[k].list] = transmitted;
    }
    return !r.overflowed();
}

// hrd_parameters() (E.1.2), read only to find its end. As FFmpeg's decode_hrd_parameters:
// cpb_cnt_minus1 is bounded to 31, and the loop that follows it runs that many times.
bool skipHrdParameters(BitReader &r) {
    const uint32_t cpbCount = r.ue();
    if (r.overflowed() || cpbCount > 31)
        return false;
    r.skip(8);   // bit_rate_scale, cpb_size_scale
    for (uint32_t i = 0; i <= cpbCount; i++) {
        (void)r.ue();   // bit_rate_value_minus1
        (void)r.ue();   // cpb_size_value_minus1
        r.skip(1);      // cbr_flag
    }
    r.skip(5 + 5 + 5 + 5);   // initial_cpb_removal_delay_length_minus1 .. time_offset_length
    return !r.overflowed();
}

// vui_parameters() (E.1.1), read only to find the end of the SPS; none of the values are kept.
// In the order of the syntax, which is the order of FFmpeg's ff_h2645_decode_common_vui_params
// and decode_vui_parameters.
bool skipVuiParameters(BitReader &r) {
    if (r.bit() != 0) {   // aspect_ratio_info_present_flag
        const uint32_t idc = r.bits(8);   // aspect_ratio_idc
        if (idc == 255)
            r.skip(16 + 16);              // sar_width, sar_height
    }
    if (r.bit() != 0)   // overscan_info_present_flag
        r.skip(1);      // overscan_appropriate_flag
    if (r.bit() != 0) { // video_signal_type_present_flag
        r.skip(4);      // video_format, video_full_range_flag
        if (r.bit() != 0)
            r.skip(24); // colour_primaries, transfer_characteristics, matrix_coefficients
    }
    if (r.bit() != 0) { // chroma_loc_info_present_flag
        (void)r.ue();
        (void)r.ue();
    }
    if (r.bit() != 0) { // timing_info_present_flag
        r.skip(32 + 32 + 1);
    }
    const bool nalHrd = r.bit() != 0;
    if (nalHrd && !skipHrdParameters(r))
        return false;
    const bool vclHrd = r.bit() != 0;
    if (vclHrd && !skipHrdParameters(r))
        return false;
    if (nalHrd || vclHrd)
        r.skip(1);      // low_delay_hrd_flag
    (void)r.bit();      // pic_struct_present_flag
    if (r.bitsRemaining() == 0)
        return true;
    if (r.bit() != 0) { // bitstream_restriction_flag
        r.skip(1);      // motion_vectors_over_pic_boundaries_flag
        (void)r.ue();   // max_bytes_per_pic_denom
        (void)r.ue();   // max_bits_per_mb_denom
        (void)r.ue();   // log2_max_mv_length_horizontal
        (void)r.ue();   // log2_max_mv_length_vertical
        (void)r.ue();   // max_num_reorder_frames
        (void)r.ue();   // max_dec_frame_buffering
    }
    return !r.overflowed();
}

} // namespace

// ---- parameter sets ----

bool H264Parser::parseSps(const uint8_t *rbsp, size_t size) {
    BitReader r(rbsp, size);
    H264Sps s;
    s.profileIdc = static_cast<uint8_t>(r.bits(8));
    s.constraintFlags = static_cast<uint8_t>(r.bits(8));
    s.levelIdc = static_cast<uint8_t>(r.bits(8));
    const uint32_t spsId = r.ue();
    if (r.overflowed() || spsId >= kMaxSps)
        return false;
    s.spsId = static_cast<uint8_t>(spsId);

    const bool highProfile = s.profileIdc == 100 || s.profileIdc == 110 || s.profileIdc == 122 ||
                             s.profileIdc == 244 || s.profileIdc == 44 || s.profileIdc == 83 ||
                             s.profileIdc == 86 || s.profileIdc == 118 || s.profileIdc == 128 ||
                             s.profileIdc == 138 || s.profileIdc == 139 || s.profileIdc == 134;
    if (highProfile) {
        s.chromaFormatIdc = static_cast<uint8_t>(r.ue());
        if (r.overflowed() || s.chromaFormatIdc > 3)
            return false;
        if (s.chromaFormatIdc == 3)
            s.separateColourPlaneFlag = r.bit() != 0;
        const uint32_t luma = r.ue();
        const uint32_t chroma = r.ue();
        if (r.overflowed() || luma > 6 || chroma > 6)
            return false;
        s.bitDepthLumaMinus8 = static_cast<uint8_t>(luma);
        s.bitDepthChromaMinus8 = static_cast<uint8_t>(chroma);
        r.skip(1);   // qpprime_y_zero_transform_bypass_flag
        s.seqScalingMatrixPresentFlag = r.bit() != 0;
        if (s.seqScalingMatrixPresentFlag &&
            !scalingMatrix(r, s.chromaFormatIdc, nullptr, nullptr, s.scalingListPresent, s.scalingList4x4,
                           s.scalingList8x8))
            return false;
    } else {
        s.chromaFormatIdc = 1;   // A.2: implied 4:2:0 for the profiles without the syntax
    }

    const uint32_t log2MaxFrameNum = r.ue();
    s.picOrderCntType = static_cast<uint8_t>(r.ue());
    if (r.overflowed() || log2MaxFrameNum > 12 || s.picOrderCntType > 2)
        return false;
    s.log2MaxFrameNumMinus4 = static_cast<uint8_t>(log2MaxFrameNum);
    if (s.picOrderCntType == 0) {
        const uint32_t v = r.ue();
        if (r.overflowed() || v > 12)
            return false;
        s.log2MaxPicOrderCntLsbMinus4 = static_cast<uint8_t>(v);
    } else if (s.picOrderCntType == 1) {
        s.deltaPicOrderAlwaysZeroFlag = r.bit() != 0;
        s.offsetForNonRefPic = r.se();
        s.offsetForTopToBottomField = r.se();
        const uint32_t cycle = r.ue();
        if (r.overflowed() || cycle > 255)
            return false;
        s.numRefFramesInPicOrderCntCycle = static_cast<uint8_t>(cycle);
        for (uint32_t i = 0; i < cycle; i++)
            (void)r.se();   // offset_for_ref_frame[i]: not needed, POC type 1 is refused at slices
    }

    const uint32_t maxNumRef = r.ue();
    s.gapsInFrameNumValueAllowedFlag = r.bit() != 0;
    s.picWidthInMbsMinus1 = r.ue();
    s.picHeightInMapUnitsMinus1 = r.ue();
    s.frameMbsOnlyFlag = r.bit() != 0;
    if (r.overflowed() || maxNumRef > kMaxDpbSlots)
        return false;
    s.maxNumRefFrames = static_cast<uint8_t>(maxNumRef);
    // Level limits (A.3.1): at most sqrt(MaxFS * 8) macroblocks wide or high.
    if (s.picWidthInMbsMinus1 > 2000 || s.picHeightInMapUnitsMinus1 > 2000)
        return false;
    if (!s.frameMbsOnlyFlag)
        s.mbAdaptiveFrameFieldFlag = r.bit() != 0;
    s.direct8x8InferenceFlag = r.bit() != 0;
    if (r.bit() != 0) {   // frame_cropping_flag
        s.frameCropLeftOffset = r.ue();
        s.frameCropRightOffset = r.ue();
        s.frameCropTopOffset = r.ue();
        s.frameCropBottomOffset = r.ue();
    }
    const bool vuiPresent = r.bit() != 0;
    if (vuiPresent && !skipVuiParameters(r))
        return false;
    if (r.overflowed() || !r.trailingBitsHere())
        return false;   // no rbsp_trailing_bits(): truncated, or not an SPS
    s.valid = true;
    sps_[spsId] = s;
    return true;
}

bool H264Parser::parsePps(const uint8_t *rbsp, size_t size) {
    BitReader r(rbsp, size);
    H264Pps p;
    const uint32_t ppsId = r.ue();
    const uint32_t spsId = r.ue();
    if (r.overflowed() || ppsId >= kMaxPps || spsId >= kMaxSps)
        return false;
    p.ppsId = static_cast<uint8_t>(ppsId);
    p.spsId = static_cast<uint8_t>(spsId);
    p.entropyCodingModeFlag = r.bit() != 0;
    p.bottomFieldPicOrderInFramePresentFlag = r.bit() != 0;
    const uint32_t groups = r.ue();
    if (r.overflowed() || groups > 7)
        return false;
    p.numSliceGroupsMinus1 = static_cast<uint8_t>(groups);
    if (groups > 0) {
        // FMO: parsed so the bit position stays right, but a stream that uses it is refused at
        // its first slice (radv never sends the FMO fields to VCN).
        const uint32_t mapType = r.ue();
        if (mapType > 6)
            return false;
        if (mapType == 0) {
            for (uint32_t i = 0; i <= groups; i++)
                (void)r.ue();
        } else if (mapType == 2) {
            for (uint32_t i = 0; i < groups; i++) {
                (void)r.ue();
                (void)r.ue();
            }
        } else if (mapType >= 3 && mapType <= 5) {
            (void)r.bit();
            (void)r.ue();
        } else {   // mapType == 6
            const uint32_t count = r.ue();
            uint32_t bits = 1;
            while ((1u << bits) < groups + 1)
                bits++;
            for (uint32_t i = 0; i <= count; i++)
                r.skip(bits);
        }
    }
    const uint32_t l0 = r.ue();
    const uint32_t l1 = r.ue();
    if (r.overflowed() || l0 > 31 || l1 > 31)
        return false;
    p.numRefIdxL0DefaultActiveMinus1 = static_cast<uint8_t>(l0);
    p.numRefIdxL1DefaultActiveMinus1 = static_cast<uint8_t>(l1);
    p.weightedPredFlag = r.bit() != 0;
    p.weightedBipredIdc = static_cast<uint8_t>(r.bits(2));
    p.picInitQpMinus26 = static_cast<int8_t>(r.se());
    p.picInitQsMinus26 = static_cast<int8_t>(r.se());
    p.chromaQpIndexOffset = static_cast<int8_t>(r.se());
    p.deblockingFilterControlPresentFlag = r.bit() != 0;
    p.constrainedIntraPredFlag = r.bit() != 0;
    p.redundantPicCntPresentFlag = r.bit() != 0;
    if (r.overflowed())
        return false;
    if (p.picInitQpMinus26 < -26 || p.picInitQpMinus26 > 25 || p.picInitQsMinus26 < -26 ||
        p.picInitQsMinus26 > 25 || p.chromaQpIndexOffset < -12 || p.chromaQpIndexOffset > 12)
        return false;
    p.secondChromaQpIndexOffset = p.chromaQpIndexOffset;

    if (r.moreRbspData()) {
        p.transform8x8ModeFlag = r.bit() != 0;
        p.picScalingMatrixPresentFlag = r.bit() != 0;
        if (p.picScalingMatrixPresentFlag) {
            // pic_scaling_list (7.3.2.2): six 4x4 lists and, with transform_8x8_mode_flag, two
            // 8x8 lists (Intra Y and Inter Y). The same functions as the SPS, with the SPS's lists
            // as the fallbacks.
            const H264Sps &s = sps_[p.spsId];
            const bool spsHasMatrix = s.valid && s.seqScalingMatrixPresentFlag;
            const uint8_t (*fb4)[16] = spsHasMatrix ? s.scalingList4x4 : nullptr;
            const uint8_t (*fb8)[64] = spsHasMatrix ? s.scalingList8x8 : nullptr;
            // 7.3.2.2: without transform_8x8_mode_flag the two 8x8 flags are not present
            if (p.transform8x8ModeFlag) {
                if (!scalingMatrix(r, 0, fb4, fb8, p.scalingListPresent, p.scalingList4x4, p.scalingList8x8))
                    return false;
            } else {
                if (!scalingMatrix4x4Only(r, fb4, p.scalingListPresent, p.scalingList4x4))
                    return false;
            }
        }
        p.secondChromaQpIndexOffset = static_cast<int8_t>(r.se());
        if (r.overflowed() || p.secondChromaQpIndexOffset < -12 || p.secondChromaQpIndexOffset > 12)
            return false;
    }
    // Without the stop bit the set is truncated (or its tail was read past the end).
    if (r.overflowed() || !r.trailingBitsHere())
        return false;
    p.valid = true;
    pps_[ppsId] = p;
    return true;
}

// ---- slice headers ----

bool H264Parser::parseSliceHeader(const uint8_t *rbsp, size_t size, H264SliceHeader &out) const {
    // The caller stripped the NAL header byte: `rbsp` starts at first_mb_in_slice.
    BitReader r(rbsp, size);
    H264SliceHeader h = out;   // keeps nalUnitType/nalRefIdc the caller filled in
    h.firstMbInSlice = r.ue();
    const uint32_t sliceType = r.ue();
    const uint32_t ppsId = r.ue();
    if (r.overflowed() || ppsId >= kMaxPps || sliceType > 9)
        return false;   // 7.4.3: slice_type shall be in 0..9
    h.sliceType = static_cast<uint8_t>(sliceType % 5);
    h.ppsId = static_cast<uint8_t>(ppsId);
    const H264Pps &pps = pps_[ppsId];
    if (!pps.valid || pps.spsId >= kMaxSps || !sps_[pps.spsId].valid)
        return false;
    const H264Sps &sps = sps_[pps.spsId];

    h.frameNum = r.bits(sps.log2MaxFrameNum());
    if (!sps.frameMbsOnlyFlag) {
        h.fieldPicFlag = r.bit() != 0;
        if (h.fieldPicFlag)
            h.bottomFieldFlag = r.bit() != 0;
    }
    if (h.nalUnitType == 5)
        h.idrPicId = r.ue();
    if (sps.picOrderCntType == 0) {
        h.picOrderCntLsb = r.bits(sps.log2MaxPicOrderCntLsb());
        if (pps.bottomFieldPicOrderInFramePresentFlag && !h.fieldPicFlag)
            h.deltaPicOrderCntBottom = r.se();
    } else if (sps.picOrderCntType == 1 && !sps.deltaPicOrderAlwaysZeroFlag) {
        h.deltaPicOrderCnt[0] = r.se();
        if (pps.bottomFieldPicOrderInFramePresentFlag && !h.fieldPicFlag)
            h.deltaPicOrderCnt[1] = r.se();
    }
    if (r.overflowed())
        return false;
    out = h;
    return true;
}

// 7.4.1.2.4: the fields of the slice header that say a slice belongs to a new picture.
bool H264Parser::isNewPicture(const H264SliceHeader &h) const {
    const H264SliceHeader &c = current_;
    if (h.firstMbInSlice == 0)
        return true;
    if (h.frameNum != c.frameNum || h.ppsId != c.ppsId || h.fieldPicFlag != c.fieldPicFlag)
        return true;
    if ((h.nalRefIdc == 0) != (c.nalRefIdc == 0))
        return true;
    if ((h.nalUnitType == 5) != (c.nalUnitType == 5))
        return true;
    if (h.nalUnitType == 5 && h.idrPicId != c.idrPicId)
        return true;
    // The PPS is the same from here on, so the SPS is too.
    const H264Sps &s = sps_[pps_[c.ppsId].spsId];
    if (s.picOrderCntType == 0 && h.picOrderCntLsb != c.picOrderCntLsb)
        return true;
    if (s.picOrderCntType == 1 && !s.deltaPicOrderAlwaysZeroFlag &&
        (h.deltaPicOrderCnt[0] != c.deltaPicOrderCnt[0] || h.deltaPicOrderCnt[1] != c.deltaPicOrderCnt[1]))
        return true;
    return false;
}

// 8.2.1.1, POC type 0, for a frame picture: derives PicOrderCntMsb from the previous picture that
// updated prevPicOrderCntMsb/Lsb. Only the first slice of the picture calls this.
int32_t H264Parser::computePicOrderCnt(const H264SliceHeader &h, const H264Sps &s, const H264Pps &p) {
    const int32_t maxLsb = 1 << s.log2MaxPicOrderCntLsb();
    int32_t msb;
    if (h.nalUnitType == 5) {
        msb = 0;
    } else {
        const int32_t lsb = static_cast<int32_t>(h.picOrderCntLsb);
        const int32_t prevLsb = static_cast<int32_t>(prevPicOrderCntLsb_);
        if (lsb < prevLsb && prevLsb - lsb >= maxLsb / 2)
            msb = prevPicOrderCntMsb_ + maxLsb;
        else if (lsb > prevLsb && lsb - prevLsb > maxLsb / 2)
            msb = prevPicOrderCntMsb_ - maxLsb;
        else
            msb = prevPicOrderCntMsb_;
    }
    const int32_t top = msb + static_cast<int32_t>(h.picOrderCntLsb);
    // 8.2.1: for a frame picture TopFieldOrderCnt is the POC, and BottomFieldOrderCnt differs by
    // delta_pic_order_cnt_bottom when the PPS carries it.
    const int32_t bottom = top + (p.bottomFieldPicOrderInFramePresentFlag && !h.fieldPicFlag
                                      ? h.deltaPicOrderCntBottom : 0);
    currentPicture_.picOrderCnt[0] = top;
    currentPicture_.picOrderCnt[1] = bottom;
    return top;
}

// 8.2.1.1: prevPicOrderCntMsb/Lsb advance only with a picture that is a reference (a non-reference
// picture must not disturb them) and reset at an IDR.
void H264Parser::advancePicOrderCntState(const H264SliceHeader &h, bool isReference) {
    if (h.nalUnitType == 5) {
        prevPicOrderCntMsb_ = 0;
        prevPicOrderCntLsb_ = 0;
        return;
    }
    if (isReference) {
        prevPicOrderCntMsb_ = currentPicture_.picOrderCnt[0] - static_cast<int32_t>(h.picOrderCntLsb);
        prevPicOrderCntLsb_ = h.picOrderCntLsb;
    }
}

// Reads the slice header again from the start, in the order of 7.3.3, up to and including
// dec_ref_pic_marking(). `h` already holds the fields parseSliceHeader() read; this walks past the
// rest so that dec_ref_pic_marking() is found at the right bit, and refuses on the way whatever the
// session layer cannot decode: weighted prediction (the table is not parsed), a reference list
// that is longer than the limits, a long-term reference and any memory management command. A
// non-reference slice has no dec_ref_pic_marking() and is accepted once its header is complete.
bool H264Parser::acceptRefPicMarking(const H264SliceHeader &h, const H264Pps &p, const H264Sps &s,
                                     const uint8_t *rbsp, size_t size) const {
    BitReader r(rbsp, size);
    // P and SP, B, I and SI: slice_type was reduced modulo 5 by parseSliceHeader().
    const bool pShape = h.sliceType == 0 || h.sliceType == 3;
    const bool bShape = h.sliceType == 1;
    const bool iShape = h.sliceType == 2 || h.sliceType == 4;
    if (p.weightedPredFlag && pShape)
        return false;   // pred_weight_table() follows ref_pic_list_modification()
    if (bShape && p.weightedBipredIdc != 0)
        return false;

    (void)r.ue();   // first_mb_in_slice
    (void)r.ue();   // slice_type
    (void)r.ue();   // pic_parameter_set_id
    r.skip(s.log2MaxFrameNum());
    if (!s.frameMbsOnlyFlag) {
        if (r.bit() != 0)   // field_pic_flag
            r.skip(1);
    }
    if (h.nalUnitType == 5)
        (void)r.ue();   // idr_pic_id
    if (s.picOrderCntType == 0) {
        r.skip(s.log2MaxPicOrderCntLsb());
        if (p.bottomFieldPicOrderInFramePresentFlag && !h.fieldPicFlag)
            (void)r.se();
    }
    if (p.redundantPicCntPresentFlag)
        (void)r.ue();   // redundant_pic_cnt
    if (bShape)
        r.skip(1);      // direct_spatial_mv_pred_flag
    if (pShape || bShape) {
        if (r.bit() != 0) {   // num_ref_idx_active_override_flag
            const uint32_t l0 = r.ue();
            if (r.overflowed() || l0 > 31)
                return false;
            if (bShape) {
                const uint32_t l1 = r.ue();
                if (r.overflowed() || l1 > 31)
                    return false;
            }
        }
    }
    // ref_pic_list_modification(): present for every slice type but I and SI.
    if (!iShape) {
        for (uint32_t list = 0; list < (bShape ? 2u : 1u); list++) {
            if (r.bit() == 0)   // ref_pic_list_modification_flag_lN
                continue;
            for (;;) {
                // Each command takes at least three bits, so a run of commands is bounded by the
                // slice itself.
                const uint32_t idc = r.ue();
                if (r.overflowed() || idc > 3)
                    return false;
                if (idc == 3)
                    break;
                (void)r.ue();   // abs_diff_pic_num_minus1 / long_term_pic_num
            }
        }
    }
    if (r.overflowed())
        return false;
    if (h.nalRefIdc == 0)
        return true;   // no dec_ref_pic_marking() in a non-reference slice
    if (h.nalUnitType == 5) {
        (void)r.bit(); // no_output_of_prior_pics_flag: every prior picture is already gone
        if (r.bit() != 0)
            return false;   // long_term_reference_flag
    } else {
        if (r.bit() != 0)
            return false;   // adaptive_ref_pic_marking_mode_flag: MMCO is not implemented
    }
    return !r.overflowed();
}

// ---- the decoded picture buffer ----

void H264Parser::reset() {
    for (uint32_t i = 0; i < kMaxSps; i++)
        sps_[i] = H264Sps{};
    for (uint32_t i = 0; i < kMaxPps; i++)
        pps_[i] = H264Pps{};
    for (uint32_t i = 0; i < kMaxDpbSlots; i++)
        dpb_[i] = DpbEntry{};
    current_ = H264SliceHeader{};
    haveCurrent_ = false;
    currentPicture_ = H264Picture{};
    failed_ = false;
    prevPicOrderCntMsb_ = 0;
    prevPicOrderCntLsb_ = 0;
    decodeCounter_ = 0;
}

// A free slot, else the slot of the picture that is not a reference and was decoded earliest. A
// DPB that has only references and no free slot cannot take another picture: 0xff.
uint8_t H264Parser::allocateSlot() {
    for (uint32_t i = 0; i < kMaxDpbSlots; i++)
        if (!dpb_[i].inUse)
            return static_cast<uint8_t>(i);
    uint8_t best = 0xff;
    uint32_t bestOrder = 0;
    for (uint32_t i = 0; i < kMaxDpbSlots; i++) {
        if (dpb_[i].inUse && !dpb_[i].isReference &&
            (best == 0xff || dpb_[i].decodeOrder < bestOrder)) {
            best = static_cast<uint8_t>(i);
            bestOrder = dpb_[i].decodeOrder;
        }
    }
    return best;
}

// 8.2.5.3: when a reference picture is added and the DPB already holds max_num_ref_frames short
// term references, the oldest short-term reference stops being a reference.
void H264Parser::applySlidingWindow() {
    uint32_t shortTerm = 0;
    uint32_t oldest = kMaxDpbSlots;
    uint32_t oldestOrder = 0;
    for (uint32_t i = 0; i < kMaxDpbSlots; i++) {
        if (!dpb_[i].inUse || !dpb_[i].isReference || dpb_[i].longTerm)
            continue;
        shortTerm++;
        if (oldest == kMaxDpbSlots || dpb_[i].decodeOrder < oldestOrder) {
            oldest = i;
            oldestOrder = dpb_[i].decodeOrder;
        }
    }
    if (shortTerm >= kMaxDpbSlots || oldest >= kMaxDpbSlots)
        return;
    if (shortTerm + 1 > currentSps_->maxNumRefFrames)
        dpb_[oldest].isReference = false;
}

H264Parser::Result H264Parser::fail() {
    failed_ = true;
    haveCurrent_ = false;
    Result r;
    r.ok = false;
    return r;
}

// Completes the picture being accumulated: POC, slot and DPB update, and the reference list the
// next decode command needs (radv: pReferenceSlots, one per DPB reference in DPB order).
H264Parser::Result H264Parser::finishPicture() {
    Result r;
    if (!haveCurrent_) {
        r.ok = true;
        return r;
    }
    H264Picture pic;
    pic.header = current_;
    pic.idr = current_.nalUnitType == 5;
    pic.isReference = current_.nalRefIdc != 0;
    pic.sliceType = current_.sliceType;
    pic.frameNum = current_.frameNum;
    pic.idrPicId = current_.idrPicId;
    pic.slices = slices_;
    const H264Sps &s = sps_[pps_[current_.ppsId].spsId];
    const H264Pps &p = pps_[current_.ppsId];
    pic.sps = &s;
    pic.pps = &p;

    // 8.2.5.1: an IDR picture empties the DPB (every picture is marked unused for reference) before
    // it is decoded, so its reference list is empty; then POC and slot.
    if (pic.idr)
        for (uint32_t i = 0; i < kMaxDpbSlots; i++)
            dpb_[i] = DpbEntry{};
    // The reference list is the DPB BEFORE this picture is inserted.
    for (uint32_t i = 0; i < kMaxDpbSlots; i++) {
        if (!dpb_[i].inUse || !dpb_[i].isReference)
            continue;
        if (pic.referenceSlotCount >= kMaxDpbSlots)
            return fail();
        const uint32_t k = pic.referenceSlotCount++;
        pic.refSlotIndex[k] = static_cast<uint8_t>(i);
        pic.refFrameNum[k] = static_cast<uint16_t>(dpb_[i].frameNum);
        pic.refPicOrderCnt[k][0] = dpb_[i].pocTop;
        pic.refPicOrderCnt[k][1] = dpb_[i].pocBottom;
        pic.refTopField[k] = dpb_[i].topField;
        pic.refBottomField[k] = dpb_[i].bottomField;
        pic.refUsedForLongTerm[k] = dpb_[i].longTerm;
    }

    (void)computePicOrderCnt(current_, s, p);
    pic.picOrderCnt[0] = currentPicture_.picOrderCnt[0];
    pic.picOrderCnt[1] = currentPicture_.picOrderCnt[1];

    uint8_t slot = allocateSlot();
    if (slot >= kMaxDpbSlots)
        return fail();
    if (pic.isReference)
        applySlidingWindow();
    DpbEntry &e = dpb_[slot];
    e.inUse = true;
    e.isReference = pic.isReference;
    e.longTerm = false;
    e.topField = true;   // frame pictures are marked "used for reference" as a whole frame
    e.bottomField = true;
    e.frameNum = pic.frameNum;
    e.pocTop = pic.picOrderCnt[0];
    e.pocBottom = pic.picOrderCnt[1];
    e.decodeOrder = ++decodeCounter_;
    pic.slotIndex = slot;
    for (uint32_t i = 0; i < kMaxDpbSlots; i++)
        pic.slotInUse[i] = dpb_[i].inUse;
    advancePicOrderCntState(current_, pic.isReference);

    haveCurrent_ = false;
    r.ok = true;
    r.completedPicture = true;
    r.picture = pic;
    return r;
}

H264Parser::Result H264Parser::parseNal(const uint8_t *nal, size_t size) {
    if (failed_)
        return fail();
    Result r;
    if (!nal || size == 0) {
        r.ok = true;   // nothing to do: not an error, an empty unit
        return r;
    }
    const uint8_t header = nal[0];
    const uint8_t type = header & 0x1f;
    const uint8_t refIdc = (header >> 5) & 0x3;
    const uint8_t forbidden = header >> 7;
    if (forbidden != 0 || (refIdc == 0 && (type == 5 || type == 7 || type == 8)))
        return fail();   // 7.4.1: forbidden_zero_bit, and nal_ref_idc shall be > 0 for these
    if (type != 1 && type != 5 && type != 7 && type != 8) {
        r.ok = true;   // SEI, AUD, end of sequence: not consumed, not an error
        return r;
    }
    if (size < 2)
        return fail();   // every NAL this parser handles has at least one payload byte after the header

    if (type == 7 || type == 8) {
        const std::vector<uint8_t> rbsp = ebspToRbsp(nal + 1, size - 1);
        if (type == 7 ? !parseSps(rbsp.data(), rbsp.size()) : !parsePps(rbsp.data(), rbsp.size()))
            return fail();
        r.ok = true;
        return r;
    }

    // ---- a slice ----
    H264SliceHeader h;
    h.nalUnitType = type;
    h.nalRefIdc = refIdc;
    const std::vector<uint8_t> rbsp = ebspToRbsp(nal + 1, size - 1);
    if (!parseSliceHeader(rbsp.data(), rbsp.size(), h))
        return fail();
    const H264Pps &p = pps_[h.ppsId];
    const H264Sps &s = sps_[p.spsId];
    // Features that would be mis-decoded rather than decoded are refused at the slice.
    if (p.numSliceGroupsMinus1 != 0 || s.picOrderCntType != 0 || !s.frameMbsOnlyFlag ||
        s.mbAdaptiveFrameFieldFlag || s.chromaFormatIdc != 1 || s.separateColourPlaneFlag ||
        s.gapsInFrameNumValueAllowedFlag)
        return fail();
    if (haveCurrent_ && isNewPicture(h)) {
        r = finishPicture();
        if (!r.ok)
            return r;
    }
    if (!haveCurrent_) {
        // A stream that starts without an IDR cannot be decoded: there is nothing to reference.
        if (!seenIdr_ && type != 5)
            return fail();
        // The first slice of a picture carries dec_ref_pic_marking; read up to it and refuse
        // what the sliding window cannot express.
        if (!acceptRefPicMarking(h, p, s, rbsp.data(), rbsp.size()))
            return fail();
        current_ = h;
        currentSps_ = &s;
        currentPps_ = &p;
        haveCurrent_ = true;
        slices_ = 1;
    } else {
        slices_++;
    }
    if (type == 5)
        seenIdr_ = true;
    r.ok = true;
    return r;   // r.completedPicture: the PREVIOUS picture is complete
}

H264Parser::Result H264Parser::flush() {
    if (failed_)
        return fail();
    return finishPicture();
}

// Convenience for callers that have whole access units (one decode bitstream buffer) rather than
// a byte stream: this runs parseNal over every NAL unit and then flush(), and returns the LAST
// picture completed, with completedPicture false when the buffer completed none. A stream fed
// through several buffers still works: a picture split across two buffers is completed by the
// second. Streamed callers use parseNal and flush directly.
H264Parser::Result H264Parser::parseAnnexB(const uint8_t *data, size_t size) {
    const std::vector<NalUnit> units = splitAnnexB(data, size);
    Result last;
    last.ok = true;
    for (const NalUnit &u : units) {
        Result r = parseNal(u.data, u.size);
        if (!r.ok)
            return r;
        if (r.completedPicture)
            last = r;
    }
    const Result r = flush();
    if (!r.ok)
        return r;
    if (r.completedPicture)
        last = r;
    last.ok = true;
    return last;
}

H264Parser::Result H264Parser::parseLengthPrefixed(const uint8_t *data, size_t size, uint32_t lengthSize) {
    const std::vector<NalUnit> units = splitLengthPrefixed(data, size, lengthSize);
    Result last;
    last.ok = true;
    for (const NalUnit &u : units) {
        Result r = parseNal(u.data, u.size);
        if (!r.ok)
            return r;
        if (r.completedPicture)
            last = r;
    }
    const Result r = flush();
    if (!r.ok)
        return r;
    if (r.completedPicture)
        last = r;
    last.ok = true;
    return last;
}

bool H264Parser::releaseSlot(uint8_t slot) {
    if (slot >= kMaxDpbSlots || !dpb_[slot].inUse)
        return false;
    if (dpb_[slot].isReference)
        return false;
    dpb_[slot] = DpbEntry{};
    return true;
}

} // namespace phx_vcn

