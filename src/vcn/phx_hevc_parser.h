//
//  phx_hevc_parser.h — H.265 / HEVC (ITU-T H.265 / ISO/IEC 23008-2) parameter sets, slice
//  segment headers, POC derivation, short-term / long-term RPS evaluation, and DPB slot tracking
//  producing the picture state required by VCN 4.0.x decode sessions.
//
//  Modeled alongside Vulkan Video / Mesa radv_video.c get_h265_param() and ac_vcn_dec.c
//  build_hevc_msg(). Pure CPU; only headers are parsed and no device or kext is touched.
//
//  Deliberately unsupported and refused cleanly (sticky failure until reset()):
//  - multi-layer bitstreams (nuh_layer_id != 0) or invalid nuh_temporal_id_plus1 == 0
//  - non-4:2:0 chroma, separate_colour_plane_flag, or bit depth outside {8, 10}
//  - tile grids exceeding VCN MessageHevc limits (19 columns, 21 rows)
//  - dependent slice segments without a preceding independent slice segment of the same picture
//
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../amd/phx_vcn_msg.h"

namespace phx_vcn {

struct HevcShortTermRps {
    static constexpr uint32_t kMaxDeltaPocs = 16;

    uint8_t numNegativePics = 0;
    uint8_t numPositivePics = 0;
    int32_t deltaPocS0[kMaxDeltaPocs] = {};
    int32_t deltaPocS1[kMaxDeltaPocs] = {};
    bool usedByCurrPicS0[kMaxDeltaPocs] = {};
    bool usedByCurrPicS1[kMaxDeltaPocs] = {};

    uint32_t numDeltaPocs() const {
        return static_cast<uint32_t>(numNegativePics) + static_cast<uint32_t>(numPositivePics);
    }
};

struct HevcScalingListData {
    bool present = false;
    uint8_t scalingList4x4[6][16] = {};
    uint8_t scalingList8x8[6][64] = {};
    uint8_t scalingList16x16[6][64] = {};
    uint8_t scalingList32x32[2][64] = {};
    uint8_t dcCoef16x16[6] = {};
    uint8_t dcCoef32x32[2] = {};
};

struct HevcVps {
    bool valid = false;
    uint8_t vpsId = 0;
    uint8_t maxSubLayersMinus1 = 0;
    bool temporalIdNestingFlag = false;
    uint8_t generalProfileSpace = 0;
    bool generalTierFlag = false;
    uint8_t generalProfileIdc = 0;
    uint8_t generalLevelIdc = 0;
};

struct HevcSps {
    static constexpr uint32_t kMaxShortTermRps = 64;
    static constexpr uint32_t kMaxLongTermRefPicsSps = 32;

    bool valid = false;
    uint8_t vpsId = 0;
    uint8_t spsId = 0;
    uint8_t maxSubLayersMinus1 = 0;
    bool temporalIdNestingFlag = false;
    uint8_t generalProfileIdc = 0;
    uint8_t generalLevelIdc = 0;
    uint8_t chromaFormatIdc = 1;
    bool separateColourPlaneFlag = false;
    uint32_t picWidthInLumaSamples = 0;
    uint32_t picHeightInLumaSamples = 0;
    bool conformanceWindowFlag = false;
    uint32_t confWinLeftOffset = 0;
    uint32_t confWinRightOffset = 0;
    uint32_t confWinTopOffset = 0;
    uint32_t confWinBottomOffset = 0;
    uint8_t bitDepthLumaMinus8 = 0;
    uint8_t bitDepthChromaMinus8 = 0;
    uint8_t log2MaxPicOrderCntLsbMinus4 = 0;
    uint8_t maxDecPicBufferingMinus1[8] = {};
    uint8_t maxNumReorderPics[8] = {};
    uint32_t maxLatencyIncreasePlus1[8] = {};
    uint8_t log2MinLumaCodingBlockSizeMinus3 = 0;
    uint8_t log2DiffMaxMinLumaCodingBlockSize = 0;
    uint8_t log2MinTransformBlockSizeMinus2 = 0;
    uint8_t log2DiffMaxMinTransformBlockSize = 0;
    uint8_t maxTransformHierarchyDepthInter = 0;
    uint8_t maxTransformHierarchyDepthIntra = 0;
    bool scalingListEnabledFlag = false;
    bool spsScalingListDataPresentFlag = false;
    HevcScalingListData scalingListData{};
    bool ampEnabledFlag = false;
    bool sampleAdaptiveOffsetEnabledFlag = false;
    bool pcmEnabledFlag = false;
    uint8_t pcmSampleBitDepthLumaMinus1 = 0;
    uint8_t pcmSampleBitDepthChromaMinus1 = 0;
    uint8_t log2MinPcmLumaCodingBlockSizeMinus3 = 0;
    uint8_t log2DiffMaxMinPcmLumaCodingBlockSize = 0;
    bool pcmLoopFilterDisabledFlag = false;
    uint8_t numShortTermRefPicSets = 0;
    HevcShortTermRps shortTermRps[kMaxShortTermRps]{};
    bool longTermRefPicsPresentFlag = false;
    uint8_t numLongTermRefPicsSps = 0;
    uint32_t ltRefPicPocLsbSps[kMaxLongTermRefPicsSps] = {};
    bool usedByCurrPicLtSpsFlag[kMaxLongTermRefPicsSps] = {};
    bool spsTemporalMvpEnabledFlag = false;
    bool strongIntraSmoothingEnabledFlag = false;

