//
//  phx_hevc_decoder.h — hardware-independent end-to-end HEVC (H.265) decoder over DecodeSession.
//
//  Connects HevcParser, HEVC-to-VCN message/scaling-list translation (phx_hevc_vcn), linear NV12 /
//  P010 DPB surface ownership, Annex-B slice bitstream upload, DecodeSession submission/retirement,
//  and POC display-order reordering. Pure CPU over Transport; touches no hardware or kext.
//
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <deque>
#include <functional>
#include <vector>

#include "phx_h264_decoder.h"
#include "phx_hevc_parser.h"
#include "phx_hevc_vcn.h"
#include "phx_vcn_session.h"

namespace phx_vcn {

class HevcDecoder {
public:
    struct Config {
        uint32_t streamHandle = 2;
        uint32_t waitTimeoutMs = 2000;
        // 0 = derive from SPS (32 for 8-bit Main, 64 for 10-bit Main10 per Mesa ac_vcn_dec_dpb_alignment).
        uint32_t dpbAlignment = 0;
        // 0 = derive from SPS sps_max_num_reorder_pics (or 0 when lowLatency is true).
        uint32_t maxReorderFrames = 0;
        // True: keep 10-bit Main10 streams as P010; False: 10-to-8 random dithering into NV12.
        bool preferP010For10Bit = true;
        bool lowLatency = false;
    };

    using FrameCallback = std::function<void(const DecodedFrame &)>;

    HevcDecoder(Transport &transport, const Config &cfg, FrameCallback onFrame = {});
    explicit HevcDecoder(Transport &transport);
    ~HevcDecoder();

    // Feeds one complete HEVC NAL unit (starting with the 2-byte NAL header, no start code).
    int feedNal(const uint8_t *nal, size_t size);

    // Feeds an Annex-B byte stream (one or many NAL units). Does not flush the final picture.
    int feedAnnexB(const uint8_t *data, size_t size);

    // Feeds length-prefixed (hvcC / MP4) NAL units (lengthSize in {1, 2, 4}). Does not flush.
    int feedLengthPrefixed(const uint8_t *data, size_t size, uint32_t lengthSize);

    // Decodes any pending picture and drains the display reorder queue.
    int flush();

    // Retires all submitted work and releases owned buffers when the device is idle.
    // On timeout or device fault, buffers remain allocated so the device cannot DMA into freed memory.
    int close();

    // Queue-mode frame retrieval (used when no FrameCallback was provided).
    bool popFrame(DecodedFrame &out);
    bool releaseFrame(uint8_t slotIndex);

    bool isOpen() const { return sessionOpen_; }
    bool isFaulted() const { return fault_ != 0; }
    int fault() const { return fault_; }
    uint32_t picturesDecoded() const { return picturesDecoded_; }
    uint32_t framesOutput() const { return framesOutput_; }
    size_t queuedFrameCount() const { return readyFrames_.size(); }
    HevcOutputFormat outputFormat() const { return outputFormat_; }
    uint32_t dpbAlignment() const { return activeDpbAlignment_; }
    const SessionParams &sessionParams() const { return session_.params(); }

private:
    struct SlotState {
        Transport::Buffer buffer{};
        Surface surface{};
        Transport::Buffer dpbBuffer{};
        Surface dpbSurface{};
        bool inReorderQueue = false;
        bool inReadyQueue = false;
        bool heldByCaller = false;
    };

    int ensureSession(const HevcSps &sps);
    int acquireTargetBuffer(uint8_t slot, uint32_t codedWidth, uint32_t codedHeight);
    void recycleTargetBuffer(uint8_t slot);
    int ensureDpbBuffer(uint8_t slot, uint32_t codedWidth, uint32_t codedHeight);
    void recycleDpbBuffer(uint8_t slot);
    void reclaimInactiveDpbBuffers(const HevcPicture &pic);
    int ensureBitstreamBuffer(size_t requiredBytes);
    int decodePicture(const HevcPicture &pic, const std::vector<uint8_t> &auBytes);
    void appendSliceNal(const uint8_t *nal, size_t size);
    void emitFrame(const DecodedFrame &frame);
    void drainReorderAll();
    void drainReorderToWindow(uint32_t windowSize);
    void releaseOwnedBuffers();

    Transport &transport_;
    Config cfg_{};
    FrameCallback onFrame_{};
    HevcParser parser_{};
    DecodeSession session_;
    bool sessionOpen_ = false;
    bool closed_ = false;
    int fault_ = 0;
    uint32_t codedWidth_ = 0;
    uint32_t codedHeight_ = 0;
    uint32_t maxNumRef_ = 0;
    uint8_t maxBitDepth_ = 8;
    uint32_t activeDpbAlignment_ = 32;
    HevcOutputFormat outputFormat_ = HevcOutputFormat::Nv12;
    uint32_t picturesDecoded_ = 0;
    uint32_t framesOutput_ = 0;
    SlotState slots_[HevcParser::kMaxDpbSlots];
    struct TargetEntry {
        Transport::Buffer buffer{};
        Surface surface{};
    };
    std::vector<TargetEntry> freeTargets_;
    std::vector<TargetEntry> freeDpbs_;
    Transport::Buffer bitstreamBuf_{};
    std::vector<uint8_t> pendingAuBytes_;
    std::vector<DecodedFrame> reorderQueue_;
    std::deque<DecodedFrame> readyFrames_;
};

} // namespace phx_vcn
