#ifndef PHX_COLOR_PIPELINE_H
#define PHX_COLOR_PIPELINE_H

#include <stdint.h>
#include "PhxPresent.h"

// Offline model of the DCN colour pipeline: gamma ramp, colour-space conversion matrix, gamut and output depth. The
// contract is deliberately small: a change is rejected while a flip is in flight, a feature the panel/frontend does not
// advertise is rejected instead of silently ignored, and a 10-bit pixel format requires a 10-bit output depth.
enum class PhxGamut : uint8_t { SRGB, DisplayP3, Rec2020 };
enum class PhxColorError : uint8_t { None, Unsupported, InvalidRamp, InvalidMatrix, Busy, InvalidDepth };

struct PhxColorPipelineCaps {
    bool gamma{false}, csc{false}, p3{false}, rec2020{false}, tenBit{false};
    uint16_t maxRampEntries{1024};
};

class PhxColorPipeline {
public:
    static constexpr unsigned RampCapacity = 1024;

    explicit PhxColorPipeline(const PhxColorPipelineCaps &caps) : caps_(caps) {}

    PhxColorError setGamma(const uint16_t *ramp, unsigned entries, bool flipPending) {
        if (!caps_.gamma || !ramp || entries > caps_.maxRampEntries ||
            (entries != 256 && entries != 1024)) return PhxColorError::Unsupported;
        if (flipPending) return PhxColorError::Busy;
        for (unsigned i = 0; i < entries; i++) ramp_[i] = ramp[i];
        rampEntries_ = entries;
        gammaSet_ = true;
        return PhxColorError::None;
    }

    PhxColorError setCsc(const int32_t matrix[9], bool flipPending) {
        if (!caps_.csc || !matrix) return PhxColorError::Unsupported;
        if (flipPending) return PhxColorError::Busy;
        // Reject a degenerate matrix (all-zero row/column) instead of programming an unreadable picture.
        for (unsigned row = 0; row < 3; row++) {
            int64_t sum = 0;
            for (unsigned col = 0; col < 3; col++) sum += matrix[row * 3 + col];
            if (sum == 0) return PhxColorError::InvalidMatrix;
        }
        for (unsigned i = 0; i < 9; i++) csc_[i] = matrix[i];
        cscSet_ = true;
        return PhxColorError::None;
    }

    PhxColorError setGamut(PhxGamut gamut) {
        if (gamut == PhxGamut::DisplayP3 && !caps_.p3) return PhxColorError::Unsupported;
        if (gamut == PhxGamut::Rec2020 && !caps_.rec2020) return PhxColorError::Unsupported;
        gamut_ = gamut;
        return PhxColorError::None;
    }

    PhxColorError setDepth(unsigned bits) {
        if (bits != 8 && bits != 10) return PhxColorError::InvalidDepth;
        if (bits == 10 && !caps_.tenBit) return PhxColorError::Unsupported;
        depth_ = bits;
        return PhxColorError::None;
    }

    // The pixel format and the programmed depth must agree: RGB10A2/P010 on an 8-bit pipe (or BGRA8 on a 10-bit pipe
    // with HDR content) is a mode mismatch, not a silent truncation.
    PhxColorError verify(PhxPixelFormat format) const {
        const bool wideFormat = format == PhxPixelFormat::RGB10A2 || format == PhxPixelFormat::P010;
        if (wideFormat && depth_ != 10) return PhxColorError::InvalidDepth;
        if (!wideFormat && depth_ == 10 && gamut_ == PhxGamut::Rec2020) return PhxColorError::InvalidDepth;
        return PhxColorError::None;
    }

    bool gammaSet() const { return gammaSet_; }
    unsigned rampEntries() const { return rampEntries_; }
    uint16_t rampAt(unsigned i) const { return i < rampEntries_ ? ramp_[i] : 0; }
    bool cscSet() const { return cscSet_; }
    int32_t cscAt(unsigned i) const { return i < 9 ? csc_[i] : 0; }
    PhxGamut gamut() const { return gamut_; }
    unsigned depth() const { return depth_; }

private:
    PhxColorPipelineCaps caps_{};
    uint16_t ramp_[RampCapacity]{};
    unsigned rampEntries_{0};
    bool gammaSet_{false};
    int32_t csc_[9]{};
    bool cscSet_{false};
    PhxGamut gamut_{PhxGamut::SRGB};
    unsigned depth_{8};
};

#endif