    uint8_t spsMaxDecPicBufferingMinus1() const {
        return maxDecPicBufferingMinus1[maxSubLayersMinus1];
    }
    uint8_t spsMaxNumReorderPics() const {
        return maxNumReorderPics[maxSubLayersMinus1];
    }
    uint8_t maxBitDepth() const {
        const uint8_t luma = static_cast<uint8_t>(8u + bitDepthLumaMinus8);
        const uint8_t chroma = static_cast<uint8_t>(8u + bitDepthChromaMinus8);
        return luma >= chroma ? luma : chroma;
    }
    uint32_t minCbLog2SizeY() const { return static_cast<uint32_t>(log2MinLumaCodingBlockSizeMinus3) + 3u; }
    uint32_t ctbLog2SizeY() const { return minCbLog2SizeY() + log2DiffMaxMinLumaCodingBlockSize; }
    uint32_t picSizeInCtbsY() const {
        const uint32_t ctbSize = 1u << ctbLog2SizeY();
        const uint32_t widthInCtbs = (picWidthInLumaSamples + ctbSize - 1u) / ctbSize;
        const uint32_t heightInCtbs = (picHeightInLumaSamples + ctbSize - 1u) / ctbSize;
        return widthInCtbs * heightInCtbs;
    }
};

struct HevcPps {
    bool valid = false;
    uint8_t ppsId = 0;
    uint8_t spsId = 0;
    bool dependentSliceSegmentsEnabledFlag = false;
    bool outputFlagPresentFlag = false;
    uint8_t numExtraSliceHeaderBits = 0;
    bool signDataHidingEnabledFlag = false;
    bool cabacInitPresentFlag = false;
    uint8_t numRefIdxL0DefaultActiveMinus1 = 0;
    uint8_t numRefIdxL1DefaultActiveMinus1 = 0;
    int8_t initQpMinus26 = 0;
    bool constrainedIntraPredFlag = false;
    bool transformSkipEnabledFlag = false;
    bool cuQpDeltaEnabledFlag = false;
    uint8_t diffCuQpDeltaDepth = 0;
    int8_t ppsCbQpOffset = 0;
    int8_t ppsCrQpOffset = 0;
    bool ppsSliceChromaQpOffsetsPresentFlag = false;
    bool weightedPredFlag = false;
    bool weightedBipredFlag = false;
    bool transquantBypassEnabledFlag = false;
    bool tilesEnabledFlag = false;
    bool entropyCodingSyncEnabledFlag = false;
    uint8_t numTileColumnsMinus1 = 0;
    uint8_t numTileRowsMinus1 = 0;
    bool uniformSpacingFlag = true;
    uint16_t columnWidthMinus1[phx_vcn_msg::kH265TileCols] = {};
    uint16_t rowHeightMinus1[phx_vcn_msg::kH265TileRows] = {};
    bool loopFilterAcrossTilesEnabledFlag = true;
    bool ppsLoopFilterAcrossSlicesEnabledFlag = false;
    bool deblockingFilterControlPresentFlag = false;
    bool deblockingFilterOverrideEnabledFlag = false;
    bool ppsDeblockingFilterDisabledFlag = false;
    int8_t ppsBetaOffsetDiv2 = 0;
    int8_t ppsTcOffsetDiv2 = 0;
    bool ppsScalingListDataPresentFlag = false;
    HevcScalingListData scalingListData{};
    bool listsModificationPresentFlag = false;
    uint8_t log2ParallelMergeLevelMinus2 = 0;
    bool sliceSegmentHeaderExtensionPresentFlag = false;
};

struct HevcSliceHeader {
    static constexpr uint32_t kMaxLongTermRefs = 16;

    uint8_t nalUnitType = 0;
    uint8_t nuhLayerId = 0;
    uint8_t temporalId = 0;
    bool firstSliceSegmentInPicFlag = false;
    bool noOutputOfPriorPicsFlag = false;
    uint8_t ppsId = 0;
    bool dependentSliceSegmentFlag = false;
    uint32_t sliceSegmentAddress = 0;
    uint8_t sliceType = 0;   // 0 = B, 1 = P, 2 = I
    bool picOutputFlag = true;
    uint32_t picOrderCntLsb = 0;
    bool shortTermRefPicSetSpsFlag = true;
    uint8_t shortTermRefPicSetIdx = 0;
    HevcShortTermRps inlineShortTermRps{};
    uint32_t numBitsForStRefPicSetInSlice = 0;
    uint8_t numDeltaPocsOfRefRpsIdx = 0;
    uint8_t numLongTermSps = 0;
    uint8_t numLongTermPics = 0;
    uint32_t ltPocLsb[kMaxLongTermRefs] = {};
    bool ltUsedByCurrPic[kMaxLongTermRefs] = {};
    bool ltDeltaPocMsbPresent[kMaxLongTermRefs] = {};
    uint32_t ltDeltaPocMsbCycle[kMaxLongTermRefs] = {};
};

struct HevcPicture {
    HevcSliceHeader header{};
    const HevcSps *sps = nullptr;
    const HevcPps *pps = nullptr;
    bool irap = false;
    bool idr = false;
    bool isReference = false;
    bool picOutputFlag = true;
    uint8_t sliceType = 0;   // 0 = B, 1 = P, 2 = I
    int32_t picOrderCntVal = 0;
    uint32_t slices = 0;
    uint32_t numBitsForStRefPicSetInSlice = 0;
    uint8_t numDeltaPocsOfRefRpsIdx = 0;

