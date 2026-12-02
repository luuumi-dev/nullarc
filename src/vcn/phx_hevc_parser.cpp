//
//  phx_hevc_parser.cpp — H.265 / HEVC parameter sets, slice segment headers, POC and RPS/DPB.
//
//  Reference: ITU-T H.265 (ISO/IEC 23008-2) sections 7.3.2 (VPS/SPS/PPS), 7.3.3
//  (profile_tier_level), 7.3.4 (scaling_list_data), 7.3.6 (slice_segment_header), 7.3.7
//  (st_ref_pic_set), 8.3.1 (POC), 8.3.2 (RPS). Pure CPU; touches no hardware or kext.
//
#include "phx_hevc_parser.h"
#include "phx_bitstream.h"

#include <string.h>
#include <algorithm>
#include <vector>

namespace phx_vcn {

namespace {

constexpr uint8_t kNalTrailN = 0;
constexpr uint8_t kNalTsaN = 2;
constexpr uint8_t kNalStsaN = 4;
constexpr uint8_t kNalRadlN = 6;
constexpr uint8_t kNalRadlR = 7;
constexpr uint8_t kNalRaslN = 8;
constexpr uint8_t kNalRaslR = 9;
constexpr uint8_t kNalBlaWLp = 16;
constexpr uint8_t kNalBlaWRadl = 17;
constexpr uint8_t kNalBlaNLp = 18;
constexpr uint8_t kNalIdrWRadl = 19;
constexpr uint8_t kNalIdrNLp = 20;
constexpr uint8_t kNalCraNut = 21;
constexpr uint8_t kNalVps = 32;
constexpr uint8_t kNalSps = 33;
constexpr uint8_t kNalPps = 34;

// ITU-T H.265 Table 7-5 / Table 7-6 default scaling lists (in up-right diagonal scan order,
// matching bitstream order and Vulkan StdVideoH265ScalingLists).
const uint8_t kDefault4x4[16] = {
    16, 16, 16, 16, 16, 16, 16, 16,
    16, 16, 16, 16, 16, 16, 16, 16,
};

const uint8_t kDefaultIntra8x8[64] = {
    16, 16, 16, 16, 16, 16, 16, 16,
    16, 16, 17, 16, 17, 16, 17, 18,
    17, 18, 18, 17, 18, 21, 19, 20,
    21, 20, 19, 21, 24, 22, 22, 24,
    24, 22, 22, 24, 25, 25, 27, 30,
    27, 25, 25, 29, 31, 35, 35, 31,
    29, 36, 41, 44, 41, 36, 47, 54,
    54, 47, 65, 70, 65, 88, 88, 115,
};

const uint8_t kDefaultInter8x8[64] = {
    16, 16, 16, 16, 16, 16, 16, 16,
    16, 16, 17, 17, 17, 17, 17, 18,
    18, 18, 18, 18, 18, 20, 20, 20,
    20, 20, 20, 20, 24, 24, 24, 24,
    24, 24, 24, 24, 25, 25, 25, 25,
    25, 25, 25, 28, 28, 28, 28, 28,
    28, 33, 33, 33, 33, 33, 41, 41,
    41, 41, 54, 54, 54, 71, 71, 91,
};

uint32_t ceilLog2(uint32_t value) {
    if (value <= 1u)
        return 0u;
    uint32_t bits = 0u;
    uint32_t cur = value - 1u;
    while (cur > 0u) {
        bits++;
        cur >>= 1;
    }
    return bits;
}

struct ProfileTierLevel {
    uint8_t generalProfileSpace = 0;
    bool generalTierFlag = false;
    uint8_t generalProfileIdc = 0;
    uint8_t generalLevelIdc = 0;
};

bool parseProfileTierLevel(BitReader &br, bool profilePresentFlag, uint8_t maxNumSubLayersMinus1,
                           ProfileTierLevel &ptl) {
    ptl = ProfileTierLevel{};
    if (profilePresentFlag) {
        ptl.generalProfileSpace = static_cast<uint8_t>(br.bits(2));
        ptl.generalTierFlag = br.bit() != 0;
        ptl.generalProfileIdc = static_cast<uint8_t>(br.bits(5));
        br.skip(32);   // general_profile_compatibility_flag[32]
        br.skip(48);   // constraint indicator flags + reserved_zero_43bits + inbld_flag
    }
    ptl.generalLevelIdc = static_cast<uint8_t>(br.bits(8));
    if (br.overflowed())
        return false;

    bool subLayerProfilePresent[8] = {};
    bool subLayerLevelPresent[8] = {};
    for (uint8_t idx = 0; idx < maxNumSubLayersMinus1; idx++) {
        subLayerProfilePresent[idx] = br.bit() != 0;
        subLayerLevelPresent[idx] = br.bit() != 0;
    }
    if (maxNumSubLayersMinus1 > 0) {
        for (uint8_t idx = maxNumSubLayersMinus1; idx < 8; idx++)
            br.skip(2);
    }
    for (uint8_t idx = 0; idx < maxNumSubLayersMinus1; idx++) {
        if (subLayerProfilePresent[idx])
            br.skip(88);
        if (subLayerLevelPresent[idx])
            br.skip(8);
    }
    return !br.overflowed();
}

void fillDefaultHevcScalingLists(HevcScalingListData &out) {
    for (uint32_t matrixId = 0; matrixId < 6; matrixId++) {
        memcpy(out.scalingList4x4[matrixId], kDefault4x4, 16);
        const uint8_t *def64 = (matrixId < 3) ? kDefaultIntra8x8 : kDefaultInter8x8;
        memcpy(out.scalingList8x8[matrixId], def64, 64);
        memcpy(out.scalingList16x16[matrixId], def64, 64);
        out.dcCoef16x16[matrixId] = 16;
    }
    memcpy(out.scalingList32x32[0], kDefaultIntra8x8, 64);
    memcpy(out.scalingList32x32[1], kDefaultInter8x8, 64);
    out.dcCoef32x32[0] = 16;
    out.dcCoef32x32[1] = 16;
}

bool parseScalingListData(BitReader &br, HevcScalingListData &out) {
    out = HevcScalingListData{};
    fillDefaultHevcScalingLists(out);
    out.present = true;

    for (uint32_t sizeId = 0; sizeId < 4; sizeId++) {
        const uint32_t matrixStep = (sizeId == 3) ? 3u : 1u;
        for (uint32_t matrixId = 0; matrixId < 6; matrixId += matrixStep) {
            const uint32_t dstIdx = (sizeId == 3) ? (matrixId / 3u) : matrixId;
            const uint32_t predModeFlag = br.bit();
            if (br.overflowed())
                return false;
            if (!predModeFlag) {
                const uint32_t delta = br.ue();
                if (br.overflowed())
                    return false;
                if (delta == 0) {
                    // Use ITU-T H.265 default scaling list (already pre-filled).
                } else {
                    const uint32_t step = (sizeId == 3) ? 3u : 1u;
                    if (delta * step > matrixId)
                        return false;
                    const uint32_t refMatrixId = matrixId - delta * step;
                    const uint32_t refIdx = (sizeId == 3) ? (refMatrixId / 3u) : refMatrixId;
                    if (sizeId == 0) {
                        memcpy(out.scalingList4x4[dstIdx], out.scalingList4x4[refIdx], 16);
                    } else if (sizeId == 1) {
                        memcpy(out.scalingList8x8[dstIdx], out.scalingList8x8[refIdx], 64);
                    } else if (sizeId == 2) {
                        memcpy(out.scalingList16x16[dstIdx], out.scalingList16x16[refIdx], 64);
                        out.dcCoef16x16[dstIdx] = out.dcCoef16x16[refIdx];
                    } else {
                        memcpy(out.scalingList32x32[dstIdx], out.scalingList32x32[refIdx], 64);
                        out.dcCoef32x32[dstIdx] = out.dcCoef32x32[refIdx];
                    }
                }
            } else {
                int32_t nextCoef = 8;
                const uint32_t coefNum = (sizeId == 0) ? 16u : 64u;
                if (sizeId > 1) {
                    const int32_t dcMinus8 = br.se();
                    if (br.overflowed() || dcMinus8 < -7 || dcMinus8 > 247)
                        return false;
                    nextCoef = dcMinus8 + 8;
                    if (sizeId == 2)
                        out.dcCoef16x16[dstIdx] = static_cast<uint8_t>(nextCoef);
                    else
                        out.dcCoef32x32[dstIdx] = static_cast<uint8_t>(nextCoef);
                }
                uint8_t *dst = nullptr;
                if (sizeId == 0)
                    dst = out.scalingList4x4[dstIdx];
                else if (sizeId == 1)
                    dst = out.scalingList8x8[dstIdx];
                else if (sizeId == 2)
                    dst = out.scalingList16x16[dstIdx];
                else
                    dst = out.scalingList32x32[dstIdx];

                for (uint32_t idx = 0; idx < coefNum; idx++) {
                    const int32_t deltaCoef = br.se();
                    if (br.overflowed() || deltaCoef < -128 || deltaCoef > 127)
                        return false;
                    nextCoef = (nextCoef + deltaCoef + 256) % 256;
                    if (nextCoef == 0)
                        return false;
                    dst[idx] = static_cast<uint8_t>(nextCoef);
                }
            }
        }
    }
    return !br.overflowed();
}

bool parseShortTermRefPicSet(BitReader &br, uint32_t stRpsIdx, uint32_t numShortTermRps,
                             const HevcShortTermRps *spsSets, HevcShortTermRps &out,
                             uint8_t *numDeltaPocsOfRefOut = nullptr) {
    out = HevcShortTermRps{};
    if (numDeltaPocsOfRefOut)
        *numDeltaPocsOfRefOut = 0;

    bool interRefPicSetPredictionFlag = false;
    if (stRpsIdx != 0) {
        interRefPicSetPredictionFlag = br.bit() != 0;
        if (br.overflowed())
            return false;
    }

    if (interRefPicSetPredictionFlag) {
        uint32_t deltaIdxMinus1 = 0;
        if (stRpsIdx == numShortTermRps) {
            deltaIdxMinus1 = br.ue();
            if (br.overflowed() || deltaIdxMinus1 >= stRpsIdx)
                return false;
        }
        const uint32_t refRpsIdx = stRpsIdx - (deltaIdxMinus1 + 1u);
        if (refRpsIdx >= HevcSps::kMaxShortTermRps)
            return false;
        const HevcShortTermRps &ref = spsSets[refRpsIdx];
        const uint32_t refNumDeltaPocs = ref.numDeltaPocs();
        if (refNumDeltaPocs > HevcShortTermRps::kMaxDeltaPocs)
            return false;
        if (numDeltaPocsOfRefOut)
            *numDeltaPocsOfRefOut = static_cast<uint8_t>(refNumDeltaPocs);

        const uint32_t deltaRpsSign = br.bit();
        const uint32_t absDeltaRpsMinus1 = br.ue();
        if (br.overflowed() || absDeltaRpsMinus1 > 32767u)
            return false;
        const int32_t deltaRps = (1 - 2 * static_cast<int32_t>(deltaRpsSign)) *
                                 static_cast<int32_t>(absDeltaRpsMinus1 + 1u);

        bool usedByCurrPicFlag[HevcShortTermRps::kMaxDeltaPocs + 1] = {};
        bool useDeltaFlag[HevcShortTermRps::kMaxDeltaPocs + 1] = {};
        for (uint32_t j = 0; j <= refNumDeltaPocs; j++) {
            usedByCurrPicFlag[j] = br.bit() != 0;
            if (!usedByCurrPicFlag[j])
                useDeltaFlag[j] = br.bit() != 0;
            else
                useDeltaFlag[j] = true;
            if (br.overflowed())
                return false;
        }

        // H.265 7.4.8 equations (7-61) and (7-62): derive S0 (negative) and S1 (positive).
        uint32_t negCount = 0;
        for (int32_t j = static_cast<int32_t>(ref.numPositivePics) - 1; j >= 0; j--) {
            const int32_t dPoc = ref.deltaPocS1[j] + deltaRps;
            const uint32_t flagIdx = static_cast<uint32_t>(ref.numNegativePics) + static_cast<uint32_t>(j);
            if (dPoc < 0 && useDeltaFlag[flagIdx]) {
                if (negCount >= HevcShortTermRps::kMaxDeltaPocs)
                    return false;
                out.deltaPocS0[negCount] = dPoc;
                out.usedByCurrPicS0[negCount] = usedByCurrPicFlag[flagIdx];
                negCount++;
            }
        }
        if (deltaRps < 0 && useDeltaFlag[refNumDeltaPocs]) {
            if (negCount >= HevcShortTermRps::kMaxDeltaPocs)
                return false;
            out.deltaPocS0[negCount] = deltaRps;
            out.usedByCurrPicS0[negCount] = usedByCurrPicFlag[refNumDeltaPocs];
            negCount++;
        }
        for (uint32_t j = 0; j < ref.numNegativePics; j++) {
            const int32_t dPoc = ref.deltaPocS0[j] + deltaRps;
            if (dPoc < 0 && useDeltaFlag[j]) {
                if (negCount >= HevcShortTermRps::kMaxDeltaPocs)
                    return false;
                out.deltaPocS0[negCount] = dPoc;
                out.usedByCurrPicS0[negCount] = usedByCurrPicFlag[j];
                negCount++;
            }
        }
        out.numNegativePics = static_cast<uint8_t>(negCount);

        uint32_t posCount = 0;
        for (int32_t j = static_cast<int32_t>(ref.numNegativePics) - 1; j >= 0; j--) {
            const int32_t dPoc = ref.deltaPocS0[j] + deltaRps;
            if (dPoc > 0 && useDeltaFlag[j]) {
                if (posCount >= HevcShortTermRps::kMaxDeltaPocs)
                    return false;
                out.deltaPocS1[posCount] = dPoc;
                out.usedByCurrPicS1[posCount] = usedByCurrPicFlag[j];
                posCount++;
            }
        }
        if (deltaRps > 0 && useDeltaFlag[refNumDeltaPocs]) {
            if (posCount >= HevcShortTermRps::kMaxDeltaPocs)
                return false;
            out.deltaPocS1[posCount] = deltaRps;
            out.usedByCurrPicS1[posCount] = usedByCurrPicFlag[refNumDeltaPocs];
            posCount++;
        }
        for (uint32_t j = 0; j < ref.numPositivePics; j++) {
            const int32_t dPoc = ref.deltaPocS1[j] + deltaRps;
            const uint32_t flagIdx = static_cast<uint32_t>(ref.numNegativePics) + j;
            if (dPoc > 0 && useDeltaFlag[flagIdx]) {
                if (posCount >= HevcShortTermRps::kMaxDeltaPocs)
                    return false;
                out.deltaPocS1[posCount] = dPoc;
                out.usedByCurrPicS1[posCount] = usedByCurrPicFlag[flagIdx];
                posCount++;
            }
        }
        out.numPositivePics = static_cast<uint8_t>(posCount);
        return out.numDeltaPocs() <= HevcShortTermRps::kMaxDeltaPocs;
    }

    const uint32_t numNeg = br.ue();
    const uint32_t numPos = br.ue();
    if (br.overflowed() || numNeg > HevcShortTermRps::kMaxDeltaPocs ||
        numPos > HevcShortTermRps::kMaxDeltaPocs ||
        numNeg + numPos > HevcShortTermRps::kMaxDeltaPocs)
        return false;

    out.numNegativePics = static_cast<uint8_t>(numNeg);
    out.numPositivePics = static_cast<uint8_t>(numPos);
    int32_t prev = 0;
    for (uint32_t idx = 0; idx < numNeg; idx++) {
        const uint32_t deltaMinus1 = br.ue();
        const bool used = br.bit() != 0;
        if (br.overflowed() || deltaMinus1 > 32767u)
            return false;
        prev -= static_cast<int32_t>(deltaMinus1 + 1u);
        out.deltaPocS0[idx] = prev;
        out.usedByCurrPicS0[idx] = used;
    }
    prev = 0;
    for (uint32_t idx = 0; idx < numPos; idx++) {
        const uint32_t deltaMinus1 = br.ue();
        const bool used = br.bit() != 0;
        if (br.overflowed() || deltaMinus1 > 32767u)
            return false;
        prev += static_cast<int32_t>(deltaMinus1 + 1u);
        out.deltaPocS1[idx] = prev;
        out.usedByCurrPicS1[idx] = used;
    }
    return !br.overflowed();
}

bool skipHrdParameters(BitReader &br, bool commonInfPresentFlag, uint8_t maxNumSubLayersMinus1) {
    bool nalHrdPresent = false;
    bool vclHrdPresent = false;
    bool subPicHrdPresent = false;
    if (commonInfPresentFlag) {
        nalHrdPresent = br.bit() != 0;
        vclHrdPresent = br.bit() != 0;
        if (nalHrdPresent || vclHrdPresent) {
            subPicHrdPresent = br.bit() != 0;
            if (subPicHrdPresent)
                br.skip(19);
            br.skip(8);
            if (subPicHrdPresent)
                br.skip(4);
            br.skip(15);
        }
    }
    if (br.overflowed())
        return false;

    for (uint8_t idx = 0; idx <= maxNumSubLayersMinus1; idx++) {
        const bool fixedPicRateGeneral = br.bit() != 0;
        bool fixedPicRateWithinCvs = fixedPicRateGeneral;
        if (!fixedPicRateGeneral)
            fixedPicRateWithinCvs = br.bit() != 0;
        bool lowDelayHrd = false;
        if (fixedPicRateWithinCvs)
            br.ue();
        else
            lowDelayHrd = br.bit() != 0;
        uint32_t cpbCntMinus1 = 0;
        if (!lowDelayHrd) {
            cpbCntMinus1 = br.ue();
            if (cpbCntMinus1 > 31u)
                return false;
        }
        auto skipSubLayerHrd = [&]() -> bool {
            for (uint32_t cpb = 0; cpb <= cpbCntMinus1; cpb++) {
                br.ue();
                br.ue();
                if (subPicHrdPresent) {
                    br.ue();
                    br.ue();
                }
                br.bit();
            }
            return !br.overflowed();
        };
        if (nalHrdPresent && !skipSubLayerHrd())
            return false;
        if (vclHrdPresent && !skipSubLayerHrd())
            return false;
        if (br.overflowed())
            return false;
    }
    return !br.overflowed();
}

bool skipVuiParameters(BitReader &br, uint8_t maxSubLayersMinus1) {
    if (br.bit()) {
        const uint32_t aspectRatioIdc = br.bits(8);
        if (aspectRatioIdc == 255u)
            br.skip(32);
    }
    if (br.bit())
        br.bit();
    if (br.bit()) {
        br.skip(4);
        if (br.bit())
            br.skip(24);
    }
    if (br.bit()) {
        br.ue();
        br.ue();
    }
    br.skip(3);
    if (br.bit()) {
        br.ue();
        br.ue();
        br.ue();
        br.ue();
    }
    if (br.bit()) {
        br.skip(64);
        if (br.bit())
            br.ue();
        if (br.bit()) {
            if (!skipHrdParameters(br, true, maxSubLayersMinus1))
                return false;
        }
    }
    if (br.bit()) {
        br.skip(3);
        br.ue();
        br.ue();
        br.ue();
        br.ue();
        br.ue();
    }
    return !br.overflowed();
}

} // namespace

bool HevcParser::isVclNal(uint8_t nalType) {
    return nalType <= 31u;
}

bool HevcParser::isIrapNal(uint8_t nalType) {
    return nalType >= kNalBlaWLp && nalType <= 23u;
}

bool HevcParser::isIdrNal(uint8_t nalType) {
    return nalType == kNalIdrWRadl || nalType == kNalIdrNLp;
}

bool HevcParser::isBlaNal(uint8_t nalType) {
    return nalType == kNalBlaWLp || nalType == kNalBlaWRadl || nalType == kNalBlaNLp;
}

bool HevcParser::isSubLayerNonRefNal(uint8_t nalType) {
    return nalType == kNalTrailN || nalType == kNalTsaN || nalType == kNalStsaN ||
           nalType == kNalRadlN || nalType == kNalRaslN;
}

void HevcParser::reset() {
    for (uint32_t idx = 0; idx < kMaxVps; idx++)
        vps_[idx] = HevcVps{};
    for (uint32_t idx = 0; idx < kMaxSps; idx++)
        sps_[idx] = HevcSps{};
    for (uint32_t idx = 0; idx < kMaxPps; idx++)
        pps_[idx] = HevcPps{};
    for (uint32_t idx = 0; idx < kMaxDpbSlots; idx++)
        dpb_[idx] = DpbEntry{};
    current_ = HevcSliceHeader{};
    haveCurrent_ = false;
    failed_ = false;
    currentSps_ = nullptr;
    currentPps_ = nullptr;
    slices_ = 0;
    firstPicInBitstream_ = true;
    prevTid0PicOrderCntMsb_ = 0;
    prevTid0PicOrderCntLsb_ = 0;
    decodeCounter_ = 0;
}

HevcParser::Result HevcParser::fail() {
    failed_ = true;
    haveCurrent_ = false;
    currentSps_ = nullptr;
    currentPps_ = nullptr;
    slices_ = 0;
    return Result{};
}

bool HevcParser::parseVps(const uint8_t *rbsp, size_t size) {
    BitReader br(rbsp, size);
    HevcVps v{};
    v.vpsId = static_cast<uint8_t>(br.bits(4));
    br.skip(2);   // vps_base_layer_internal_flag, vps_base_layer_available_flag
    br.skip(6);   // vps_max_layers_minus1
    v.maxSubLayersMinus1 = static_cast<uint8_t>(br.bits(3));
    v.temporalIdNestingFlag = br.bit() != 0;
    const uint32_t reserved = br.bits(16);
    if (br.overflowed() || v.vpsId >= kMaxVps || v.maxSubLayersMinus1 > 6u || reserved != 0xffffu)
        return false;

    ProfileTierLevel ptl{};
    if (!parseProfileTierLevel(br, true, v.maxSubLayersMinus1, ptl))
        return false;
    v.generalProfileSpace = ptl.generalProfileSpace;
    v.generalTierFlag = ptl.generalTierFlag;
    v.generalProfileIdc = ptl.generalProfileIdc;
    v.generalLevelIdc = ptl.generalLevelIdc;
    v.valid = true;
    vps_[v.vpsId] = v;
    return true;
}

bool HevcParser::parseSps(const uint8_t *rbsp, size_t size) {
    BitReader br(rbsp, size);
    HevcSps s{};
    s.vpsId = static_cast<uint8_t>(br.bits(4));
    s.maxSubLayersMinus1 = static_cast<uint8_t>(br.bits(3));
    s.temporalIdNestingFlag = br.bit() != 0;
    if (br.overflowed() || s.vpsId >= kMaxVps || s.maxSubLayersMinus1 > 6u)
        return false;

    ProfileTierLevel ptl{};
    if (!parseProfileTierLevel(br, true, s.maxSubLayersMinus1, ptl))
        return false;
    s.generalProfileIdc = ptl.generalProfileIdc;
    s.generalLevelIdc = ptl.generalLevelIdc;

    const uint32_t spsId = br.ue();
    const uint32_t chromaFormatIdc = br.ue();
    if (br.overflowed() || spsId >= kMaxSps || chromaFormatIdc > 3u)
        return false;
    s.spsId = static_cast<uint8_t>(spsId);
    s.chromaFormatIdc = static_cast<uint8_t>(chromaFormatIdc);
    if (s.chromaFormatIdc == 3u)
        s.separateColourPlaneFlag = br.bit() != 0;

    s.picWidthInLumaSamples = br.ue();
    s.picHeightInLumaSamples = br.ue();
    if (br.overflowed() || s.picWidthInLumaSamples == 0 || s.picHeightInLumaSamples == 0 ||
        s.picWidthInLumaSamples > 16384u || s.picHeightInLumaSamples > 16384u)
        return false;

    s.conformanceWindowFlag = br.bit() != 0;
    if (s.conformanceWindowFlag) {
        s.confWinLeftOffset = br.ue();
        s.confWinRightOffset = br.ue();
        s.confWinTopOffset = br.ue();
        s.confWinBottomOffset = br.ue();
    }

    const uint32_t bdLuma = br.ue();
    const uint32_t bdChroma = br.ue();
    const uint32_t log2MaxPocLsbMinus4 = br.ue();
    if (br.overflowed() || bdLuma > 6u || bdChroma > 6u || log2MaxPocLsbMinus4 > 12u)
        return false;
    s.bitDepthLumaMinus8 = static_cast<uint8_t>(bdLuma);
    s.bitDepthChromaMinus8 = static_cast<uint8_t>(bdChroma);
    s.log2MaxPicOrderCntLsbMinus4 = static_cast<uint8_t>(log2MaxPocLsbMinus4);

    const bool subLayerOrderingPresent = br.bit() != 0;
    const uint8_t startIdx = subLayerOrderingPresent ? 0 : s.maxSubLayersMinus1;
    for (uint8_t idx = startIdx; idx <= s.maxSubLayersMinus1; idx++) {
        const uint32_t maxDec = br.ue();
        const uint32_t maxReorder = br.ue();
        const uint32_t maxLatency = br.ue();
        if (br.overflowed() || maxDec > 15u || maxReorder > maxDec)
            return false;
        s.maxDecPicBufferingMinus1[idx] = static_cast<uint8_t>(maxDec);
        s.maxNumReorderPics[idx] = static_cast<uint8_t>(maxReorder);
        s.maxLatencyIncreasePlus1[idx] = maxLatency;
    }
    if (!subLayerOrderingPresent) {
        for (uint8_t idx = 0; idx < s.maxSubLayersMinus1; idx++) {
            s.maxDecPicBufferingMinus1[idx] = s.maxDecPicBufferingMinus1[s.maxSubLayersMinus1];
            s.maxNumReorderPics[idx] = s.maxNumReorderPics[s.maxSubLayersMinus1];
            s.maxLatencyIncreasePlus1[idx] = s.maxLatencyIncreasePlus1[s.maxSubLayersMinus1];
        }
    }

    const uint32_t log2MinCbMinus3 = br.ue();
    const uint32_t log2DiffCb = br.ue();
    const uint32_t log2MinTbMinus2 = br.ue();
    const uint32_t log2DiffTb = br.ue();
    const uint32_t maxDepthInter = br.ue();
    const uint32_t maxDepthIntra = br.ue();
    if (br.overflowed() || log2MinCbMinus3 > 3u || log2DiffCb > 3u ||
        log2MinTbMinus2 > 3u || log2DiffTb > 3u ||
        maxDepthInter > 4u || maxDepthIntra > 4u)
        return false;
    const uint32_t minCbLog2 = log2MinCbMinus3 + 3u;
    const uint32_t ctbLog2 = minCbLog2 + log2DiffCb;
    if (ctbLog2 < 4u || ctbLog2 > 6u)
        return false;
    const uint32_t minCbSize = 1u << minCbLog2;
    if ((s.picWidthInLumaSamples % minCbSize) != 0 || (s.picHeightInLumaSamples % minCbSize) != 0)
        return false;
    s.log2MinLumaCodingBlockSizeMinus3 = static_cast<uint8_t>(log2MinCbMinus3);
    s.log2DiffMaxMinLumaCodingBlockSize = static_cast<uint8_t>(log2DiffCb);
    s.log2MinTransformBlockSizeMinus2 = static_cast<uint8_t>(log2MinTbMinus2);
    s.log2DiffMaxMinTransformBlockSize = static_cast<uint8_t>(log2DiffTb);
    s.maxTransformHierarchyDepthInter = static_cast<uint8_t>(maxDepthInter);
    s.maxTransformHierarchyDepthIntra = static_cast<uint8_t>(maxDepthIntra);

    s.scalingListEnabledFlag = br.bit() != 0;
    if (s.scalingListEnabledFlag) {
        s.spsScalingListDataPresentFlag = br.bit() != 0;
        if (s.spsScalingListDataPresentFlag) {
            if (!parseScalingListData(br, s.scalingListData))
                return false;
        }
    }

    s.ampEnabledFlag = br.bit() != 0;
    s.sampleAdaptiveOffsetEnabledFlag = br.bit() != 0;
    s.pcmEnabledFlag = br.bit() != 0;
    if (s.pcmEnabledFlag) {
        s.pcmSampleBitDepthLumaMinus1 = static_cast<uint8_t>(br.bits(4));
        s.pcmSampleBitDepthChromaMinus1 = static_cast<uint8_t>(br.bits(4));
        const uint32_t log2MinPcm = br.ue();
        const uint32_t log2DiffPcm = br.ue();
        if (br.overflowed() || log2MinPcm > 2u || log2DiffPcm > 2u)
            return false;
        s.log2MinPcmLumaCodingBlockSizeMinus3 = static_cast<uint8_t>(log2MinPcm);
        s.log2DiffMaxMinPcmLumaCodingBlockSize = static_cast<uint8_t>(log2DiffPcm);
        s.pcmLoopFilterDisabledFlag = br.bit() != 0;
    }

    const uint32_t numStRps = br.ue();
    if (br.overflowed() || numStRps > HevcSps::kMaxShortTermRps)
        return false;
    s.numShortTermRefPicSets = static_cast<uint8_t>(numStRps);
    for (uint32_t idx = 0; idx < numStRps; idx++) {
        if (!parseShortTermRefPicSet(br, idx, numStRps, s.shortTermRps, s.shortTermRps[idx]))
            return false;
    }

    s.longTermRefPicsPresentFlag = br.bit() != 0;
    if (s.longTermRefPicsPresentFlag) {
        const uint32_t numLtSps = br.ue();
        if (br.overflowed() || numLtSps > HevcSps::kMaxLongTermRefPicsSps)
            return false;
        s.numLongTermRefPicsSps = static_cast<uint8_t>(numLtSps);
        const uint32_t pocLsbBits = static_cast<uint32_t>(s.log2MaxPicOrderCntLsbMinus4) + 4u;
        for (uint32_t idx = 0; idx < numLtSps; idx++) {
            s.ltRefPicPocLsbSps[idx] = br.bits(pocLsbBits);
            s.usedByCurrPicLtSpsFlag[idx] = br.bit() != 0;
        }
    }

    s.spsTemporalMvpEnabledFlag = br.bit() != 0;
    s.strongIntraSmoothingEnabledFlag = br.bit() != 0;
    const bool vuiPresent = br.bit() != 0;
    if (vuiPresent && !skipVuiParameters(br, s.maxSubLayersMinus1))
        return false;
    const bool spsExtPresent = br.bit() != 0;
    if (br.overflowed())
        return false;
    if (!spsExtPresent && !br.trailingBitsHere())
        return false;

    // Refuse unsupported profiles/formats cleanly before admitting the SPS.
    if (s.chromaFormatIdc != 1u || s.separateColourPlaneFlag)
        return false;
    if ((s.bitDepthLumaMinus8 != 0u && s.bitDepthLumaMinus8 != 2u) ||
        (s.bitDepthChromaMinus8 != 0u && s.bitDepthChromaMinus8 != 2u))
        return false;

    s.valid = true;
    sps_[s.spsId] = s;
    return true;
}

bool HevcParser::parsePps(const uint8_t *rbsp, size_t size) {
    BitReader br(rbsp, size);
    HevcPps p{};
    const uint32_t ppsId = br.ue();
    const uint32_t spsId = br.ue();
    if (br.overflowed() || ppsId >= kMaxPps || spsId >= kMaxSps)
        return false;
    p.ppsId = static_cast<uint8_t>(ppsId);
    p.spsId = static_cast<uint8_t>(spsId);

    p.dependentSliceSegmentsEnabledFlag = br.bit() != 0;
    p.outputFlagPresentFlag = br.bit() != 0;
    p.numExtraSliceHeaderBits = static_cast<uint8_t>(br.bits(3));
    p.signDataHidingEnabledFlag = br.bit() != 0;
    p.cabacInitPresentFlag = br.bit() != 0;

    const uint32_t numRefL0 = br.ue();
    const uint32_t numRefL1 = br.ue();
    const int32_t initQpMinus26 = br.se();
    if (br.overflowed() || numRefL0 > 14u || numRefL1 > 14u ||
        initQpMinus26 < -38 || initQpMinus26 > 25)
        return false;
    p.numRefIdxL0DefaultActiveMinus1 = static_cast<uint8_t>(numRefL0);
    p.numRefIdxL1DefaultActiveMinus1 = static_cast<uint8_t>(numRefL1);
    p.initQpMinus26 = static_cast<int8_t>(initQpMinus26);

    p.constrainedIntraPredFlag = br.bit() != 0;
    p.transformSkipEnabledFlag = br.bit() != 0;
    p.cuQpDeltaEnabledFlag = br.bit() != 0;
    if (p.cuQpDeltaEnabledFlag) {
        const uint32_t diffCuQp = br.ue();
        if (br.overflowed() || diffCuQp > 3u)
            return false;
        p.diffCuQpDeltaDepth = static_cast<uint8_t>(diffCuQp);
    }

    const int32_t cbQpOff = br.se();
    const int32_t crQpOff = br.se();
    if (br.overflowed() || cbQpOff < -12 || cbQpOff > 12 || crQpOff < -12 || crQpOff > 12)
        return false;
    p.ppsCbQpOffset = static_cast<int8_t>(cbQpOff);
    p.ppsCrQpOffset = static_cast<int8_t>(crQpOff);
    p.ppsSliceChromaQpOffsetsPresentFlag = br.bit() != 0;
    p.weightedPredFlag = br.bit() != 0;
    p.weightedBipredFlag = br.bit() != 0;
    p.transquantBypassEnabledFlag = br.bit() != 0;
    p.tilesEnabledFlag = br.bit() != 0;
    p.entropyCodingSyncEnabledFlag = br.bit() != 0;

    if (p.tilesEnabledFlag) {
        const uint32_t numColsMinus1 = br.ue();
        const uint32_t numRowsMinus1 = br.ue();
        if (br.overflowed() || numColsMinus1 >= phx_vcn_msg::kH265TileCols ||
            numRowsMinus1 >= phx_vcn_msg::kH265TileRows)
            return false;
        p.numTileColumnsMinus1 = static_cast<uint8_t>(numColsMinus1);
        p.numTileRowsMinus1 = static_cast<uint8_t>(numRowsMinus1);
        p.uniformSpacingFlag = br.bit() != 0;
        if (!p.uniformSpacingFlag) {
            for (uint32_t col = 0; col < numColsMinus1; col++) {
                const uint32_t w = br.ue();
                if (br.overflowed() || w > 0xffffu)
                    return false;
                p.columnWidthMinus1[col] = static_cast<uint16_t>(w);
            }
            for (uint32_t row = 0; row < numRowsMinus1; row++) {
                const uint32_t h = br.ue();
                if (br.overflowed() || h > 0xffffu)
                    return false;
                p.rowHeightMinus1[row] = static_cast<uint16_t>(h);
            }
        }
        p.loopFilterAcrossTilesEnabledFlag = br.bit() != 0;
    } else {
        p.uniformSpacingFlag = true;
        p.loopFilterAcrossTilesEnabledFlag = true;
    }

    p.ppsLoopFilterAcrossSlicesEnabledFlag = br.bit() != 0;
    p.deblockingFilterControlPresentFlag = br.bit() != 0;
    if (p.deblockingFilterControlPresentFlag) {
        p.deblockingFilterOverrideEnabledFlag = br.bit() != 0;
        p.ppsDeblockingFilterDisabledFlag = br.bit() != 0;
        if (!p.ppsDeblockingFilterDisabledFlag) {
            const int32_t beta = br.se();
            const int32_t tc = br.se();
            if (br.overflowed() || beta < -6 || beta > 6 || tc < -6 || tc > 6)
                return false;
            p.ppsBetaOffsetDiv2 = static_cast<int8_t>(beta);
            p.ppsTcOffsetDiv2 = static_cast<int8_t>(tc);
        }
    }

    p.ppsScalingListDataPresentFlag = br.bit() != 0;
    if (p.ppsScalingListDataPresentFlag) {
        if (!parseScalingListData(br, p.scalingListData))
            return false;
    }

    p.listsModificationPresentFlag = br.bit() != 0;
    const uint32_t parallelMerge = br.ue();
    if (br.overflowed() || parallelMerge > 4u)
        return false;
    p.log2ParallelMergeLevelMinus2 = static_cast<uint8_t>(parallelMerge);
    p.sliceSegmentHeaderExtensionPresentFlag = br.bit() != 0;
    const bool ppsExtPresent = br.bit() != 0;
    if (br.overflowed())
        return false;
    if (!ppsExtPresent && !br.trailingBitsHere())
        return false;

    p.valid = true;
    pps_[p.ppsId] = p;
    return true;
}

bool HevcParser::parseSliceHeader(uint8_t nalType, uint8_t layerId, uint8_t temporalId,
                                  const uint8_t *rbsp, size_t size, HevcSliceHeader &out) const {
    BitReader br(rbsp, size);
    out = HevcSliceHeader{};
    out.nalUnitType = nalType;
    out.nuhLayerId = layerId;
    out.temporalId = temporalId;

    out.firstSliceSegmentInPicFlag = br.bit() != 0;
    if (isIrapNal(nalType))
        out.noOutputOfPriorPicsFlag = br.bit() != 0;

    const uint32_t ppsId = br.ue();
    if (br.overflowed() || ppsId >= kMaxPps || !pps_[ppsId].valid)
        return false;
    const HevcPps &pps = pps_[ppsId];
    if (pps.spsId >= kMaxSps || !sps_[pps.spsId].valid)
        return false;
    const HevcSps &sps = sps_[pps.spsId];
    out.ppsId = static_cast<uint8_t>(ppsId);

    if (!out.firstSliceSegmentInPicFlag) {
        if (pps.dependentSliceSegmentsEnabledFlag)
            out.dependentSliceSegmentFlag = br.bit() != 0;
        const uint32_t addrBits = ceilLog2(sps.picSizeInCtbsY());
        if (addrBits > 0)
            out.sliceSegmentAddress = br.bits(addrBits);
        if (br.overflowed() || out.sliceSegmentAddress >= sps.picSizeInCtbsY())
            return false;
    }

    if (out.dependentSliceSegmentFlag)
        return !br.overflowed();

    if (pps.numExtraSliceHeaderBits > 0)
        br.skip(pps.numExtraSliceHeaderBits);

    const uint32_t sliceType = br.ue();
    if (br.overflowed() || sliceType > 2u)
        return false;
    if (isIrapNal(nalType) && sliceType != 2u)
        return false;
    out.sliceType = static_cast<uint8_t>(sliceType);

    if (pps.outputFlagPresentFlag)
        out.picOutputFlag = br.bit() != 0;
    else
        out.picOutputFlag = true;

    if (sps.separateColourPlaneFlag)
        br.skip(2);

    if (!isIdrNal(nalType)) {
        const uint32_t pocLsbBits = static_cast<uint32_t>(sps.log2MaxPicOrderCntLsbMinus4) + 4u;
        out.picOrderCntLsb = br.bits(pocLsbBits);
        out.shortTermRefPicSetSpsFlag = br.bit() != 0;
        if (br.overflowed())
            return false;

        if (!out.shortTermRefPicSetSpsFlag) {
            const size_t startBit = br.bitOffset();
            if (!parseShortTermRefPicSet(br, sps.numShortTermRefPicSets, sps.numShortTermRefPicSets,
                                         sps.shortTermRps, out.inlineShortTermRps,
                                         &out.numDeltaPocsOfRefRpsIdx))
                return false;
            const size_t consumed = br.bitOffset() - startBit;
            if (consumed > 0xffffu)
                return false;
            out.numBitsForStRefPicSetInSlice = static_cast<uint32_t>(consumed);
        } else if (sps.numShortTermRefPicSets > 1u) {
            const uint32_t idxBits = ceilLog2(sps.numShortTermRefPicSets);
            const uint32_t idx = br.bits(idxBits);
            if (br.overflowed() || idx >= sps.numShortTermRefPicSets)
                return false;
            out.shortTermRefPicSetIdx = static_cast<uint8_t>(idx);
        } else if (sps.numShortTermRefPicSets == 0u) {
            return false;
        }

        if (sps.longTermRefPicsPresentFlag) {
            uint32_t numLtSps = 0;
            if (sps.numLongTermRefPicsSps > 0u) {
                numLtSps = br.ue();
                if (br.overflowed() || numLtSps > sps.numLongTermRefPicsSps)
                    return false;
            }
            const uint32_t numLtPics = br.ue();
            if (br.overflowed() || numLtSps + numLtPics > HevcSliceHeader::kMaxLongTermRefs)
                return false;
            out.numLongTermSps = static_cast<uint8_t>(numLtSps);
            out.numLongTermPics = static_cast<uint8_t>(numLtPics);

            const uint32_t totalLt = numLtSps + numLtPics;
            const uint32_t spsIdxBits = ceilLog2(sps.numLongTermRefPicsSps);
            for (uint32_t idx = 0; idx < totalLt; idx++) {
                if (idx < numLtSps) {
                    uint32_t ltIdxSps = 0;
                    if (sps.numLongTermRefPicsSps > 1u) {
                        ltIdxSps = br.bits(spsIdxBits);
                        if (br.overflowed() || ltIdxSps >= sps.numLongTermRefPicsSps)
                            return false;
                    }
                    out.ltPocLsb[idx] = sps.ltRefPicPocLsbSps[ltIdxSps];
                    out.ltUsedByCurrPic[idx] = sps.usedByCurrPicLtSpsFlag[ltIdxSps];
                } else {
                    out.ltPocLsb[idx] = br.bits(pocLsbBits);
                    out.ltUsedByCurrPic[idx] = br.bit() != 0;
                }
                out.ltDeltaPocMsbPresent[idx] = br.bit() != 0;
                if (out.ltDeltaPocMsbPresent[idx])
                    out.ltDeltaPocMsbCycle[idx] = br.ue();
                if (br.overflowed())
                    return false;
            }
        }
    }

    return !br.overflowed();
}

int32_t HevcParser::computePicOrderCnt(const HevcSliceHeader &h, const HevcSps &s) {
    const uint32_t maxPocLsb = 1u << (static_cast<uint32_t>(s.log2MaxPicOrderCntLsbMinus4) + 4u);
    const bool noRaslOutput = isIdrNal(h.nalUnitType) || isBlaNal(h.nalUnitType) ||
                              (h.nalUnitType == kNalCraNut && firstPicInBitstream_);
    int32_t pocMsb = 0;
    uint32_t pocLsb = isIdrNal(h.nalUnitType) ? 0u : h.picOrderCntLsb;

    if (isIrapNal(h.nalUnitType) && noRaslOutput) {
        pocMsb = 0;
    } else {
        const int32_t prevMsb = prevTid0PicOrderCntMsb_;
        const int32_t prevLsb = static_cast<int32_t>(prevTid0PicOrderCntLsb_);
        const int32_t curLsb = static_cast<int32_t>(pocLsb);
        const int32_t half = static_cast<int32_t>(maxPocLsb / 2u);
        if (curLsb < prevLsb && (prevLsb - curLsb) >= half)
            pocMsb = prevMsb + static_cast<int32_t>(maxPocLsb);
        else if (curLsb > prevLsb && (curLsb - prevLsb) > half)
            pocMsb = prevMsb - static_cast<int32_t>(maxPocLsb);
        else
            pocMsb = prevMsb;
    }

    const bool isTid0Ref = (h.temporalId == 0u) &&
                           !isSubLayerNonRefNal(h.nalUnitType) &&
                           h.nalUnitType != kNalRadlR &&
                           h.nalUnitType != kNalRaslR;
    if (isTid0Ref) {
        prevTid0PicOrderCntMsb_ = pocMsb;
        prevTid0PicOrderCntLsb_ = pocLsb;
    }
    firstPicInBitstream_ = false;
    return pocMsb + static_cast<int32_t>(pocLsb);
}

uint8_t HevcParser::allocateSlot() {
    for (uint8_t idx = 0; idx < kMaxDpbSlots; idx++) {
        if (!dpb_[idx].inUse)
            return idx;
    }
    // Fallback: recycle oldest non-reference slot if caller did not release it explicitly.
    uint8_t victim = 0xff;
    for (uint8_t idx = 0; idx < kMaxDpbSlots; idx++) {
        if (!dpb_[idx].isReference) {
            if (victim == 0xff || dpb_[idx].decodeOrder < dpb_[victim].decodeOrder)
                victim = idx;
        }
    }
    if (victim != 0xff) {
        dpb_[victim] = DpbEntry{};
        return victim;
    }
    return 0xff;
}

bool HevcParser::releaseSlot(uint8_t slot) {
    if (slot >= kMaxDpbSlots || !dpb_[slot].inUse)
        return false;
    dpb_[slot].outputDone = true;
    if (!dpb_[slot].isReference)
        dpb_[slot] = DpbEntry{};
    return true;
}

HevcParser::Result HevcParser::finishPicture() {
    Result res{};
    res.ok = true;
    if (!haveCurrent_ || !currentSps_ || !currentPps_)
        return res;

    const HevcSliceHeader &h = current_;
    const HevcSps &s = *currentSps_;
    const HevcPps &p = *currentPps_;

    HevcPicture pic{};
    pic.header = h;
    pic.sps = &s;
    pic.pps = &p;
    pic.irap = isIrapNal(h.nalUnitType);
    pic.idr = isIdrNal(h.nalUnitType);
    pic.isReference = !isSubLayerNonRefNal(h.nalUnitType);
    pic.picOutputFlag = h.picOutputFlag;
    pic.sliceType = h.sliceType;
    pic.slices = slices_;
    pic.numBitsForStRefPicSetInSlice = h.numBitsForStRefPicSetInSlice;
    pic.numDeltaPocsOfRefRpsIdx = h.numDeltaPocsOfRefRpsIdx;
    pic.picOrderCntVal = computePicOrderCnt(h, s);

    memset(pic.refPicSetStCurrBefore, 0xff, sizeof(pic.refPicSetStCurrBefore));
    memset(pic.refPicSetStCurrAfter, 0xff, sizeof(pic.refPicSetStCurrAfter));
    memset(pic.refPicSetLtCurr, 0xff, sizeof(pic.refPicSetLtCurr));

    // Evaluate RPS (H.265 8.3.2) and mark DPB references accordingly.
    bool keepAsRef[kMaxDpbSlots] = {};
    bool keepAsLongTerm[kMaxDpbSlots] = {};

    auto findSlotByPoc = [&](int32_t targetPoc) -> uint8_t {
        for (uint8_t slot = 0; slot < kMaxDpbSlots; slot++) {
            if (dpb_[slot].inUse && dpb_[slot].isReference && dpb_[slot].poc == targetPoc)
                return slot;
        }
        return 0xff;
    };
    auto findSlotByPocLsb = [&](uint32_t targetLsb) -> uint8_t {
        for (uint8_t slot = 0; slot < kMaxDpbSlots; slot++) {
            if (dpb_[slot].inUse && dpb_[slot].isReference && dpb_[slot].pocLsb == targetLsb)
                return slot;
        }
        return 0xff;
    };

    const bool clearDpb = isIdrNal(h.nalUnitType) || isBlaNal(h.nalUnitType);
    if (!clearDpb) {
        const HevcShortTermRps &rps =
            h.shortTermRefPicSetSpsFlag ? s.shortTermRps[h.shortTermRefPicSetIdx] : h.inlineShortTermRps;

        uint32_t stBeforeCnt = 0;
        for (uint32_t idx = 0; idx < rps.numNegativePics; idx++) {
            const int32_t refPoc = pic.picOrderCntVal + rps.deltaPocS0[idx];
            const uint8_t slot = findSlotByPoc(refPoc);
            if (slot == 0xff)
                continue;
            keepAsRef[slot] = true;
            if (rps.usedByCurrPicS0[idx]) {
                if (stBeforeCnt >= phx_vcn_msg::kH265MaxRpsArray)
                    return fail();
                pic.refPicSetStCurrBefore[stBeforeCnt++] = slot;
            }
        }

        uint32_t stAfterCnt = 0;
        for (uint32_t idx = 0; idx < rps.numPositivePics; idx++) {
            const int32_t refPoc = pic.picOrderCntVal + rps.deltaPocS1[idx];
            const uint8_t slot = findSlotByPoc(refPoc);
            if (slot == 0xff)
                continue;
            keepAsRef[slot] = true;
            if (rps.usedByCurrPicS1[idx]) {
                if (stAfterCnt >= phx_vcn_msg::kH265MaxRpsArray)
                    return fail();
                pic.refPicSetStCurrAfter[stAfterCnt++] = slot;
            }
        }

        const uint32_t maxPocLsb = 1u << (static_cast<uint32_t>(s.log2MaxPicOrderCntLsbMinus4) + 4u);
        const uint32_t totalLt = static_cast<uint32_t>(h.numLongTermSps) + h.numLongTermPics;
        uint32_t ltCurrCnt = 0;
        uint32_t deltaPocMsbCycleLt = 0;
        for (uint32_t idx = 0; idx < totalLt; idx++) {
            if (idx == 0 || idx == h.numLongTermSps)
                deltaPocMsbCycleLt = h.ltDeltaPocMsbCycle[idx];
            else
                deltaPocMsbCycleLt += h.ltDeltaPocMsbCycle[idx];

            uint8_t slot = 0xff;
            if (h.ltDeltaPocMsbPresent[idx]) {
                const int32_t pocMsb = pic.picOrderCntVal - static_cast<int32_t>(pic.picOrderCntVal & (maxPocLsb - 1u));
                const int32_t targetPoc = pocMsb - static_cast<int32_t>(deltaPocMsbCycleLt * maxPocLsb) +
                                          static_cast<int32_t>(h.ltPocLsb[idx]);
                slot = findSlotByPoc(targetPoc);
            } else {
                slot = findSlotByPocLsb(h.ltPocLsb[idx]);
            }
            if (slot == 0xff)
                continue;
            keepAsRef[slot] = true;
            keepAsLongTerm[slot] = true;
            if (h.ltUsedByCurrPic[idx]) {
                if (ltCurrCnt >= phx_vcn_msg::kH265MaxRpsArray)
                    return fail();
                pic.refPicSetLtCurr[ltCurrCnt++] = slot;
            }
        }
    }

    // Unmark DPB entries no longer referenced by this picture's RPS (H.265 8.3.2).
    for (uint8_t slot = 0; slot < kMaxDpbSlots; slot++) {
        if (!dpb_[slot].inUse)
            continue;
        if (keepAsRef[slot]) {
            dpb_[slot].isReference = true;
            dpb_[slot].longTerm = keepAsLongTerm[slot];
        } else {
            dpb_[slot].isReference = false;
            dpb_[slot].longTerm = false;
            if (dpb_[slot].outputDone)
                dpb_[slot] = DpbEntry{};
        }
    }

    // Snapshot active DPB references BEFORE inserting the current picture.
    uint32_t refCount = 0;
    for (uint8_t slot = 0; slot < kMaxDpbSlots; slot++) {
        if (!dpb_[slot].inUse || !dpb_[slot].isReference)
            continue;
        if (refCount >= phx_vcn_msg::kH265MaxRefPics)
            return fail();
        pic.refSlotIndex[refCount] = slot;
        pic.refPicOrderCnt[refCount] = dpb_[slot].poc;
        pic.refIsLongTerm[refCount] = dpb_[slot].longTerm;
        refCount++;
    }
    pic.referenceSlotCount = refCount;

    // Allocate a slot for the current picture and insert it into the DPB.
    const uint8_t curSlot = allocateSlot();
    if (curSlot >= kMaxDpbSlots)
        return fail();
    const uint32_t pocMask = (1u << (static_cast<uint32_t>(s.log2MaxPicOrderCntLsbMinus4) + 4u)) - 1u;
    dpb_[curSlot].inUse = true;
    dpb_[curSlot].isReference = pic.isReference;
    dpb_[curSlot].longTerm = false;
    dpb_[curSlot].outputDone = false;
    dpb_[curSlot].poc = pic.picOrderCntVal;
    dpb_[curSlot].pocLsb = static_cast<uint32_t>(pic.picOrderCntVal) & pocMask;
    dpb_[curSlot].decodeOrder = ++decodeCounter_;

    pic.slotIndex = curSlot;
    for (uint8_t slot = 0; slot < kMaxDpbSlots; slot++)
        pic.slotInUse[slot] = dpb_[slot].inUse;

    haveCurrent_ = false;
    currentSps_ = nullptr;
    currentPps_ = nullptr;
    slices_ = 0;

    res.completedPicture = true;
    res.picture = pic;
    return res;
}

HevcParser::Result HevcParser::parseNal(const uint8_t *nal, size_t size) {
    if (failed_)
        return Result{};
    if (!nal || size < 2)
        return fail();

    const uint8_t b0 = nal[0];
    const uint8_t b1 = nal[1];
    if ((b0 & 0x80u) != 0)
        return fail();
    const uint8_t nalType = (b0 >> 1) & 0x3fu;
    const uint8_t layerId = static_cast<uint8_t>(((b0 & 0x01u) << 5) | ((b1 >> 3) & 0x1fu));
    const uint8_t temporalIdPlus1 = b1 & 0x07u;
    if (temporalIdPlus1 == 0u || layerId != 0u)
        return fail();
    const uint8_t temporalId = static_cast<uint8_t>(temporalIdPlus1 - 1u);

    const std::vector<uint8_t> rbsp = ebspToRbsp(nal + 2, size - 2);

    if (nalType == kNalVps) {
        if (!parseVps(rbsp.data(), rbsp.size()))
            return fail();
        Result res{};
        res.ok = true;
        return res;
    }
    if (nalType == kNalSps) {
        if (!parseSps(rbsp.data(), rbsp.size()))
            return fail();
        Result res{};
        res.ok = true;
        return res;
    }
    if (nalType == kNalPps) {
        if (!parsePps(rbsp.data(), rbsp.size()))
            return fail();
        Result res{};
        res.ok = true;
        return res;
    }
    if (!isVclNal(nalType)) {
        Result res{};
        res.ok = true;
        return res;
    }

    // VCL NAL unit: only defined H.265 VCL slice types (0..9, 16..21) are accepted.
    const bool knownSliceType = (nalType <= kNalRaslR) || (nalType >= kNalBlaWLp && nalType <= kNalCraNut);
    if (!knownSliceType)
        return fail();

    HevcSliceHeader hdr{};
    if (!parseSliceHeader(nalType, layerId, temporalId, rbsp.data(), rbsp.size(), hdr))
        return fail();

    Result res{};
    res.ok = true;
    if (hdr.firstSliceSegmentInPicFlag) {
        if (haveCurrent_) {
            res = finishPicture();
            if (!res.ok)
                return res;
        }
        current_ = hdr;
        currentPps_ = &pps_[hdr.ppsId];
        currentSps_ = &sps_[currentPps_->spsId];
        haveCurrent_ = true;
        slices_ = 1u;
    } else {
        if (!haveCurrent_)
            return fail();
        if (hdr.ppsId != current_.ppsId || hdr.nalUnitType != current_.nalUnitType)
            return fail();
        if (!hdr.dependentSliceSegmentFlag && hdr.picOrderCntLsb != current_.picOrderCntLsb)
            return fail();
        slices_++;
    }
    return res;
}

HevcParser::Result HevcParser::flush() {
    if (failed_)
        return Result{};
    return finishPicture();
}

HevcParser::Result HevcParser::parseAnnexB(const uint8_t *data, size_t size) {
    Result last{};
    last.ok = !failed_;
    const std::vector<NalUnit> units = splitAnnexB(data, size);
    for (const NalUnit &u : units) {
        const Result cur = parseNal(u.data, u.size);
        if (!cur.ok)
            return cur;
        if (cur.completedPicture)
            last = cur;
    }
    const Result end = flush();
    if (!end.ok)
        return end;
    return end.completedPicture ? end : last;
}

HevcParser::Result HevcParser::parseLengthPrefixed(const uint8_t *data, size_t size, uint32_t lengthSize) {
    Result last{};
    last.ok = !failed_;
    const std::vector<NalUnit> units = splitLengthPrefixed(data, size, lengthSize);
    for (const NalUnit &u : units) {
        const Result cur = parseNal(u.data, u.size);
        if (!cur.ok)
            return cur;
        if (cur.completedPicture)
            last = cur;
    }
    const Result end = flush();
    if (!end.ok)
        return end;
    return end.completedPicture ? end : last;
}

} // namespace phx_vcn
