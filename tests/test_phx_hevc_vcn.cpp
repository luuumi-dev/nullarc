//
//  test_phx_hevc_vcn.cpp — unit tests for HEVC->VCN message mapping, P010/NV12 surface layout,
//  conformance crop rect, scaling list derivation, and Mesa calc_ctx_size_hevc 8/10-bit parity.
//
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "vcn/phx_hevc_vcn.h"

using namespace phx_vcn;
using namespace phx_vcn_msg;

namespace {

HevcSps makeSps(bool tenBit = false) {
    HevcSps s{};
    s.valid = true;
    s.chromaFormatIdc = 1;
    s.picWidthInLumaSamples = 3840;
    s.picHeightInLumaSamples = 2176;
    s.conformanceWindowFlag = true;
    s.confWinBottomOffset = 8;   // 2176 - 16 = 2160
    s.bitDepthLumaMinus8 = tenBit ? 2 : 0;
    s.bitDepthChromaMinus8 = tenBit ? 2 : 0;
    s.log2MaxPicOrderCntLsbMinus4 = 4;
    s.maxDecPicBufferingMinus1[0] = 5;
    s.maxNumReorderPics[0] = 2;
    s.log2MinLumaCodingBlockSizeMinus3 = 0;
    s.log2DiffMaxMinLumaCodingBlockSize = 3;
    s.log2MinTransformBlockSizeMinus2 = 0;
    s.log2DiffMaxMinTransformBlockSize = 3;
    s.maxTransformHierarchyDepthInter = 2;
    s.maxTransformHierarchyDepthIntra = 2;
    s.ampEnabledFlag = true;
    s.sampleAdaptiveOffsetEnabledFlag = true;
    s.longTermRefPicsPresentFlag = true;
    s.spsTemporalMvpEnabledFlag = true;
    s.strongIntraSmoothingEnabledFlag = true;
    s.numShortTermRefPicSets = 4;
    s.numLongTermRefPicsSps = 1;
    return s;
}

HevcPps makePps() {
    HevcPps p{};
    p.valid = true;
    p.dependentSliceSegmentsEnabledFlag = true;
    p.signDataHidingEnabledFlag = true;
    p.numRefIdxL0DefaultActiveMinus1 = 3;
    p.numRefIdxL1DefaultActiveMinus1 = 1;
    p.initQpMinus26 = -3;
    p.transformSkipEnabledFlag = true;
    p.cuQpDeltaEnabledFlag = true;
    p.diffCuQpDeltaDepth = 1;
    p.ppsCbQpOffset = -2;
    p.ppsCrQpOffset = 3;
    p.tilesEnabledFlag = true;
    p.numTileColumnsMinus1 = 2;
    p.numTileRowsMinus1 = 1;
    p.uniformSpacingFlag = false;
    p.columnWidthMinus1[0] = 19;
    p.columnWidthMinus1[1] = 20;
    p.rowHeightMinus1[0] = 16;
    p.loopFilterAcrossTilesEnabledFlag = true;
    p.ppsLoopFilterAcrossSlicesEnabledFlag = true;
    p.deblockingFilterControlPresentFlag = true;
    p.ppsBetaOffsetDiv2 = -1;
    p.ppsTcOffsetDiv2 = 2;
    p.log2ParallelMergeLevelMinus2 = 1;
    return p;
}

void testCropAndSurfaces() {
    HevcSps s8 = makeSps(false);
    HevcSps s10 = makeSps(true);

    CropRect rect{};
    assert(computeHevcCropRect(s8, rect));
    assert(rect.left == 0 && rect.top == 0 && rect.width == 3840 && rect.height == 2160);
    assert(hevcDpbAlignment(s8) == 32);
    assert(hevcDpbAlignment(s10) == 64);

    // Invalid out-of-bounds conformance crop is refused.
    HevcSps bad = s8;
    bad.confWinLeftOffset = 1920;
    assert(!computeHevcCropRect(bad, rect));
    assert(rect.width == 0 && rect.height == 0);

    // Linear P010: 3840 * 2 = 7680 (already 256-aligned), alignedH = align(2176, 64) = 2176.
    const uint64_t bytes = linearP010SurfaceBytes(3840, 2176, 64);
    assert(bytes == 7680ull * 2176ull + 7680ull * 1088ull);
    const Surface surf = makeLinearP010Surface(0x80000000ull, 3840, 2176, 64);
    assert(surf.lumaVa == 0x80000000ull);
    assert(surf.lumaPitch == 7680 && surf.chromaPitch == 7680);
    assert(surf.alignedHeight == 2176 && surf.chromaAlignedHeight == 1088);
    assert(surf.chromaVa == surf.lumaVa + 7680ull * 2176ull);
    assert(surf.size() == bytes);

    // Unaligned VA is refused.
    assert(makeLinearP010Surface(0x80000010ull, 3840, 2176, 64).lumaVa == 0);
}

void testHwContextSize10BitParity() {
    // Matches Mesa ac_vcn_dec.c calc_ctx_size_hevc() for 1920x1080, max_num_ref=6, 10-bit.
    SessionParams p10{};
    p10.codec = Codec::Hevc;
    p10.maxWidth = 1920;
    p10.maxHeight = 1080;
    p10.maxNumRef = 6;
    p10.maxBitDepth = 10;
    // width=1920 -> 30 CTBs, height=1088 -> 17 CTBs, ctxRow = align(30*16*16, 256) = 7680,
    // cm = 6 * 7680 * 17 = 783360, dbLeftCtx = 256 * 96 = 24576,
    // maxMbAddr = ceil(1088*8/2048) = 5, dbLeftPxl = 2 * (5 * 4096 + 1024) = 43008.
    assert(hwContextSize(p10) == 783360u + 24576u + 43008u);

    // 8-bit HEVC remains unchanged.
    SessionParams p8 = p10;
    p8.maxBitDepth = 8;
    assert(hwContextSize(p8) == ((1920u + 255u) / 16u) * ((1088u + 255u) / 16u) * 16u * 6u + 52u * 1024u);
}

void testBuildHevcMessageAndRpsMapping() {
    HevcSps sps = makeSps(true);
    sps.scalingListEnabledFlag = true;
    sps.spsScalingListDataPresentFlag = true;
    sps.scalingListData.present = true;
    memset(sps.scalingListData.scalingList4x4, 21, sizeof(sps.scalingListData.scalingList4x4));
    memset(sps.scalingListData.scalingList8x8, 22, sizeof(sps.scalingListData.scalingList8x8));
    memset(sps.scalingListData.scalingList16x16, 23, sizeof(sps.scalingListData.scalingList16x16));
    memset(sps.scalingListData.scalingList32x32, 24, sizeof(sps.scalingListData.scalingList32x32));
    for (int i = 0; i < 6; i++)
        sps.scalingListData.dcCoef16x16[i] = static_cast<uint8_t>(30 + i);
    sps.scalingListData.dcCoef32x32[0] = 40;
    sps.scalingListData.dcCoef32x32[1] = 41;
    HevcPps pps = makePps();

    HevcPicture pic{};
    pic.sps = &sps;
    pic.pps = &pps;
    pic.isReference = false;
    pic.picOrderCntVal = 5;
    pic.slotIndex = 4;
    pic.numBitsForStRefPicSetInSlice = 13;
    pic.numDeltaPocsOfRefRpsIdx = 2;
    pic.referenceSlotCount = 3;
    // Active DPB slots are {7, 2, 11}; RPS references them by DPB slot index.
    pic.refSlotIndex[0] = 7;  pic.refPicOrderCnt[0] = 0;  pic.refIsLongTerm[0] = true;
    pic.refSlotIndex[1] = 2;  pic.refPicOrderCnt[1] = 4;  pic.refIsLongTerm[1] = false;
    pic.refSlotIndex[2] = 11; pic.refPicOrderCnt[2] = 6;  pic.refIsLongTerm[2] = false;
    memset(pic.refPicSetStCurrBefore, 0xff, sizeof(pic.refPicSetStCurrBefore));
    memset(pic.refPicSetStCurrAfter, 0xff, sizeof(pic.refPicSetStCurrAfter));
    memset(pic.refPicSetLtCurr, 0xff, sizeof(pic.refPicSetLtCurr));
    pic.refPicSetStCurrBefore[0] = 2;    // -> refPicList index 1
    pic.refPicSetStCurrAfter[0] = 11;    // -> refPicList index 2
    pic.refPicSetLtCurr[0] = 7;          // -> refPicList index 0

    MessageHevc msg{};
    HevcIts its{};
    uint32_t dpbSize = 0;
    assert(buildHevcMessage(pic, msg, its, dpbSize, HevcOutputFormat::P010));
    assert(dpbSize == 6);
    assert(msg.currIdx == 4 && msg.currPoc == 5);
    assert(msg.highestTid == 0xff && msg.isNonRef == 1);
    assert(msg.p010Mode == 1 && msg.msbMode == 1 && msg.luma10to8 == 0 && msg.chroma10to8 == 0);
    assert(msg.stRpsBits == 13 && msg.numDeltaPocsRefRpsIdx == 2);
    assert((msg.spsInfoFlags & (1u << 0)) != 0);    // scaling_list_enabled_flag
    assert((msg.spsInfoFlags & (1u << 11)) != 0);   // !!st_rps_bits
    assert((msg.ppsInfoFlags & (1u << 11)) != 0);   // tiles_enabled_flag
    assert(msg.columnWidthMinus1[0] == 19 && msg.columnWidthMinus1[1] == 20);
    assert(msg.rowHeightMinus1[0] == 16);

    assert(msg.refPicList[0] == 7 && msg.pocList[0] == 0);
    assert(msg.refPicList[1] == 2 && msg.pocList[1] == 4);
    assert(msg.refPicList[2] == 11 && msg.pocList[2] == 6);
    for (uint32_t i = 3; i < kH265MaxRefPics; i++)
        assert(msg.refPicList[i] == 0x7fu);
    assert(msg.refPicSetStCurrBefore[0] == 1 && msg.refPicSetStCurrBefore[1] == 0xff);
    assert(msg.refPicSetStCurrAfter[0] == 2 && msg.refPicSetStCurrAfter[1] == 0xff);
    assert(msg.refPicSetLtCurr[0] == 0 && msg.refPicSetLtCurr[1] == 0xff);

    assert(its.scalingList4x4[0][0] == 21 && its.scalingList8x8[0][0] == 22);
    assert(its.scalingList16x16[0][0] == 23 && its.scalingList32x32[0][0] == 24);
    assert(msg.ucScalingListDCCoefSizeID2[5] == 35);
    assert(msg.ucScalingListDCCoefSizeID3[0] == 40 && msg.ucScalingListDCCoefSizeID3[1] == 41);

    // 10-bit to NV12 uses RDECODE_DITHERING_RANDOM (5).
    assert(buildHevcMessage(pic, msg, its, dpbSize, HevcOutputFormat::Nv12));
    assert(msg.p010Mode == 0 && msg.msbMode == 0);
    assert(msg.luma10to8 == 5 && msg.chroma10to8 == 5);

    // Refusal: 8-bit stream cannot request P010 output.
    HevcSps s8 = makeSps(false);
    pic.sps = &s8;
    assert(!buildHevcMessage(pic, msg, its, dpbSize, HevcOutputFormat::P010));
    assert(buildHevcMessage(pic, msg, its, dpbSize, HevcOutputFormat::Nv12));
    assert(msg.p010Mode == 0 && msg.luma10to8 == 0);

    // Refusal: RPS pointing at an undeclared slot fails closed.
    pic.refPicSetStCurrBefore[0] = 9;
    assert(!buildHevcMessage(pic, msg, its, dpbSize, HevcOutputFormat::Nv12));
}

} // namespace

int main() {
    testCropAndSurfaces();
    testHwContextSize10BitParity();
    testBuildHevcMessageAndRpsMapping();
    printf("test_phx_hevc_vcn: all checks passed\n");
    return 0;
}
