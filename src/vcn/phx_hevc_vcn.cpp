//
//  phx_hevc_vcn.cpp — HEVC-to-VCN message translation, scaling list derivation, and P010/NV12
//  linear surface layout.
//
#include "phx_hevc_vcn.h"

#include <string.h>
#include <algorithm>

namespace phx_vcn {

using namespace phx_vcn_msg;

namespace {

constexpr uint32_t kLinearPitchAlign = 256u;
constexpr uint8_t kDitheringRandom = 5u;   // Mesa ac_vcn_dec.c RDECODE_DITHERING_RANDOM

// ITU-T H.265 Table 7-5 / Table 7-6 default scaling lists.
const uint8_t kDefaultHevc4x4[16] = {
    16, 16, 16, 16, 16, 16, 16, 16,
    16, 16, 16, 16, 16, 16, 16, 16,
};

const uint8_t kDefaultHevcIntra8x8[64] = {
    16, 16, 16, 16, 16, 16, 16, 16,
    16, 16, 17, 16, 17, 16, 17, 18,
    17, 18, 18, 17, 18, 21, 19, 20,
    21, 20, 19, 21, 24, 22, 22, 24,
    24, 22, 22, 24, 25, 25, 27, 30,
    27, 25, 25, 29, 31, 35, 35, 31,
    29, 36, 41, 44, 41, 36, 47, 54,
    54, 47, 65, 70, 65, 88, 88, 115,
};

const uint8_t kDefaultHevcInter8x8[64] = {
    16, 16, 16, 16, 16, 16, 16, 16,
    16, 16, 17, 17, 17, 17, 17, 18,
    18, 18, 18, 18, 18, 20, 20, 20,
    20, 20, 20, 20, 24, 24, 24, 24,
    24, 24, 24, 24, 25, 25, 25, 25,
    25, 25, 25, 28, 28, 28, 28, 28,
    28, 33, 33, 33, 33, 33, 41, 41,
    41, 41, 54, 54, 54, 71, 71, 91,
};

bool isPowerOfTwo(uint32_t value) {
    return value != 0u && (value & (value - 1u)) == 0u;
}

bool alignUp32(uint64_t value, uint32_t alignment, uint32_t &out) {
    if (!isPowerOfTwo(alignment))
        return false;
    const uint64_t aligned = (value + alignment - 1u) & ~static_cast<uint64_t>(alignment - 1u);
    if (aligned > 0xffffffffu)
        return false;
    out = static_cast<uint32_t>(aligned);
    return true;
}

} // namespace

bool computeHevcCropRect(const HevcSps &sps, CropRect &out) {
    out = CropRect{};
    if (!sps.valid || sps.chromaFormatIdc != 1u || sps.separateColourPlaneFlag)
        return false;
    const uint64_t codedW = sps.picWidthInLumaSamples;
    const uint64_t codedH = sps.picHeightInLumaSamples;
    if (codedW == 0 || codedH == 0)
        return false;
    // H.265 7.4.3.2.1: for 4:2:0 (SubWidthC == 2, SubHeightC == 2), crop unit is 2x2.
    const uint64_t left = sps.conformanceWindowFlag ? static_cast<uint64_t>(sps.confWinLeftOffset) * 2u : 0u;
    const uint64_t right = sps.conformanceWindowFlag ? static_cast<uint64_t>(sps.confWinRightOffset) * 2u : 0u;
    const uint64_t top = sps.conformanceWindowFlag ? static_cast<uint64_t>(sps.confWinTopOffset) * 2u : 0u;
    const uint64_t bottom = sps.conformanceWindowFlag ? static_cast<uint64_t>(sps.confWinBottomOffset) * 2u : 0u;
    if (left + right >= codedW || top + bottom >= codedH)
        return false;
    out.left = static_cast<uint32_t>(left);
    out.top = static_cast<uint32_t>(top);
    out.width = static_cast<uint32_t>(codedW - left - right);
    out.height = static_cast<uint32_t>(codedH - top - bottom);
    return true;
}

uint32_t hevcDpbAlignment(const HevcSps &sps) {
    if (sps.picWidthInLumaSamples <= 32u)
        return 32u;
    return sps.maxBitDepth() == 10u ? 64u : 32u;
}

uint64_t linearP010SurfaceBytes(uint32_t width, uint32_t height, uint32_t dpbAlignment) {
    if (width == 0 || height == 0 || dpbAlignment < 2 || !isPowerOfTwo(dpbAlignment))
        return 0;
    uint32_t pitch = 0;
    uint32_t alignedH = 0;
    if (!alignUp32(static_cast<uint64_t>(width) * 2u, kLinearPitchAlign, pitch) ||
        !alignUp32(height, dpbAlignment, alignedH))
        return 0;
    const uint64_t lumaBytes = static_cast<uint64_t>(pitch) * alignedH;
    const uint64_t chromaBytes = static_cast<uint64_t>(pitch) * (alignedH / 2u);
    if (lumaBytes > 0xffffffffu || chromaBytes > 0xffffffffu)
        return 0;
    const uint64_t total = lumaBytes + chromaBytes;
    return (total + kLinearPitchAlign - 1u) & ~static_cast<uint64_t>(kLinearPitchAlign - 1u);
}

Surface makeLinearP010Surface(uint64_t baseVa, uint32_t width, uint32_t height, uint32_t dpbAlignment) {
    Surface surf{};
    if (baseVa == 0 || (baseVa & (kLinearPitchAlign - 1u)) != 0)
        return surf;
    if (width == 0 || height == 0 || dpbAlignment < 2 || !isPowerOfTwo(dpbAlignment))
        return surf;
    uint32_t pitch = 0;
    uint32_t alignedH = 0;
    if (!alignUp32(static_cast<uint64_t>(width) * 2u, kLinearPitchAlign, pitch) ||
        !alignUp32(height, dpbAlignment, alignedH))
        return surf;
    const uint64_t lumaBytes = static_cast<uint64_t>(pitch) * alignedH;
    const uint64_t chromaBytes = static_cast<uint64_t>(pitch) * (alignedH / 2u);
    if (lumaBytes > 0xffffffffu || chromaBytes > 0xffffffffu)
        return surf;
    if (baseVa > UINT64_MAX - (lumaBytes + chromaBytes))
        return surf;
    surf.lumaVa = baseVa;
    surf.chromaVa = baseVa + lumaBytes;
    surf.lumaPitch = pitch;
    surf.chromaPitch = pitch;
    surf.alignedHeight = alignedH;
    surf.chromaAlignedHeight = alignedH / 2u;
    surf.sliceSize = static_cast<uint32_t>(lumaBytes);
    surf.totalSize = static_cast<uint32_t>(lumaBytes);
    surf.chromaTotalSize = static_cast<uint32_t>(chromaBytes);
    surf.swizzleMode = 0;
    surf.tileSwizzle = 0;
    surf.chromaTileSwizzle = 0;
    return surf;
}

void deriveHevcScalingLists(const HevcSps &sps, const HevcPps &pps,
                            HevcIts &itsOut,
                            uint8_t dcCoef16x16Out[6], uint8_t dcCoef32x32Out[2]) {
    itsOut = HevcIts{};
    memset(dcCoef16x16Out, 16, 6);
    memset(dcCoef32x32Out, 16, 2);

    if (!sps.scalingListEnabledFlag) {
        memset(&itsOut, 16, sizeof(itsOut));
        return;
    }

    const HevcScalingListData *src = nullptr;
    if (pps.ppsScalingListDataPresentFlag && pps.scalingListData.present)
        src = &pps.scalingListData;
    else if (sps.spsScalingListDataPresentFlag && sps.scalingListData.present)
        src = &sps.scalingListData;

    if (src) {
        memcpy(itsOut.scalingList4x4, src->scalingList4x4, sizeof(itsOut.scalingList4x4));
        memcpy(itsOut.scalingList8x8, src->scalingList8x8, sizeof(itsOut.scalingList8x8));
        memcpy(itsOut.scalingList16x16, src->scalingList16x16, sizeof(itsOut.scalingList16x16));
        memcpy(itsOut.scalingList32x32, src->scalingList32x32, sizeof(itsOut.scalingList32x32));
        memcpy(dcCoef16x16Out, src->dcCoef16x16, 6);
        memcpy(dcCoef32x32Out, src->dcCoef32x32, 2);
        return;
    }

    for (uint32_t idx = 0; idx < 6; idx++) {
        memcpy(itsOut.scalingList4x4[idx], kDefaultHevc4x4, 16);
        const uint8_t *def64 = (idx < 3) ? kDefaultHevcIntra8x8 : kDefaultHevcInter8x8;
        memcpy(itsOut.scalingList8x8[idx], def64, 64);
        memcpy(itsOut.scalingList16x16[idx], def64, 64);
        dcCoef16x16Out[idx] = 16;
    }
    memcpy(itsOut.scalingList32x32[0], kDefaultHevcIntra8x8, 64);
    memcpy(itsOut.scalingList32x32[1], kDefaultHevcInter8x8, 64);
    dcCoef32x32Out[0] = 16;
    dcCoef32x32Out[1] = 16;
}

bool buildHevcMessage(const HevcPicture &pic, MessageHevc &msg, HevcIts &its,
                      uint32_t &dpbArraySizeOut, HevcOutputFormat outputFormat) {
    msg = MessageHevc{};
    its = HevcIts{};
    dpbArraySizeOut = 0;

    if (!pic.sps || !pic.pps || !pic.sps->valid || !pic.pps->valid)
        return false;
    const HevcSps &sps = *pic.sps;
    const HevcPps &pps = *pic.pps;
    const uint32_t dpbArraySize = std::min<uint32_t>(static_cast<uint32_t>(sps.spsMaxDecPicBufferingMinus1()) + 1u,
                                                     kH265MaxRefPics);
    if (pic.slotIndex >= kMaxDpbSlots || pic.referenceSlotCount > kH265MaxRefPics ||
        pic.referenceSlotCount > dpbArraySize)
        return false;
    if (sps.chromaFormatIdc != 1u || sps.separateColourPlaneFlag)
        return false;
    const bool is10Bit = (sps.bitDepthLumaMinus8 != 0u || sps.bitDepthChromaMinus8 != 0u);
    if (!is10Bit && outputFormat == HevcOutputFormat::P010)
        return false;

    // spsInfoFlags (Mesa ac_vcn_dec.c build_hevc_msg lines 1204-1213)
    msg.spsInfoFlags = 0;
    msg.spsInfoFlags |= static_cast<uint32_t>(sps.scalingListEnabledFlag) << 0;
    msg.spsInfoFlags |= static_cast<uint32_t>(sps.ampEnabledFlag) << 1;
    msg.spsInfoFlags |= static_cast<uint32_t>(sps.sampleAdaptiveOffsetEnabledFlag) << 2;
    msg.spsInfoFlags |= static_cast<uint32_t>(sps.pcmEnabledFlag) << 3;
    msg.spsInfoFlags |= static_cast<uint32_t>(sps.pcmLoopFilterDisabledFlag) << 4;
    msg.spsInfoFlags |= static_cast<uint32_t>(sps.longTermRefPicsPresentFlag) << 5;
    msg.spsInfoFlags |= static_cast<uint32_t>(sps.spsTemporalMvpEnabledFlag) << 6;
    msg.spsInfoFlags |= static_cast<uint32_t>(sps.strongIntraSmoothingEnabledFlag) << 7;
    msg.spsInfoFlags |= static_cast<uint32_t>(sps.separateColourPlaneFlag) << 8;
    msg.spsInfoFlags |= static_cast<uint32_t>(pic.numBitsForStRefPicSetInSlice != 0u) << 11;

    // ppsInfoFlags (Mesa ac_vcn_dec.c build_hevc_msg lines 1215-1234)
    msg.ppsInfoFlags = 0;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.dependentSliceSegmentsEnabledFlag) << 0;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.outputFlagPresentFlag) << 1;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.signDataHidingEnabledFlag) << 2;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.cabacInitPresentFlag) << 3;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.constrainedIntraPredFlag) << 4;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.transformSkipEnabledFlag) << 5;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.cuQpDeltaEnabledFlag) << 6;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.ppsSliceChromaQpOffsetsPresentFlag) << 7;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.weightedPredFlag) << 8;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.weightedBipredFlag) << 9;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.transquantBypassEnabledFlag) << 10;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.tilesEnabledFlag) << 11;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.entropyCodingSyncEnabledFlag) << 12;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.uniformSpacingFlag) << 13;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.loopFilterAcrossTilesEnabledFlag) << 14;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.ppsLoopFilterAcrossSlicesEnabledFlag) << 15;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.deblockingFilterOverrideEnabledFlag) << 16;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.ppsDeblockingFilterDisabledFlag) << 17;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.listsModificationPresentFlag) << 18;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.sliceSegmentHeaderExtensionPresentFlag) << 19;

    msg.chromaFormat = sps.chromaFormatIdc;
    msg.bitDepthLumaMinus8 = sps.bitDepthLumaMinus8;
    msg.bitDepthChromaMinus8 = sps.bitDepthChromaMinus8;
    msg.log2MaxPicOrderCntLsbMinus4 = sps.log2MaxPicOrderCntLsbMinus4;
    msg.spsMaxDecPicBufferingMinus1 = sps.spsMaxDecPicBufferingMinus1();
    msg.log2MinLumaCodingBlockSizeMinus3 = sps.log2MinLumaCodingBlockSizeMinus3;
    msg.log2DiffMaxMinLumaCodingBlockSize = sps.log2DiffMaxMinLumaCodingBlockSize;
    msg.log2MinTransformBlockSizeMinus2 = sps.log2MinTransformBlockSizeMinus2;
    msg.log2DiffMaxMinTransformBlockSize = sps.log2DiffMaxMinTransformBlockSize;
    msg.maxTransformHierarchyDepthInter = sps.maxTransformHierarchyDepthInter;
    msg.maxTransformHierarchyDepthIntra = sps.maxTransformHierarchyDepthIntra;
    if (sps.pcmEnabledFlag) {
        msg.pcmSampleBitDepthLumaMinus1 = sps.pcmSampleBitDepthLumaMinus1;
        msg.pcmSampleBitDepthChromaMinus1 = sps.pcmSampleBitDepthChromaMinus1;
        msg.log2MinPcmLumaCodingBlockSizeMinus3 = sps.log2MinPcmLumaCodingBlockSizeMinus3;
        msg.log2DiffMaxMinPcmLumaCodingBlockSize = sps.log2DiffMaxMinPcmLumaCodingBlockSize;
    }
    msg.numExtraSliceHeaderBits = pps.numExtraSliceHeaderBits;
    msg.numShortTermRefPicSets = sps.numShortTermRefPicSets;
    msg.numLongTermRefPicSps = sps.numLongTermRefPicsSps;
    msg.numRefIdxL0DefaultActiveMinus1 = pps.numRefIdxL0DefaultActiveMinus1;
    msg.numRefIdxL1DefaultActiveMinus1 = pps.numRefIdxL1DefaultActiveMinus1;
    msg.ppsCbQpOffset = pps.ppsCbQpOffset;
    msg.ppsCrQpOffset = pps.ppsCrQpOffset;
    msg.ppsBetaOffsetDiv2 = pps.ppsBetaOffsetDiv2;
    msg.ppsTcOffsetDiv2 = pps.ppsTcOffsetDiv2;
    msg.diffCuQpDeltaDepth = pps.diffCuQpDeltaDepth;
    msg.numTileColumnsMinus1 = pps.numTileColumnsMinus1;
    msg.numTileRowsMinus1 = pps.numTileRowsMinus1;
    msg.log2ParallelMergeLevelMinus2 = pps.log2ParallelMergeLevelMinus2;
    msg.stRpsBits = pic.numBitsForStRefPicSetInSlice;
    msg.initQpMinus26 = pps.initQpMinus26;
    msg.numDeltaPocsRefRpsIdx = pic.numDeltaPocsOfRefRpsIdx;
    msg.currIdx = pic.slotIndex;
    msg.currPoc = pic.picOrderCntVal;
    msg.highestTid = 0xffu;
    msg.isNonRef = pic.isReference ? 0u : 1u;

    if (is10Bit) {
        if (outputFormat == HevcOutputFormat::Nv12) {
            msg.luma10to8 = kDitheringRandom;
            msg.chroma10to8 = kDitheringRandom;
        } else {
            msg.p010Mode = 1u;
            msg.msbMode = 1u;
        }
    }

    for (uint32_t col = 0; col < kH265TileCols; col++)
        msg.columnWidthMinus1[col] = pps.columnWidthMinus1[col];
    for (uint32_t row = 0; row < kH265TileRows; row++)
        msg.rowHeightMinus1[row] = pps.rowHeightMinus1[row];

    for (uint32_t idx = 0; idx < kH265MaxRefPics; idx++)
        msg.refPicList[idx] = 0x7fu;

    uint8_t slotToRefPos[kMaxDpbSlots];
    memset(slotToRefPos, 0xff, sizeof(slotToRefPos));
    for (uint32_t idx = 0; idx < pic.referenceSlotCount; idx++) {
        const uint8_t slot = pic.refSlotIndex[idx];
        if (slot >= kMaxDpbSlots || slotToRefPos[slot] != 0xff) {
            msg = MessageHevc{};
            its = HevcIts{};
            return false;
        }
        slotToRefPos[slot] = static_cast<uint8_t>(idx);
        msg.refPicList[idx] = slot;
        msg.pocList[idx] = pic.refPicOrderCnt[idx];
    }

    auto mapRpsEntry = [&](uint8_t slot, uint8_t &outPos) -> bool {
        if (slot == 0xffu) {
            outPos = 0xffu;
            return true;
        }
        if (slot >= kMaxDpbSlots || slotToRefPos[slot] == 0xffu)
            return false;
        outPos = slotToRefPos[slot];
        return true;
    };

    for (uint32_t idx = 0; idx < kH265MaxRpsArray; idx++) {
        if (!mapRpsEntry(pic.refPicSetStCurrBefore[idx], msg.refPicSetStCurrBefore[idx]) ||
            !mapRpsEntry(pic.refPicSetStCurrAfter[idx], msg.refPicSetStCurrAfter[idx]) ||
            !mapRpsEntry(pic.refPicSetLtCurr[idx], msg.refPicSetLtCurr[idx])) {
            msg = MessageHevc{};
            its = HevcIts{};
            return false;
        }
    }

    deriveHevcScalingLists(sps, pps, its, msg.ucScalingListDCCoefSizeID2, msg.ucScalingListDCCoefSizeID3);
    dpbArraySizeOut = dpbArraySize;
    return true;
}

} // namespace phx_vcn
