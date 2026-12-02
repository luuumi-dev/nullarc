//
//  test_phx_h264_vcn.cpp — unit tests for H.264->VCN message mapping, scaling list derivation
//  (zigzag -> raster), crop rectangle derivation, and linear NV12 surface layout.
//
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "vcn/phx_h264_vcn.h"

using namespace phx_vcn;
using namespace phx_vcn_msg;

static H264Sps makeSps() {
    H264Sps sps{};
    sps.valid = true;
    sps.profileIdc = 100;
    sps.levelIdc = 41;
    sps.chromaFormatIdc = 1;
    sps.frameMbsOnlyFlag = true;
    sps.direct8x8InferenceFlag = true;
    sps.log2MaxFrameNumMinus4 = 2;
    sps.picOrderCntType = 0;
    sps.log2MaxPicOrderCntLsbMinus4 = 4;
    sps.maxNumRefFrames = 4;
    sps.picWidthInMbsMinus1 = 119;     // 1920
    sps.picHeightInMapUnitsMinus1 = 67; // 1088
    sps.frameCropBottomOffset = 4;      // 1088 - 8 = 1080
    return sps;
}

static H264Pps makePps() {
    H264Pps pps{};
    pps.valid = true;
    pps.transform8x8ModeFlag = true;
    pps.deblockingFilterControlPresentFlag = true;
    pps.entropyCodingModeFlag = true;
    pps.bottomFieldPicOrderInFramePresentFlag = true;
    pps.numRefIdxL0DefaultActiveMinus1 = 3;
    pps.numRefIdxL1DefaultActiveMinus1 = 1;
    pps.picInitQpMinus26 = -4;
    pps.chromaQpIndexOffset = -2;
    pps.secondChromaQpIndexOffset = 1;
    return pps;
}

static void testCropRect() {
    H264Sps sps = makeSps();
    CropRect rect{};
    assert(computeH264CropRect(sps, rect));
    assert(rect.left == 0 && rect.top == 0 && rect.width == 1920 && rect.height == 1080);

    sps.frameCropLeftOffset = 3;
    sps.frameCropRightOffset = 5;
    sps.frameCropTopOffset = 2;
    sps.frameCropBottomOffset = 4;
    assert(computeH264CropRect(sps, rect));
    assert(rect.left == 6 && rect.top == 4 && rect.width == 1920 - 16 && rect.height == 1088 - 12);

    // Out-of-bounds crop is refused and clears output.
    sps.frameCropLeftOffset = 960;
    assert(!computeH264CropRect(sps, rect));
    assert(rect.width == 0 && rect.height == 0);

    // Invalid SPS or non-4:2:0 is refused.
    H264Sps bad = makeSps();
    bad.valid = false;
    assert(!computeH264CropRect(bad, rect));
    bad = makeSps();
    bad.chromaFormatIdc = 2;
    assert(!computeH264CropRect(bad, rect));
}

static void testLinearNv12Surface() {
    // 1920x1088 -> pitch align256(1920) = 2048, height align32(1088) = 1088, chromaH = 544.
    const uint64_t bytes = linearNv12SurfaceBytes(1920, 1088, 32);
    const uint32_t expectedLuma = 2048u * 1088u;
    const uint32_t expectedChroma = 2048u * 544u;
    assert(bytes == expectedLuma + expectedChroma);

    const uint64_t baseVa = 0x8001234500ull;
    const Surface surf = makeLinearNv12Surface(baseVa, 1920, 1088, 32);
    assert(surf.lumaVa == baseVa);
    assert(surf.chromaVa == baseVa + expectedLuma);
    assert(surf.lumaPitch == 2048 && surf.chromaPitch == 2048);
    assert(surf.alignedHeight == 1088 && surf.chromaAlignedHeight == 544);
    assert(surf.sliceSize == expectedLuma && surf.totalSize == expectedLuma);
    assert(surf.chromaTotalSize == expectedChroma);
    assert(surf.swizzleMode == 0 && surf.tileSwizzle == 0 && surf.chromaTileSwizzle == 0);
    assert(surf.size() == bytes);

    // 1280x720 -> pitch 1280, alignedHeight 736 (multiple of 32), chromaH 368.
    const Surface hd = makeLinearNv12Surface(0x8002000000ull, 1280, 720, 32);
    assert(hd.lumaPitch == 1280 && hd.alignedHeight == 736 && hd.chromaAlignedHeight == 368);
    assert(hd.chromaVa == 0x8002000000ull + 1280u * 736u);

    // Refusals: unaligned VA, zero VA, zero geometry, non-power-of-two alignment, overflow.
    assert(makeLinearNv12Surface(0, 1920, 1080).lumaVa == 0);
    assert(makeLinearNv12Surface(0x8000000080ull, 1920, 1080).lumaVa == 0);
    assert(makeLinearNv12Surface(0x8000000100ull, 0, 1080).lumaVa == 0);
    assert(makeLinearNv12Surface(0x8000000100ull, 1920, 1080, 24).lumaVa == 0);
    assert(linearNv12SurfaceBytes(100000, 100000, 32) == 0);
}

