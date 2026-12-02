//
//  phx_h264_parser.h — H.264 (ISO/IEC 14496-10) parameter sets, slice headers and decoded-picture
//  buffer, producing the picture information a VCN decode session needs.
//
//  The output model is the Vulkan video one that Mesa's radv consumes (vulkan_video_codec_h264std
//  and _decode.h): StdVideoH264SequenceParameterSet, StdVideoH264PictureParameterSet,
//  StdVideoDecodeH264PictureInfo and StdVideoDecodeH264ReferenceInfo. The names are kept so that
//  the mapping to radv_video.c get_h264_param() can be read side by side.
//
//  Only the headers are parsed; macroblock data is never read. The layer is pure CPU and never
//  touches the device.
//
//  Deliberately unsupported, and refused at the slice that needs them rather than mis-decoded:
//  flexible macroblock ordering (more than one slice group), field-coded and MBAFF pictures, POC
//  types 1 and 2 (parsed in the SPS, refused at the first slice), 4:2:2 and 4:4:4 chroma,
//  gaps_in_frame_num, weighted prediction (the pred_weight_table is not parsed), long-term
//  references and adaptive memory control (MMCO). Only the sliding window is implemented. This
//  matches what radv itself sends: it never fills num_slice_groups_minus1 or pic_init_qs_minus26.
//
//  The VUI and the HRD parameters are walked to find the end of the SPS; none of their values
//  are kept. Slice data, reference list construction (the initial lists and their modification
//  commands are walked past, not evaluated) and the output order are not this layer's: the
//  parser reports the DPB, the VCN builds the lists.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace phx_vcn {

struct H264Sps {
    bool valid = false;
    // flags
    bool direct8x8InferenceFlag = false;
    bool mbAdaptiveFrameFieldFlag = false;
    bool frameMbsOnlyFlag = true;
    bool deltaPicOrderAlwaysZeroFlag = false;
    bool separateColourPlaneFlag = false;
    bool gapsInFrameNumValueAllowedFlag = false;
    uint8_t profileIdc = 0;
    uint8_t constraintFlags = 0;
    uint8_t levelIdc = 0;
    uint8_t spsId = 0;
    uint8_t chromaFormatIdc = 1;
    uint8_t bitDepthLumaMinus8 = 0;
    uint8_t bitDepthChromaMinus8 = 0;
    uint8_t log2MaxFrameNumMinus4 = 0;
    uint8_t picOrderCntType = 0;
    uint8_t log2MaxPicOrderCntLsbMinus4 = 0;
    uint8_t maxNumRefFrames = 0;
    int32_t offsetForNonRefPic = 0;
    int32_t offsetForTopToBottomField = 0;
    uint8_t numRefFramesInPicOrderCntCycle = 0;
    uint32_t picWidthInMbsMinus1 = 0;
    uint32_t picHeightInMapUnitsMinus1 = 0;
    uint32_t frameCropLeftOffset = 0;
    uint32_t frameCropRightOffset = 0;
    uint32_t frameCropTopOffset = 0;
    uint32_t frameCropBottomOffset = 0;
    // scaling lists in zigzag order (the bitstream order), as Vulkan's StdVideoH264ScalingLists
    bool seqScalingMatrixPresentFlag = false;
    bool scalingListPresent[12] = {};   // 6 x 4x4, 6 x 8x8
    uint8_t scalingList4x4[6][16] = {};
    uint8_t scalingList8x8[6][64] = {};

    uint32_t codedWidth() const { return (picWidthInMbsMinus1 + 1) * 16; }
    uint32_t codedHeight() const { return (picHeightInMapUnitsMinus1 + 1) * 16 * (frameMbsOnlyFlag ? 1 : 2); }
    uint32_t log2MaxFrameNum() const { return log2MaxFrameNumMinus4 + 4; }
    uint32_t log2MaxPicOrderCntLsb() const { return log2MaxPicOrderCntLsbMinus4 + 4; }
};

