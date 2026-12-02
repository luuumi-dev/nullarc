//
//  phx_video_decoder.h — unified hardware-independent video decoder facade for H.264 and HEVC
//  over DecodeSession / Transport.
//
//  Presents a single codec-agnostic interface suitable for CLI harnesses, playback tests, and a
//  future provenance-reviewed VideoToolbox provider, delegating to H264Decoder or HevcDecoder.
//  Pure CPU; touches no hardware or kext.
//
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <functional>
#include <memory>

#include "phx_h264_decoder.h"
#include "phx_hevc_decoder.h"

namespace phx_vcn {

enum class PixelFormat : uint32_t {
    Nv12,
    P010,
};

struct VideoFrame {
    DecodedFrame frame{};
    Codec codec = Codec::H264;
    PixelFormat format = PixelFormat::Nv12;
};

class VideoDecoder {
public:
    struct Config {
        Codec codec = Codec::H264;
        uint32_t streamHandle = 1;
        uint32_t waitTimeoutMs = 2000;
        // 0 = codec/bit-depth default (32 for H.264 / HEVC Main, 64 for HEVC Main10).
        uint32_t dpbAlignment = 0;
        // 0 = derive from SPS reorder limit (or 0 when lowLatency is true).
        uint32_t maxReorderFrames = 0;
        bool preferP010For10Bit = true;
        bool lowLatency = false;
    };

    using FrameCallback = std::function<void(const VideoFrame &)>;

    VideoDecoder(Transport &transport, const Config &cfg, FrameCallback onFrame = {});
    ~VideoDecoder();

    int feedNal(const uint8_t *nal, size_t size);
    int feedAnnexB(const uint8_t *data, size_t size);
    int feedLengthPrefixed(const uint8_t *data, size_t size, uint32_t lengthSize);
    int flush();
    int close();

    bool popFrame(VideoFrame &out);
    bool releaseFrame(uint8_t slotIndex);

    Codec codec() const { return cfg_.codec; }
    PixelFormat pixelFormat() const;
    bool isOpen() const;
    bool isFaulted() const;
    int fault() const;
    uint32_t picturesDecoded() const;
    uint32_t framesOutput() const;
    size_t queuedFrameCount() const;
    const SessionParams &sessionParams() const;

private:
    Config cfg_{};
    FrameCallback onFrame_{};
    std::unique_ptr<H264Decoder> h264_;
    std::unique_ptr<HevcDecoder> hevc_;
};

} // namespace phx_vcn