static void testScalingListDerivation() {
    // 1. Neither SPS nor PPS carries scaling matrices -> flat 16 everywhere.
    H264Sps sps = makeSps();
    H264Pps pps = makePps();
    uint8_t out4[6][16] = {};
    uint8_t out8[2][64] = {};
    deriveH264ScalingLists(sps, pps, out4, out8);
    for (uint32_t list = 0; list < 6; list++)
        for (uint32_t idx = 0; idx < 16; idx++)
            assert(out4[list][idx] == 16);
    for (uint32_t list = 0; list < 2; list++)
        for (uint32_t idx = 0; idx < 64; idx++)
            assert(out8[list][idx] == 16);

    // 2. Zigzag Default_4x4_Intra / Default_8x8_Intra recover exact ISO raster matrices.
    const uint8_t zz4Intra[16] = {6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42};
    const uint8_t raster4Intra[16] = {
        6, 13, 20, 28,
        13, 20, 28, 32,
        20, 28, 32, 37,
        28, 32, 37, 42,
    };
    const uint8_t zz8Intra[64] = {
        6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23,
        23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
        27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31,
        31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42,
    };
    const uint8_t raster8Intra[64] = {
        6, 10, 13, 16, 18, 23, 25, 27,
        10, 11, 16, 18, 23, 25, 27, 29,
        13, 16, 18, 23, 25, 27, 29, 31,
        16, 18, 23, 25, 27, 29, 31, 33,
        18, 23, 25, 27, 29, 31, 33, 36,
        23, 25, 27, 29, 31, 33, 36, 38,
        25, 27, 29, 31, 33, 36, 38, 40,
        27, 29, 31, 33, 36, 38, 40, 42,
    };
    sps.seqScalingMatrixPresentFlag = true;
    memcpy(sps.scalingList4x4[0], zz4Intra, 16);
    for (uint8_t j = 0; j < 16; j++)
        sps.scalingList4x4[3][j] = static_cast<uint8_t>(10 + j);
    memcpy(sps.scalingList8x8[0], zz8Intra, 64);
    for (uint8_t j = 0; j < 64; j++)
        sps.scalingList8x8[1][j] = static_cast<uint8_t>(20 + j);

    deriveH264ScalingLists(sps, pps, out4, out8);
    assert(memcmp(out4[0], raster4Intra, 16) == 0);
    assert(memcmp(out8[0], raster8Intra, 64) == 0);
    assert(out4[3][0] == 10 && out4[3][1] == 11 && out4[3][4] == 12 &&
           out4[3][8] == 13 && out4[3][5] == 14 && out4[3][2] == 15);
    assert(out8[1][0] == 20 && out8[1][1] == 21 && out8[1][8] == 22 &&
           out8[1][16] == 23 && out8[1][9] == 24 && out8[1][2] == 25);

    // 3. PPS overrides 4x4 with transform8x8ModeFlag=0: must keep SPS's 8x8 lists.
    pps.picScalingMatrixPresentFlag = true;
    pps.transform8x8ModeFlag = false;
    memset(pps.scalingList4x4, 44, sizeof(pps.scalingList4x4));
    memset(pps.scalingList8x8, 99, sizeof(pps.scalingList8x8));
    deriveH264ScalingLists(sps, pps, out4, out8);
    assert(out4[0][0] == 44 && out4[5][15] == 44);
    assert(memcmp(out8[0], raster8Intra, 64) == 0);
    assert(out8[1][8] == 22);
}

