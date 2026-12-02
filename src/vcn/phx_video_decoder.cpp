//
//  phx_video_decoder.cpp — unified H.264 / HEVC video decoder facade.
//
#include "phx_video_decoder.h"

#include <errno.h>
#include <utility>

namespace phx_vcn {

VideoDecoder::VideoDecoder(Transport &transport, const Config &cfg, FrameCallback onFrame)
    : cfg_(cfg), onFrame_(std::move(onFrame)) {
    if (cfg_.codec == Codec::H264) {
        H264Decoder::Config c{};
        c.streamHandle = cfg_.streamHandle;
        c.waitTimeoutMs = cfg_.waitTimeoutMs;
        c.dpbAlignment = cfg_.dpbAlignment != 0u ? cfg_.dpbAlignment : 32u;
        c.maxReorderFrames = cfg_.maxReorderFrames;
        c.lowLatency = cfg_.lowLatency;
        H264Decoder::FrameCallback cb{};
        if (onFrame_) {
            cb = [this](const DecodedFrame &f) {
                VideoFrame vf{};
                vf.frame = f;
                vf.codec = Codec::H264;
                vf.format = PixelFormat::Nv12;
                onFrame_(vf);
            };
        }
        h264_ = std::make_unique<H264Decoder>(transport, c, std::move(cb));
    } else {
        HevcDecoder::Config c{};
        c.streamHandle = cfg_.streamHandle;
        c.waitTimeoutMs = cfg_.waitTimeoutMs;
        c.dpbAlignment = cfg_.dpbAlignment;
        c.maxReorderFrames = cfg_.maxReorderFrames;
        c.preferP010For10Bit = cfg_.preferP010For10Bit;
        c.lowLatency = cfg_.lowLatency;
        HevcDecoder::FrameCallback cb{};
        if (onFrame_) {
            cb = [this](const DecodedFrame &f) {
                VideoFrame vf{};
                vf.frame = f;
                vf.codec = Codec::Hevc;
                vf.format = (hevc_ && hevc_->outputFormat() == HevcOutputFormat::P010)
                                ? PixelFormat::P010
                                : PixelFormat::Nv12;
                onFrame_(vf);
            };
        }
        hevc_ = std::make_unique<HevcDecoder>(transport, c, std::move(cb));
    }
}

VideoDecoder::~VideoDecoder() = default;

int VideoDecoder::feedNal(const uint8_t *nal, size_t size) {
    if (h264_)
        return h264_->feedNal(nal, size);
    if (hevc_)
        return hevc_->feedNal(nal, size);
    return -EINVAL;
}

int VideoDecoder::feedAnnexB(const uint8_t *data, size_t size) {
    if (h264_)
        return h264_->feedAnnexB(data, size);
    if (hevc_)
        return hevc_->feedAnnexB(data, size);
    return -EINVAL;
}

int VideoDecoder::feedLengthPrefixed(const uint8_t *data, size_t size, uint32_t lengthSize) {
    if (h264_)
        return h264_->feedLengthPrefixed(data, size, lengthSize);
    if (hevc_)
        return hevc_->feedLengthPrefixed(data, size, lengthSize);
    return -EINVAL;
}

int VideoDecoder::flush() {
    if (h264_)
        return h264_->flush();
    if (hevc_)
        return hevc_->flush();
    return -EINVAL;
}

int VideoDecoder::close() {
    if (h264_)
        return h264_->close();
    if (hevc_)
        return hevc_->close();
    return 0;
}

bool VideoDecoder::popFrame(VideoFrame &out) {
    DecodedFrame raw{};
    if (h264_) {
        if (!h264_->popFrame(raw))
            return false;
        out.frame = raw;
        out.codec = Codec::H264;
        out.format = PixelFormat::Nv12;
        return true;
    }
    if (hevc_) {
        if (!hevc_->popFrame(raw))
            return false;
        out.frame = raw;
        out.codec = Codec::Hevc;
        out.format = (hevc_->outputFormat() == HevcOutputFormat::P010)
                         ? PixelFormat::P010
                         : PixelFormat::Nv12;
        return true;
    }
    return false;
}

bool VideoDecoder::releaseFrame(uint8_t slotIndex) {
    if (h264_)
        return h264_->releaseFrame(slotIndex);
    if (hevc_)
        return hevc_->releaseFrame(slotIndex);
    return false;
}

PixelFormat VideoDecoder::pixelFormat() const {
    if (hevc_ && hevc_->outputFormat() == HevcOutputFormat::P010)
        return PixelFormat::P010;
    return PixelFormat::Nv12;
}

bool VideoDecoder::isOpen() const {
    return h264_ ? h264_->isOpen() : (hevc_ ? hevc_->isOpen() : false);
}

bool VideoDecoder::isFaulted() const {
    return h264_ ? h264_->isFaulted() : (hevc_ ? hevc_->isFaulted() : false);
}

int VideoDecoder::fault() const {
    return h264_ ? h264_->fault() : (hevc_ ? hevc_->fault() : -EINVAL);
}

uint32_t VideoDecoder::picturesDecoded() const {
    return h264_ ? h264_->picturesDecoded() : (hevc_ ? hevc_->picturesDecoded() : 0u);
}

uint32_t VideoDecoder::framesOutput() const {
    return h264_ ? h264_->framesOutput() : (hevc_ ? hevc_->framesOutput() : 0u);
}

size_t VideoDecoder::queuedFrameCount() const {
    return h264_ ? h264_->queuedFrameCount() : (hevc_ ? hevc_->queuedFrameCount() : 0u);
}

const SessionParams &VideoDecoder::sessionParams() const {
    return h264_ ? h264_->sessionParams() : hevc_->sessionParams();
}

} // namespace phx_vcn
