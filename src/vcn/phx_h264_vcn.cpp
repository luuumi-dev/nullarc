//
//  phx_h264_vcn.cpp — H.264-to-VCN message translation, scaling list derivation, and linear NV12
//  surface layout.
//
#include "phx_h264_vcn.h"

#include <string.h>

namespace phx_vcn {

using namespace phx_vcn_msg;

namespace {

constexpr uint32_t kLinearPitchAlign = 256;

// ISO/IEC 14496-10 Table 8-13 / Mesa vl_zscan_normal_16: zigzag index -> 4x4 raster index.
const uint8_t kZigzagToRaster4x4[16] = {
    0,  1,  4,  8,
    5,  2,  3,  6,
    9, 12, 13, 10,
    7, 11, 14, 15,
};

// ISO/IEC 14496-10 Table 8-14 / Mesa vl_zscan_normal: zigzag index -> 8x8 raster index.
const uint8_t kZigzagToRaster8x8[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63,
};

bool isPowerOfTwo(uint32_t value) {
    return value != 0 && (value & (value - 1)) == 0;
}

bool alignUp32(uint32_t value, uint32_t alignment, uint32_t &out) {
    if (!isPowerOfTwo(alignment))
        return false;
    const uint64_t aligned = (static_cast<uint64_t>(value) + alignment - 1) & ~static_cast<uint64_t>(alignment - 1);
    if (aligned > 0xffffffffu)
        return false;
    out = static_cast<uint32_t>(aligned);
    return true;
}

} // namespace

bool computeH264CropRect(const H264Sps &sps, CropRect &out) {
    out = CropRect{};
    if (!sps.valid || sps.chromaFormatIdc != 1 || sps.separateColourPlaneFlag)
        return false;
    const uint64_t codedW = sps.codedWidth();
    const uint64_t codedH = sps.codedHeight();
    if (codedW == 0 || codedH == 0)
        return false;
    const uint64_t cropUnitX = 2;
    const uint64_t cropUnitY = sps.frameMbsOnlyFlag ? 2 : 4;
    const uint64_t left = static_cast<uint64_t>(sps.frameCropLeftOffset) * cropUnitX;
    const uint64_t right = static_cast<uint64_t>(sps.frameCropRightOffset) * cropUnitX;
    const uint64_t top = static_cast<uint64_t>(sps.frameCropTopOffset) * cropUnitY;
    const uint64_t bottom = static_cast<uint64_t>(sps.frameCropBottomOffset) * cropUnitY;
    if (left + right >= codedW || top + bottom >= codedH)
        return false;
    out.left = static_cast<uint32_t>(left);
    out.top = static_cast<uint32_t>(top);
    out.width = static_cast<uint32_t>(codedW - left - right);
    out.height = static_cast<uint32_t>(codedH - top - bottom);
    return true;
}

uint64_t linearNv12SurfaceBytes(uint32_t width, uint32_t height, uint32_t dpbAlignment) {
    if (width == 0 || height == 0 || dpbAlignment < 2 || !isPowerOfTwo(dpbAlignment))
        return 0;
    uint32_t pitch = 0;
    uint32_t alignedH = 0;
    if (!alignUp32(width, kLinearPitchAlign, pitch) || !alignUp32(height, dpbAlignment, alignedH))
        return 0;
    const uint64_t lumaBytes = static_cast<uint64_t>(pitch) * alignedH;
    const uint64_t chromaBytes = static_cast<uint64_t>(pitch) * (alignedH / 2);
    if (lumaBytes > 0xffffffffu || chromaBytes > 0xffffffffu)
        return 0;
    const uint64_t total = lumaBytes + chromaBytes;
    return (total + kLinearPitchAlign - 1) & ~static_cast<uint64_t>(kLinearPitchAlign - 1);
}

Surface makeLinearNv12Surface(uint64_t baseVa, uint32_t width, uint32_t height, uint32_t dpbAlignment) {
    Surface surf{};
    if (baseVa == 0 || (baseVa & (kLinearPitchAlign - 1)) != 0)
        return surf;
    if (width == 0 || height == 0 || dpbAlignment < 2 || !isPowerOfTwo(dpbAlignment))
        return surf;
    uint32_t pitch = 0;
    uint32_t alignedH = 0;
    if (!alignUp32(width, kLinearPitchAlign, pitch) || !alignUp32(height, dpbAlignment, alignedH))
        return surf;
    const uint64_t lumaBytes = static_cast<uint64_t>(pitch) * alignedH;
    const uint64_t chromaBytes = static_cast<uint64_t>(pitch) * (alignedH / 2);
    if (lumaBytes > 0xffffffffu || chromaBytes > 0xffffffffu)
        return surf;
    if (baseVa > UINT64_MAX - (lumaBytes + chromaBytes))
        return surf;
    surf.lumaVa = baseVa;
    surf.chromaVa = baseVa + lumaBytes;
    surf.lumaPitch = pitch;
    surf.chromaPitch = pitch;
    surf.alignedHeight = alignedH;
    surf.chromaAlignedHeight = alignedH / 2;
    surf.sliceSize = static_cast<uint32_t>(lumaBytes);
    surf.totalSize = static_cast<uint32_t>(lumaBytes);
    surf.chromaTotalSize = static_cast<uint32_t>(chromaBytes);
    surf.swizzleMode = 0;
    surf.tileSwizzle = 0;
    surf.chromaTileSwizzle = 0;
    return surf;
}

void deriveH264ScalingLists(const H264Sps &sps, const H264Pps &pps,
                            uint8_t out4x4[6][16], uint8_t out8x8[2][64]) {
    uint8_t zz4[6][16];
    uint8_t zz8[2][64];
    memset(zz4, 16, sizeof(zz4));
    memset(zz8, 16, sizeof(zz8));

    if (pps.picScalingMatrixPresentFlag) {
        memcpy(zz4, pps.scalingList4x4, sizeof(zz4));
        if (pps.transform8x8ModeFlag) {
            memcpy(zz8[0], pps.scalingList8x8[0], 64);
            memcpy(zz8[1], pps.scalingList8x8[1], 64);
        } else if (sps.seqScalingMatrixPresentFlag) {
            memcpy(zz8[0], sps.scalingList8x8[0], 64);
            memcpy(zz8[1], sps.scalingList8x8[1], 64);
        }
    } else if (sps.seqScalingMatrixPresentFlag) {
        memcpy(zz4, sps.scalingList4x4, sizeof(zz4));
        memcpy(zz8[0], sps.scalingList8x8[0], 64);
        memcpy(zz8[1], sps.scalingList8x8[1], 64);
    }

    for (uint32_t list = 0; list < 6; list++) {
        for (uint32_t idx = 0; idx < 16; idx++)
            out4x4[list][kZigzagToRaster4x4[idx]] = zz4[list][idx];
    }
    for (uint32_t list = 0; list < 2; list++) {
        for (uint32_t idx = 0; idx < 64; idx++)
            out8x8[list][kZigzagToRaster8x8[idx]] = zz8[list][idx];
    }
}

bool buildAvcMessage(const H264Picture &pic, MessageAvc &msg, AvcIts &its, uint32_t &dpbArraySizeOut) {
    msg = MessageAvc{};
    its = AvcIts{};
    dpbArraySizeOut = 0;

    if (!pic.sps || !pic.pps || !pic.sps->valid || !pic.pps->valid)
        return false;
    const H264Sps &sps = *pic.sps;
    const H264Pps &pps = *pic.pps;
    if (pic.slotIndex >= kH264MaxRefPics || pic.referenceSlotCount > kH264MaxRefPics ||
        sps.maxNumRefFrames > kH264MaxRefPics || pic.referenceSlotCount > sps.maxNumRefFrames)
        return false;

    uint32_t profile = 0;
    switch (sps.profileIdc) {
    case 66:  profile = kAvcProfileBaseline; break;
    case 77:  profile = kAvcProfileMain; break;
    case 100: profile = kAvcProfileHigh; break;
    default:  return false;
    }

    msg.profile = profile;
    msg.level = sps.levelIdc;

    msg.spsInfoFlags = 0;
    msg.spsInfoFlags |= static_cast<uint32_t>(sps.direct8x8InferenceFlag) << kAvcSpsDirect8x8InferenceShift;
    msg.spsInfoFlags |= static_cast<uint32_t>(sps.mbAdaptiveFrameFieldFlag) << kAvcSpsMbAdaptiveFrameFieldShift;
    msg.spsInfoFlags |= static_cast<uint32_t>(sps.frameMbsOnlyFlag) << kAvcSpsFrameMbsOnlyShift;
    msg.spsInfoFlags |= static_cast<uint32_t>(sps.deltaPicOrderAlwaysZeroFlag) << kAvcSpsDeltaPicOrderAlwaysZeroShift;
    msg.spsInfoFlags |= static_cast<uint32_t>(sps.gapsInFrameNumValueAllowedFlag) << kAvcSpsGapsInFrameNumShift;

    msg.ppsInfoFlags = 0;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.transform8x8ModeFlag) << 0;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.redundantPicCntPresentFlag) << 1;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.constrainedIntraPredFlag) << 2;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.deblockingFilterControlPresentFlag) << 3;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.weightedBipredIdc & 0x3u) << 4;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.weightedPredFlag) << 6;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.bottomFieldPicOrderInFramePresentFlag) << 7;
    msg.ppsInfoFlags |= static_cast<uint32_t>(pps.entropyCodingModeFlag) << 8;

    msg.chromaFormat = sps.chromaFormatIdc;
    msg.bitDepthLumaMinus8 = sps.bitDepthLumaMinus8;
    msg.bitDepthChromaMinus8 = sps.bitDepthChromaMinus8;
    msg.log2MaxFrameNumMinus4 = sps.log2MaxFrameNumMinus4;
    msg.picOrderCntType = sps.picOrderCntType;
    msg.log2MaxPicOrderCntLsbMinus4 = sps.log2MaxPicOrderCntLsbMinus4;
    msg.numRefFrames = sps.maxNumRefFrames;
    msg.picInitQpMinus26 = pps.picInitQpMinus26;
    msg.picInitQsMinus26 = pps.picInitQsMinus26;
    msg.chromaQpIndexOffset = pps.chromaQpIndexOffset;
    msg.secondChromaQpIndexOffset = pps.secondChromaQpIndexOffset;
    msg.numSliceGroupsMinus1 = pps.numSliceGroupsMinus1;
    msg.sliceGroupMapType = 0;
    msg.numRefIdxL0ActiveMinus1 = pps.numRefIdxL0DefaultActiveMinus1;
    msg.numRefIdxL1ActiveMinus1 = pps.numRefIdxL1DefaultActiveMinus1;
    msg.sliceGroupChangeRateMinus1 = 0;

    msg.frameNum = pic.frameNum;
    msg.currFieldOrderCntList[0] = pic.picOrderCnt[0];
    msg.currFieldOrderCntList[1] = pic.picOrderCnt[1];
    msg.decodedPicIdx = pic.slotIndex;
    msg.currPicRefFrameNum = pic.referenceSlotCount;
    msg.nonExistingFrameFlags = 0;
    msg.usedForReferenceFlags = 0;

    memset(msg.refFrameList, 0xff, sizeof(msg.refFrameList));
    bool seenSlot[kH264MaxRefPics] = {};
    for (uint32_t idx = 0; idx < pic.referenceSlotCount; idx++) {
        const uint8_t slot = pic.refSlotIndex[idx];
        if (slot >= kH264MaxRefPics || seenSlot[slot]) {
            msg = MessageAvc{};
            its = AvcIts{};
            return false;
        }
        seenSlot[slot] = true;
        msg.frameNumList[idx] = pic.refFrameNum[idx];
        msg.fieldOrderCntList[idx][0] = pic.refPicOrderCnt[idx][0];
        msg.fieldOrderCntList[idx][1] = pic.refPicOrderCnt[idx][1];
        msg.refFrameList[idx] = slot;
        if (pic.refUsedForLongTerm[idx])
            msg.refFrameList[idx] |= 0x80u;
        if (pic.refTopField[idx])
            msg.usedForReferenceFlags |= (1u << (2u * idx));
        if (pic.refBottomField[idx])
            msg.usedForReferenceFlags |= (1u << (2u * idx + 1u));
        if (!pic.refTopField[idx] && !pic.refBottomField[idx])
            msg.usedForReferenceFlags |= (3u << (2u * idx));
    }

    deriveH264ScalingLists(sps, pps, its.scalingList4x4, its.scalingList8x8);
    dpbArraySizeOut = sps.maxNumRefFrames;
    return true;
}

} // namespace phx_vcn