static void testBuildAvcMessage() {
    const H264Sps sps = makeSps();
    const H264Pps pps = makePps();
    H264Picture pic{};
    pic.sps = &sps;
    pic.pps = &pps;
    pic.slotIndex = 5;
    pic.frameNum = 13;
    pic.picOrderCnt[0] = 26;
    pic.picOrderCnt[1] = 26;
    pic.referenceSlotCount = 2;
    pic.refSlotIndex[0] = 2;
    pic.refFrameNum[0] = 11;
    pic.refPicOrderCnt[0][0] = 22;
    pic.refPicOrderCnt[0][1] = 22;
    pic.refTopField[0] = true;
    pic.refBottomField[0] = true;
    pic.refUsedForLongTerm[0] = false;

    pic.refSlotIndex[1] = 9;
    pic.refFrameNum[1] = 12;
    pic.refPicOrderCnt[1][0] = 24;
    pic.refPicOrderCnt[1][1] = 24;
    pic.refTopField[1] = false;
    pic.refBottomField[1] = false;
    pic.refUsedForLongTerm[1] = true;

    MessageAvc msg{};
    AvcIts its{};
    uint32_t dpbArraySize = 99;
    assert(buildAvcMessage(pic, msg, its, dpbArraySize));
    assert(dpbArraySize == 4);
    assert(msg.profile == kAvcProfileHigh && msg.level == 41);
    assert(msg.spsInfoFlags == ((1u << kAvcSpsDirect8x8InferenceShift) | (1u << kAvcSpsFrameMbsOnlyShift)));
    assert(msg.ppsInfoFlags == ((1u << 0) | (1u << 3) | (1u << 7) | (1u << 8)));
    assert(msg.chromaFormat == 1 && msg.bitDepthLumaMinus8 == 0 && msg.bitDepthChromaMinus8 == 0);
    assert(msg.log2MaxFrameNumMinus4 == 2 && msg.picOrderCntType == 0 && msg.log2MaxPicOrderCntLsbMinus4 == 4);
    assert(msg.numRefFrames == 4 && msg.picInitQpMinus26 == -4);
    assert(msg.chromaQpIndexOffset == -2 && msg.secondChromaQpIndexOffset == 1);
    assert(msg.numRefIdxL0ActiveMinus1 == 3 && msg.numRefIdxL1ActiveMinus1 == 1);
    assert(msg.frameNum == 13 && msg.currFieldOrderCntList[0] == 26 && msg.currFieldOrderCntList[1] == 26);
    assert(msg.decodedPicIdx == 5 && msg.currPicRefFrameNum == 2);
    assert(msg.refFrameList[0] == 2 && msg.refFrameList[1] == (9u | 0x80u));
    for (uint32_t i = 2; i < 16; i++)
        assert(msg.refFrameList[i] == 0xffu);
    assert(msg.frameNumList[0] == 11 && msg.frameNumList[1] == 12);
    assert(msg.fieldOrderCntList[0][0] == 22 && msg.fieldOrderCntList[1][1] == 24);
    assert(msg.usedForReferenceFlags == (3u | (3u << 2)));
    for (auto &row : msg.scalingList4x4)
        for (uint8_t v : row)
            assert(v == 0);
    assert(its.scalingList4x4[0][0] == 16 && its.scalingList8x8[1][63] == 16);

    H264Sps spsBase = sps;
    spsBase.profileIdc = 66;
    pic.sps = &spsBase;
    assert(buildAvcMessage(pic, msg, its, dpbArraySize) && msg.profile == kAvcProfileBaseline);
    spsBase.profileIdc = 77;
    assert(buildAvcMessage(pic, msg, its, dpbArraySize) && msg.profile == kAvcProfileMain);
    spsBase.profileIdc = 110;
    assert(!buildAvcMessage(pic, msg, its, dpbArraySize));
    assert(msg.profile == 0 && dpbArraySize == 0);

    pic.sps = &sps;
    pic.refSlotIndex[1] = 2;
    assert(!buildAvcMessage(pic, msg, its, dpbArraySize));
}

int main() {
    testCropRect();
    testLinearNv12Surface();
    testScalingListDerivation();
    testBuildAvcMessage();
    printf("test_phx_h264_vcn: ok\n");
    return 0;
}