struct H264Pps {
    bool valid = false;
    bool transform8x8ModeFlag = false;
    bool redundantPicCntPresentFlag = false;
    bool constrainedIntraPredFlag = false;
    bool deblockingFilterControlPresentFlag = false;
    bool weightedPredFlag = false;
    bool bottomFieldPicOrderInFramePresentFlag = false;
    bool entropyCodingModeFlag = false;
    bool picScalingMatrixPresentFlag = false;
    uint8_t ppsId = 0;
    uint8_t spsId = 0;
    uint8_t numSliceGroupsMinus1 = 0;
    uint8_t numRefIdxL0DefaultActiveMinus1 = 0;
    uint8_t numRefIdxL1DefaultActiveMinus1 = 0;
    uint8_t weightedBipredIdc = 0;
    int8_t picInitQpMinus26 = 0;
    int8_t picInitQsMinus26 = 0;
    int8_t chromaQpIndexOffset = 0;
    int8_t secondChromaQpIndexOffset = 0;
    bool scalingListPresent[12] = {};
    uint8_t scalingList4x4[6][16] = {};
    uint8_t scalingList8x8[6][64] = {};
};

// The first slice header of a picture: the fields every slice of the picture shares.
struct H264SliceHeader {
    uint32_t firstMbInSlice = 0;
    uint8_t sliceType = 0;          // 0 P, 1 B, 2 I (already reduced modulo 5)
    uint8_t ppsId = 0;
    uint8_t nalUnitType = 0;
    uint8_t nalRefIdc = 0;
    bool fieldPicFlag = false;
    bool bottomFieldFlag = false;
    uint32_t frameNum = 0;
    uint32_t idrPicId = 0;
    uint32_t picOrderCntLsb = 0;
    int32_t deltaPicOrderCntBottom = 0;
    int32_t deltaPicOrderCnt[2] = {0, 0};
};

// One picture of the stream, in decode order, with the DPB state to decode it.
struct H264Picture {
    H264SliceHeader header;
    const H264Sps *sps = nullptr;
    const H264Pps *pps = nullptr;
    bool idr = false;
    bool isReference = false;       // nal_ref_idc != 0
    uint8_t sliceType = 0;          // 0 P, 1 B, 2 I
    int32_t picOrderCnt[2] = {0, 0};   // TopFieldOrderCnt, BottomFieldOrderCnt
    uint32_t frameNum = 0;
    uint32_t idrPicId = 0;
    uint32_t slices = 0;            // how many slices were accumulated

    // DPB: up to 16 slots. `slotIndex` is the picture's own slot; `referenceSlotCount` entries
    // follow, one per reference in the DPB BEFORE this picture was inserted (after an IDR emptied
    // it), in DPB order: the reference slots radv passes as pReferenceSlots. A non-reference
    // picture keeps its slot until the caller is done displaying it; the parser reuses the slot
    // of the oldest non-reference picture only when no slot is free. Which slot is on screen is
    // the session layer's business, not this parser's.
    uint8_t slotIndex = 0xff;
    uint32_t referenceSlotCount = 0;
    uint8_t refSlotIndex[16] = {};
    uint16_t refFrameNum[16] = {};
    int32_t refPicOrderCnt[16][2] = {};
    bool refTopField[16] = {};
    bool refBottomField[16] = {};
    bool refUsedForLongTerm[16] = {};
    // `slotInUse[i]` is true while slot i holds a picture (a reference, or one waiting to be
    // displayed). The caller frees a non-reference slot once it is done displaying it.
    bool slotInUse[16] = {};
};

// The stream's memory of parameter sets and pictures.
class H264Parser {
public:
    static constexpr uint32_t kMaxSps = 32;
    static constexpr uint32_t kMaxPps = 256;
    static constexpr uint32_t kMaxDpbSlots = 16;

    H264Parser() { reset(); }
    void reset();

