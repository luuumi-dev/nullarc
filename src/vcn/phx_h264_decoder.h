//
//  phx_h264_decoder.h — hardware-independent end-to-end H.264 decoder over DecodeSession.
//
//  Connects H264Parser, H.264-to-VCN message/scaling-list translation (phx_h264_vcn), linear NV12
//  DPB surface ownership, Annex-B slice bitstream upload, DecodeSession submission/retirement, and
//  POC display-order reordering. Pure CPU over Transport; touches no hardware or kext.
//
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <deque>
#include <functional>
#include <vector>

#include "phx_h264_parser.h"
#include "phx_h264_vcn.h"
#include "phx_vcn_session.h"

namespace phx_vcn {

struct DecodedFrame {
    uint8_t slotIndex = 0xff;
    uint32_t bufferHandle = 0;
    Surface surface{};
    const uint8_t *cpu = nullptr;
    uint64_t bufferSize = 0;
    CropRect crop{};
    int32_t poc = 0;
    uint32_t decodeOrder = 0;
    bool idr = false;
    bool isReference = false;
};

class H264Decoder {
public:
    struct Config {
        uint32_t streamHandle = 1;
        uint32_t waitTimeoutMs = 2000;
        uint32_t dpbAlignment = 32;
        // 0 = derive from SPS max_num_ref_frames (or 0 when lowLatency is true).
        uint32_t maxReorderFrames = 0;
        bool lowLatency = false;
    };

    // Optional immediate-delivery callback. When set, each display-ordered frame is passed to the
    // callback and its slot is released as soon as the callback returns.
    using FrameCallback = std::function<void(const DecodedFrame &)>;

    H264Decoder(Transport &transport, const Config &cfg, FrameCallback onFrame = {});
    explicit H264Decoder(Transport &transport);
    ~H264Decoder();

    // Feeds one complete NAL unit (without start code or length prefix). Returns 0 or -errno.
    int feedNal(const uint8_t *nal, size_t size);

    // Feeds an Annex-B byte stream (one or many NAL units). Does not flush the final picture.
    int feedAnnexB(const uint8_t *data, size_t size);

    // Feeds length-prefixed (AVCC) NAL units (lengthSize in {1, 2, 4}). Does not flush.
    int feedLengthPrefixed(const uint8_t *data, size_t size, uint32_t lengthSize);

    // Decodes any pending picture and drains the display reorder queue. Returns 0 or -errno.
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

    int ensureSession(const H264Sps &sps);
    int acquireTargetBuffer(uint8_t slot, uint32_t codedWidth, uint32_t codedHeight);
    void recycleTargetBuffer(uint8_t slot);
    int ensureDpbBuffer(uint8_t slot, uint32_t codedWidth, uint32_t codedHeight);
    void recycleDpbBuffer(uint8_t slot);
    void reclaimInactiveDpbBuffers(const H264Picture &pic);
    int ensureBitstreamBuffer(size_t requiredBytes);
    int decodePicture(const H264Picture &pic, const std::vector<uint8_t> &auBytes);
    void appendSliceNal(const uint8_t *nal, size_t size);
    void emitFrame(const DecodedFrame &frame);
    void drainReorderAll();
    void drainReorderToWindow(uint32_t windowSize);
    void releaseOwnedBuffers();

    Transport &transport_;
    Config cfg_{};
    FrameCallback onFrame_{};
    H264Parser parser_{};
    DecodeSession session_;
    bool sessionOpen_ = false;
    bool closed_ = false;
    int fault_ = 0;
    uint32_t codedWidth_ = 0;
    uint32_t codedHeight_ = 0;
    uint32_t maxNumRef_ = 0;
    uint32_t picturesDecoded_ = 0;
    uint32_t framesOutput_ = 0;
    SlotState slots_[H264Parser::kMaxDpbSlots];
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