    // DPB state mirroring Vulkan Video / radv_video.c:
    // - slotIndex is this picture's DPB slot (0..15)
    // - referenceSlotCount (0..15) holds active DPB reference slots before inserting this picture
    // - refPicSetStCurrBefore / After / LtCurr hold DPB slot indices (0..15), padded with 0xff
    uint8_t slotIndex = 0xff;
    uint32_t referenceSlotCount = 0;
    uint8_t refSlotIndex[phx_vcn_msg::kH265MaxRefPics] = {};
    int32_t refPicOrderCnt[phx_vcn_msg::kH265MaxRefPics] = {};
    bool refIsLongTerm[phx_vcn_msg::kH265MaxRefPics] = {};
    uint8_t refPicSetStCurrBefore[phx_vcn_msg::kH265MaxRpsArray] = {};
    uint8_t refPicSetStCurrAfter[phx_vcn_msg::kH265MaxRpsArray] = {};
    uint8_t refPicSetLtCurr[phx_vcn_msg::kH265MaxRpsArray] = {};
    bool slotInUse[16] = {};
};

class HevcParser {
public:
    static constexpr uint32_t kMaxVps = 16;
    static constexpr uint32_t kMaxSps = 16;
    static constexpr uint32_t kMaxPps = 64;
    static constexpr uint32_t kMaxDpbSlots = 16;

    HevcParser() { reset(); }
    void reset();

    struct Result {
        bool ok = false;
        bool completedPicture = false;
        HevcPicture picture{};
    };

    // Feeds one complete HEVC NAL unit (starting with the 2-byte NAL header, without start code).
    // Parameter sets (VPS/SPS/PPS) are stored; VCL slices are accumulated. The first slice of a
    // new picture completes the PREVIOUS picture; the last picture is returned by flush().
    Result parseNal(const uint8_t *nal, size_t size);

    // Completes the currently accumulated picture, if any.
    Result flush();

    // Convenience wrappers over Annex-B / length-prefixed buffers (calls parseNal then flush).
    Result parseAnnexB(const uint8_t *data, size_t size);
    Result parseLengthPrefixed(const uint8_t *data, size_t size, uint32_t lengthSize);

    // Releases a DPB slot that is no longer needed for display. A slot that is still marked as a
    // reference stays in use until the RPS unmarks it or an IRAP clears the DPB.
    bool releaseSlot(uint8_t slot);

    const HevcVps &vps(uint32_t id) const { return vps_[id]; }
    const HevcSps &sps(uint32_t id) const { return sps_[id]; }
    const HevcPps &pps(uint32_t id) const { return pps_[id]; }

private:
    struct DpbEntry {
        bool inUse = false;
        bool isReference = false;
        bool longTerm = false;
        bool outputDone = false;
        int32_t poc = 0;
        uint32_t pocLsb = 0;
        uint32_t decodeOrder = 0;
    };

    static bool isVclNal(uint8_t nalType);
    static bool isIrapNal(uint8_t nalType);
    static bool isIdrNal(uint8_t nalType);
    static bool isBlaNal(uint8_t nalType);
    static bool isSubLayerNonRefNal(uint8_t nalType);

    bool parseVps(const uint8_t *rbsp, size_t size);
    bool parseSps(const uint8_t *rbsp, size_t size);
    bool parsePps(const uint8_t *rbsp, size_t size);
    bool parseSliceHeader(uint8_t nalType, uint8_t layerId, uint8_t temporalId,
                          const uint8_t *rbsp, size_t size, HevcSliceHeader &out) const;

    int32_t computePicOrderCnt(const HevcSliceHeader &h, const HevcSps &s);
    uint8_t allocateSlot();
    Result finishPicture();
    Result fail();

    HevcVps vps_[kMaxVps];
    HevcSps sps_[kMaxSps];
    HevcPps pps_[kMaxPps];
    DpbEntry dpb_[kMaxDpbSlots];
    HevcSliceHeader current_{};
    bool haveCurrent_ = false;
    bool failed_ = false;
    const HevcSps *currentSps_ = nullptr;
    const HevcPps *currentPps_ = nullptr;
    uint32_t slices_ = 0;
    bool firstPicInBitstream_ = true;
    int32_t prevTid0PicOrderCntMsb_ = 0;
    uint32_t prevTid0PicOrderCntLsb_ = 0;
    uint32_t decodeCounter_ = 0;
};

} // namespace phx_vcn
