//
//  phx_vcn_msg.h — the RDECODE messages of the VCN 4.0.x unified-queue decode engine, as Mesa's
//  src/amd/common/ac_vcn_dec.h and ac_vcn.h define them (reviewed 2026-11-28 against Mesa main;
//  MIT licensed). Only what an H.264/HEVC decode session needs is transcribed: the engine-info
//  package, the decode-buffer IB package, the message envelope, the create/decode/dynamic-DPB
//  messages, the H.264 and HEVC messages, the IT scaling tables and the feedback header.
//
//  Every constant below was extracted mechanically from the Mesa text and every struct was
//  converted from it field by field; tests/test_phx_vcn_msg.cpp compiles the Mesa C structs
//  verbatim and checks each size and the constants again.
//
//  Pure C++17 freestanding data; nothing here touches hardware or the kernel.
//
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace phx_vcn_msg {

// ---- engine-info package (Mesa src/amd/common/ac_vcn.h) ----
constexpr uint32_t kEngineInfo = 0x30000001u;   // RADEON_VCN_ENGINE_INFO
constexpr uint32_t kEngineInfoSize = 0x00000010u;   // RADEON_VCN_ENGINE_INFO_SIZE
constexpr uint32_t kEngineTypeDecode = 0x00000003u;   // RADEON_VCN_ENGINE_TYPE_DECODE
constexpr uint32_t kSignature = 0x30000002u;   // RADEON_VCN_SIGNATURE
constexpr uint32_t kSignatureSize = 0x00000010u;   // RADEON_VCN_SIGNATURE_SIZE

// ---- decode messages (Mesa src/amd/common/ac_vcn_dec.h) ----
constexpr uint32_t kIbParamDecodeBuffer = 0x00000001u;   // RDECODE_IB_PARAM_DECODE_BUFFER
constexpr uint32_t kIbParamDynamicRefList = 0x0000000cu;   // RDECODE_IB_PARAM_DYNAMIC_REFLIST_BUFFER
constexpr uint32_t kFlagMsgBuffer = 0x00000001u;   // RDECODE_CMDBUF_FLAGS_MSG_BUFFER
constexpr uint32_t kFlagDpbBuffer = 0x00000002u;   // RDECODE_CMDBUF_FLAGS_DPB_BUFFER
constexpr uint32_t kFlagBitstream = 0x00000004u;   // RDECODE_CMDBUF_FLAGS_BITSTREAM_BUFFER
constexpr uint32_t kFlagDecodingTarget = 0x00000008u;   // RDECODE_CMDBUF_FLAGS_DECODING_TARGET_BUFFER
constexpr uint32_t kFlagFeedback = 0x00000010u;   // RDECODE_CMDBUF_FLAGS_FEEDBACK_BUFFER
constexpr uint32_t kFlagItScaling = 0x00000200u;   // RDECODE_CMDBUF_FLAGS_IT_SCALING_BUFFER
constexpr uint32_t kFlagContext = 0x00000800u;   // RDECODE_CMDBUF_FLAGS_CONTEXT_BUFFER
constexpr uint32_t kFlagSessionContext = 0x00100000u;   // RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER
constexpr uint32_t kCmdMsgBuffer = 0x00000000u;   // RDECODE_CMD_MSG_BUFFER
constexpr uint32_t kCmdDpbBuffer = 0x00000001u;   // RDECODE_CMD_DPB_BUFFER
constexpr uint32_t kCmdDecodingTarget = 0x00000002u;   // RDECODE_CMD_DECODING_TARGET_BUFFER
constexpr uint32_t kCmdFeedbackBuffer = 0x00000003u;   // RDECODE_CMD_FEEDBACK_BUFFER
constexpr uint32_t kCmdSessionContext = 0x00000005u;   // RDECODE_CMD_SESSION_CONTEXT_BUFFER
constexpr uint32_t kCmdBitstream = 0x00000100u;   // RDECODE_CMD_BITSTREAM_BUFFER
constexpr uint32_t kCmdItScalingTable = 0x00000204u;   // RDECODE_CMD_IT_SCALING_TABLE_BUFFER
constexpr uint32_t kCmdContextBuffer = 0x00000206u;   // RDECODE_CMD_CONTEXT_BUFFER
constexpr uint32_t kMsgCreate = 0x00000000u;   // RDECODE_MSG_CREATE
constexpr uint32_t kMsgDecode = 0x00000001u;   // RDECODE_MSG_DECODE
constexpr uint32_t kMsgDestroy = 0x00000002u;   // RDECODE_MSG_DESTROY
constexpr uint32_t kMessageCreate = 0x00000001u;   // RDECODE_MESSAGE_CREATE
constexpr uint32_t kMessageDecode = 0x00000002u;   // RDECODE_MESSAGE_DECODE
constexpr uint32_t kMessageAvc = 0x00000006u;   // RDECODE_MESSAGE_AVC
constexpr uint32_t kMessageHevc = 0x0000000du;   // RDECODE_MESSAGE_HEVC
constexpr uint32_t kMessageDynamicDpb = 0x00000010u;   // RDECODE_MESSAGE_DYNAMIC_DPB
constexpr uint32_t kCodecH264Perf = 0x00000007u;   // RDECODE_CODEC_H264_PERF
constexpr uint32_t kCodecH265 = 0x00000010u;   // RDECODE_CODEC_H265
constexpr uint32_t kAvcProfileBaseline = 0x00000000u;   // RDECODE_H264_PROFILE_BASELINE
constexpr uint32_t kAvcProfileMain = 0x00000001u;   // RDECODE_H264_PROFILE_MAIN
constexpr uint32_t kAvcProfileHigh = 0x00000002u;   // RDECODE_H264_PROFILE_HIGH
constexpr uint32_t kAvcSpsDirect8x8InferenceShift = 0x00000000u;   // RDECODE_SPS_INFO_H264_DIRECT_8X8_INFERENCE_FLAG_SHIFT
constexpr uint32_t kAvcSpsMbAdaptiveFrameFieldShift = 0x00000001u;   // RDECODE_SPS_INFO_H264_MB_ADAPTIVE_FRAME_FIELD_FLAG_SHIFT
constexpr uint32_t kAvcSpsFrameMbsOnlyShift = 0x00000002u;   // RDECODE_SPS_INFO_H264_FRAME_MBS_ONLY_FLAG_SHIFT
constexpr uint32_t kAvcSpsDeltaPicOrderAlwaysZeroShift = 0x00000003u;   // RDECODE_SPS_INFO_H264_DELTA_PIC_ORDER_ALWAYS_ZERO_FLAG_SHIFT
constexpr uint32_t kAvcSpsGapsInFrameNumShift = 0x00000005u;   // RDECODE_SPS_INFO_H264_GAPS_IN_FRAME_NUM_VALUE_ALLOWED_FLAG_SHIFT
constexpr uint32_t kAvcSpsExtensionSupportShift = 0x00000007u;   // RDECODE_SPS_INFO_H264_EXTENSION_SUPPORT_FLAG_SHIFT
constexpr uint32_t kDecodeUseDynamicDpb = 0x00000001u;   // RDECODE_FLAGS_USE_DYNAMIC_DPB_MASK

constexpr uint32_t kSessionContextSize = 128u * 1024u;   // ac_vcn_dec.c RDECODE_SESSION_CONTEXT_SIZE
constexpr uint32_t kH264MaxRefPics     = 16u;            // ac_video_dec.h H264_MAX_NUM_REF_PICS (frame_num_list[16])
constexpr uint32_t kH265MaxRefPics     = 15u;            // H265_MAX_NUM_REF_PICS
constexpr uint32_t kH265MaxRpsArray   = 8u;             // sizeof(ref_pic_set_st_curr_before)
constexpr uint32_t kH265TileCols      = 19u;            // sizeof(column_width_minus1) / 2
constexpr uint32_t kH265TileRows      = 21u;            // sizeof(row_height_minus1) / 2


// radeon_mvcElement_t
struct MvcElement {
    uint16_t viewOrderIndex;
    uint16_t viewId;
    uint16_t numOfAnchorRefsInL0;
    uint16_t viewIdOfAnchorRefsInL0[15];
    uint16_t numOfAnchorRefsInL1;
    uint16_t viewIdOfAnchorRefsInL1[15];
    uint16_t numOfNonAnchorRefsInL0;
    uint16_t viewIdOfNonAnchorRefsInL0[15];
    uint16_t numOfNonAnchorRefsInL1;
    uint16_t viewIdOfNonAnchorRefsInL1[15];
};
static_assert(sizeof(MvcElement) == 132, "radeon_mvcElement_t");

// rvcn_decode_buffer_t
struct DecodeBuffer {
    uint32_t validBufFlag;
    uint32_t msgBufferAddressHi;
    uint32_t msgBufferAddressLo;
    uint32_t dpbBufferAddressHi;
    uint32_t dpbBufferAddressLo;
    uint32_t targetBufferAddressHi;
    uint32_t targetBufferAddressLo;
    uint32_t sessionContexBufferAddressHi;
    uint32_t sessionContexBufferAddressLo;
    uint32_t bitstreamBufferAddressHi;
    uint32_t bitstreamBufferAddressLo;
    uint32_t contextBufferAddressHi;
    uint32_t contextBufferAddressLo;
    uint32_t feedbackBufferAddressHi;
    uint32_t feedbackBufferAddressLo;
    uint32_t lumaHistBufferAddressHi;
    uint32_t lumaHistBufferAddressLo;
    uint32_t probTblBufferAddressHi;
    uint32_t probTblBufferAddressLo;
    uint32_t sclrCoeffBufferAddressHi;
    uint32_t sclrCoeffBufferAddressLo;
    uint32_t itSclrTableBufferAddressHi;
    uint32_t itSclrTableBufferAddressLo;
    uint32_t sclrTargetBufferAddressHi;
    uint32_t sclrTargetBufferAddressLo;
    uint32_t subsampleHi;
    uint32_t subsampleLo;
    uint32_t mpeg2PicParamBufferAddressHi;
    uint32_t mpeg2PicParamBufferAddressLo;
    uint32_t mpeg2MbControlBufferAddressHi;
    uint32_t mpeg2MbControlBufferAddressLo;
    uint32_t mpeg2IdctCoeffBufferAddressHi;
    uint32_t mpeg2IdctCoeffBufferAddressLo;
};
static_assert(sizeof(DecodeBuffer) == 132, "rvcn_decode_buffer_t");

// rvcn_decode_ib_package_t
struct DecodeIbPackage {
    uint32_t packageSize;
    uint32_t packageType;
};
static_assert(sizeof(DecodeIbPackage) == 8, "rvcn_decode_ib_package_t");

// rvcn_dec_message_index_t
struct MessageIndex {
    uint32_t messageId;
    uint32_t offset;
    uint32_t size;
    uint32_t filled;
};
static_assert(sizeof(MessageIndex) == 16, "rvcn_dec_message_index_t");

// rvcn_dec_message_header_t
struct MessageHeader {
    uint32_t headerSize;
    uint32_t totalSize;
    uint32_t numBuffers;
    uint32_t msgType;
    uint32_t streamHandle;
    uint32_t statusReportFeedbackNumber;
    MessageIndex index[1];
};
static_assert(sizeof(MessageHeader) == 40, "rvcn_dec_message_header_t");

// rvcn_dec_message_create_t
struct MessageCreate {
    uint32_t streamType;
    uint32_t sessionFlags;
    uint32_t widthInSamples;
    uint32_t heightInSamples;
};
static_assert(sizeof(MessageCreate) == 16, "rvcn_dec_message_create_t");

// rvcn_dec_message_decode_t
struct MessageDecode {
    uint32_t streamType;
    uint32_t decodeFlags;
    uint32_t widthInSamples;
    uint32_t heightInSamples;
    uint32_t bsdSize;
    uint32_t dpbSize;
    uint32_t dtSize;
    uint32_t sctSize;
    uint32_t scCoeffSize;
    uint32_t hwCtxtSize;
    uint32_t swCtxtSize;
    uint32_t picParamSize;
    uint32_t mbCntlSize;
    uint32_t reserved0[4];
    uint32_t decodeBufferFlags;
    uint32_t dbPitch;
    uint32_t dbAlignedHeight;
    uint32_t dbTilingMode;
    uint32_t dbSwizzleMode;
    uint32_t dbArrayMode;
    uint32_t dbFieldMode;
    uint32_t dbSurfTileConfig;
    uint32_t dtPitch;
    uint32_t dtUvPitch;
    uint32_t dtTilingMode;
    uint32_t dtSwizzleMode;
    uint32_t dtArrayMode;
    uint32_t dtFieldMode;
    uint32_t dtOutFormat;
    uint32_t dtSurfTileConfig;
    uint32_t dtUvSurfTileConfig;
    uint32_t dtLumaTopOffset;
    uint32_t dtLumaBottomOffset;
    uint32_t dtChromaTopOffset;
    uint32_t dtChromaBottomOffset;
    uint32_t dtChromaVTopOffset;
    uint32_t dtChromaVBottomOffset;
    uint32_t mifWrcEn;
    uint32_t dbPitchUv;
    uint8_t reserved1[20];
};
static_assert(sizeof(MessageDecode) == 188, "rvcn_dec_message_decode_t");

// rvcn_dec_message_dynamic_dpb_t2_t
struct MessageDynamicDpb {
    uint32_t dpbConfigFlags;
    uint32_t dpbLumaPitch;
    uint32_t dpbLumaAlignedHeight;
    uint32_t dpbLumaAlignedSize;
    uint32_t dpbChromaPitch;
    uint32_t dpbChromaAlignedHeight;
    uint32_t dpbChromaAlignedSize;
    uint32_t dpbArraySize;
    uint32_t dpbCurrLo;
    uint32_t dpbCurrHi;
    uint32_t dpbAddrLo[16];
    uint32_t dpbAddrHi[16];
};
static_assert(sizeof(MessageDynamicDpb) == 168, "rvcn_dec_message_dynamic_dpb_t2_t");

// rvcn_dec_message_avc_t
struct MessageAvc {
    uint32_t profile;
    uint32_t level;
    uint32_t spsInfoFlags;
    uint32_t ppsInfoFlags;
    uint8_t chromaFormat;
    uint8_t bitDepthLumaMinus8;
    uint8_t bitDepthChromaMinus8;
    uint8_t log2MaxFrameNumMinus4;
    uint8_t picOrderCntType;
    uint8_t log2MaxPicOrderCntLsbMinus4;
    uint8_t numRefFrames;
    uint8_t reserved8bit;
    int8_t picInitQpMinus26;
    int8_t picInitQsMinus26;
    int8_t chromaQpIndexOffset;
    int8_t secondChromaQpIndexOffset;
    uint8_t numSliceGroupsMinus1;
    uint8_t sliceGroupMapType;
    uint8_t numRefIdxL0ActiveMinus1;
    uint8_t numRefIdxL1ActiveMinus1;
    uint16_t sliceGroupChangeRateMinus1;
    uint16_t reserved16bit1;
    uint8_t scalingList4x4[6][16];
    uint8_t scalingList8x8[2][64];
    uint32_t frameNum;
    uint32_t frameNumList[16];
    int32_t currFieldOrderCntList[2];
    int32_t fieldOrderCntList[16][2];
    uint32_t decodedPicIdx;
    uint32_t currPicRefFrameNum;
    uint8_t refFrameList[16];
    uint32_t reserved[122];
    struct {
        uint32_t numViews;
        uint32_t viewId0;
        MvcElement mvcElements[1];
    } mvc;
    uint16_t nonExistingFrameFlags;
    uint32_t usedForReferenceFlags;
};
static_assert(sizeof(MessageAvc) == 1124, "rvcn_dec_message_avc_t");

// rvcn_dec_message_hevc_t
struct MessageHevc {
    uint32_t spsInfoFlags;
    uint32_t ppsInfoFlags;
    uint8_t chromaFormat;
    uint8_t bitDepthLumaMinus8;
    uint8_t bitDepthChromaMinus8;
    uint8_t log2MaxPicOrderCntLsbMinus4;
    uint8_t spsMaxDecPicBufferingMinus1;
    uint8_t log2MinLumaCodingBlockSizeMinus3;
    uint8_t log2DiffMaxMinLumaCodingBlockSize;
    uint8_t log2MinTransformBlockSizeMinus2;
    uint8_t log2DiffMaxMinTransformBlockSize;
    uint8_t maxTransformHierarchyDepthInter;
    uint8_t maxTransformHierarchyDepthIntra;
    uint8_t pcmSampleBitDepthLumaMinus1;
    uint8_t pcmSampleBitDepthChromaMinus1;
    uint8_t log2MinPcmLumaCodingBlockSizeMinus3;
    uint8_t log2DiffMaxMinPcmLumaCodingBlockSize;
    uint8_t numExtraSliceHeaderBits;
    uint8_t numShortTermRefPicSets;
    uint8_t numLongTermRefPicSps;
    uint8_t numRefIdxL0DefaultActiveMinus1;
    uint8_t numRefIdxL1DefaultActiveMinus1;
    int8_t ppsCbQpOffset;
    int8_t ppsCrQpOffset;
    int8_t ppsBetaOffsetDiv2;
    int8_t ppsTcOffsetDiv2;
    uint8_t diffCuQpDeltaDepth;
    uint8_t numTileColumnsMinus1;
    uint8_t numTileRowsMinus1;
    uint8_t log2ParallelMergeLevelMinus2;
    uint16_t columnWidthMinus1[19];
    uint16_t rowHeightMinus1[21];
    int8_t initQpMinus26;
    uint8_t numDeltaPocsRefRpsIdx;
    uint8_t currIdx;
    uint8_t reserved[1];
    int32_t currPoc;
    uint8_t refPicList[16];
    int32_t pocList[16];
    uint8_t refPicSetStCurrBefore[8];
    uint8_t refPicSetStCurrAfter[8];
    uint8_t refPicSetLtCurr[8];
    uint8_t ucScalingListDCCoefSizeID2[6];
    uint8_t ucScalingListDCCoefSizeID3[2];
    uint8_t highestTid;
    uint8_t isNonRef;
    uint8_t p010Mode;
    uint8_t msbMode;
    uint8_t luma10to8;
    uint8_t chroma10to8;
    uint8_t hevcReserved[2];
    uint8_t directReflist[2][15];
    uint32_t stRpsBits;
    uint8_t reserved1[15];
};
static_assert(sizeof(MessageHevc) == 296, "rvcn_dec_message_hevc_t");

// rvcn_dec_feature_index_t
struct FeatureIndex {
    uint32_t featureId;
    uint32_t offset;
    uint32_t size;
    uint32_t filled;
};
static_assert(sizeof(FeatureIndex) == 16, "rvcn_dec_feature_index_t");

// rvcn_dec_feedback_header_t
struct FeedbackHeader {
    uint32_t headerSize;
    uint32_t totalSize;
    uint32_t numBuffers;
    uint32_t statusReportFeedbackNumber;
    uint32_t status;
    uint32_t value;
    uint32_t errorBits;
    FeatureIndex index[1];
};
static_assert(sizeof(FeedbackHeader) == 44, "rvcn_dec_feedback_header_t");

// rvcn_dec_avc_its_t
struct AvcIts {
    uint8_t scalingList4x4[6][16];
    uint8_t scalingList8x8[2][64];
};
static_assert(sizeof(AvcIts) == 224, "rvcn_dec_avc_its_t");

// rvcn_dec_hevc_its_t
struct HevcIts {
    uint8_t scalingList4x4[6][16];
    uint8_t scalingList8x8[6][64];
    uint8_t scalingList16x16[6][64];
    uint8_t scalingList32x32[2][64];
};
static_assert(sizeof(HevcIts) == 992, "rvcn_dec_hevc_its_t");

} // namespace phx_vcn_msg