    // A complete NAL unit without start code or length prefix. Parameter sets are stored; slices
    // are accumulated. The first slice of a new picture completes the PREVIOUS picture, which is
    // returned with completedPicture true; the last picture of a stream comes out of flush().
    // NAL units the parser does not consume (SEI, AUD, ...) are ok and complete nothing.
    // ok false means malformed or unsupported input: the parser keeps its parameter sets but
    // refuses everything further until reset().
    struct Result {
        bool ok = false;
        bool completedPicture = false;   // `picture` is valid
        H264Picture picture;             // valid for completedPicture; its sps/pps point into
                                         // this parser and stay valid until it is destroyed
    };
    Result parseNal(const uint8_t *nal, size_t size);

    // Ends the stream: completes the picture being accumulated, if any.
    Result flush();

    // One whole access unit, Annex-B or length-prefixed: every NAL unit through parseNal, then
    // flush(). Returns the last picture the buffer completed (completedPicture false when it
    // completed none). A picture split across two buffers is completed by the second.
    Result parseAnnexB(const uint8_t *data, size_t size);
    Result parseLengthPrefixed(const uint8_t *data, size_t size, uint32_t lengthSize);

    // Releases a DPB slot that is no longer needed for display. A slot that is still marked as a
    // reference stays in use until the sliding window or an IDR unmarks it.
    bool releaseSlot(uint8_t slot);

    const H264Sps &sps(uint32_t id) const { return sps_[id]; }
    const H264Pps &pps(uint32_t id) const { return pps_[id]; }

private:
    struct DpbEntry {
        bool inUse = false;
        bool isReference = false;
        bool longTerm = false;
        bool topField = false;
        bool bottomField = false;
        uint32_t frameNum = 0;
        uint32_t longTermFrameIdx = 0;
        int32_t pocTop = 0;
        int32_t pocBottom = 0;
        uint32_t decodeOrder = 0;
    };

    bool parseSps(const uint8_t *rbsp, size_t size);
    bool parsePps(const uint8_t *rbsp, size_t size);
    bool parseSliceHeader(const uint8_t *rbsp, size_t size, H264SliceHeader &out) const;
    int32_t computePicOrderCnt(const H264SliceHeader &h, const H264Sps &s, const H264Pps &p);
    void advancePicOrderCntState(const H264SliceHeader &h, bool isReference);
    // Reads the slice header again from first_mb_in_slice up to and including dec_ref_pic_marking()
    // and returns false for anything but: an IDR that is a short-term reference, or a non-IDR
    // reference slice with adaptive_ref_pic_marking_mode_flag == 0 (the sliding window), and for
    // weighted prediction or an out-of-range reference count override.
    bool acceptRefPicMarking(const H264SliceHeader &h, const H264Pps &p, const H264Sps &s,
                             const uint8_t *rbsp, size_t size) const;
    bool isNewPicture(const H264SliceHeader &h) const;
    // Sliding window (8.2.5.3): once the DPB holds max_num_ref_frames short-term references and
    // the picture is a reference, the oldest short-term reference stops being one.
    void applySlidingWindow();
    uint8_t allocateSlot();
    Result finishPicture();
    Result fail();

    H264Sps sps_[kMaxSps];
    H264Pps pps_[kMaxPps];
    DpbEntry dpb_[kMaxDpbSlots];
    H264SliceHeader current_{};      // first slice of the picture being accumulated
    bool haveCurrent_ = false;
    H264Picture currentPicture_;
    bool failed_ = false;
    const H264Sps *currentSps_ = nullptr;
    const H264Pps *currentPps_ = nullptr;
    uint32_t slices_ = 0;
    bool seenIdr_ = false;
    // POC state
    int32_t prevPicOrderCntMsb_ = 0;
    uint32_t prevPicOrderCntLsb_ = 0;
    uint32_t decodeCounter_ = 0;
};

} // namespace phx_vcn
