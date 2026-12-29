#ifndef PHX_DISPLAY_MODEL_H
#define PHX_DISPLAY_MODEL_H

#include <stdint.h>
#include "PhxPresent.h"

struct PhxDisplayMode {
    uint32_t width{0}, height{0}, totalWidth{0}, totalHeight{0}, pixelClockKHz{0};
    uint32_t refreshMilliHz{0};
};
enum class PhxBacklightKind : uint8_t { None, OledAux, Dpcd, Pwm };
enum class PhxDisplayPower : uint8_t { Off, Standby, On, SelfRefresh };
enum class PhxDisplayError : uint8_t { None, InvalidEdid, InvalidMode, UnsupportedMode, UnsupportedColor,
                                        UnsupportedBacklight, InvalidCursor, Busy, Timeout, StaleGeneration, StaleSequence };

struct PhxDisplayCaps {
    PhxDisplayMode modes[8]{};
    uint8_t modeCount{0}, externalConnectorCount{0};
    uint8_t dpcdRevision{0}, maxLaneCount{0};
    uint16_t maxLinkRateMbps{0};
    uint32_t physicalWidthMm{0}, physicalHeightMm{0};
    PhxBacklightKind backlight{PhxBacklightKind::None};
    bool enhancedFraming{false}, tps3{false}, tps4{false};
    bool cursor{false}, hdr10{false}, displayP3{false}, nv12{false}, p010{false}, vblank{false}, psr{false};
};

inline bool phxDisplayModeValid(const PhxDisplayMode &m) {
    if (!m.width || !m.height || m.width > m.totalWidth || m.height > m.totalHeight || !m.pixelClockKHz)
        return false;
    const uint64_t denom = (uint64_t)m.totalWidth * m.totalHeight;
    if (!denom) return false;
    const uint64_t calculated = ((uint64_t)m.pixelClockKHz * 1000000ull) / denom;
    const uint64_t delta = calculated > m.refreshMilliHz ? calculated - m.refreshMilliHz : m.refreshMilliHz - calculated;
    return calculated >= 24000 && calculated <= 240000 && m.refreshMilliHz >= 24000 && m.refreshMilliHz <= 240000 &&
           delta <= 1000;
}

class PhxDisplayModel {
public:
    explicit PhxDisplayModel(const PhxDisplayCaps &caps) : caps_(caps) {}
    PhxDisplayPower power() const { return power_; }
    uint64_t generation() const { return generation_; }
    uint64_t vblank() const { return vblank_; }
    uint16_t backlight() const { return backlight_; }
    uint8_t modeIndex() const { return modeIndex_; }
    bool psrActive() const { return power_ == PhxDisplayPower::SelfRefresh; }
    bool fallbackActive() const { return fallback_; }

    PhxDisplayError probe(bool edidValid, bool auxResponsive, bool firmwareFallbackAvailable) {
        // A re-probe cannot discard an in-flight flip: its hardware outcome still owns the pending buffer.
        if (flipPending_) return PhxDisplayError::Busy;
        probed_ = false;
        fallback_ = false;
        if ((!edidValid || !auxResponsive) && !firmwareFallbackAvailable) return PhxDisplayError::InvalidEdid;
        if (!edidValid || !auxResponsive) fallback_ = true;
        if (!caps_.modeCount || caps_.modeCount > 8) return PhxDisplayError::InvalidEdid;
        for (unsigned i = 0; i < caps_.modeCount; i++)
            if (!phxDisplayModeValid(caps_.modes[i])) return PhxDisplayError::InvalidMode;
        modeIndex_ = 0;
        vblank_ = 0;
        probed_ = true;
        return PhxDisplayError::None;
    }

    PhxDisplayError setMode(unsigned index, bool queuesDrained, bool backendAck=true) {
        if (!probed_ || index >= caps_.modeCount || !phxDisplayModeValid(caps_.modes[index]))
            return PhxDisplayError::InvalidMode;
        if (!queuesDrained || flipPending_) return PhxDisplayError::Busy;
        if (power_ == PhxDisplayPower::Off) return PhxDisplayError::Busy;
        if (!backendAck) return PhxDisplayError::Timeout;
        if (generation_ == UINT64_MAX) return PhxDisplayError::StaleGeneration;
        modeIndex_ = (uint8_t)index;
        ++generation_;
        vblank_ = 0;
        return PhxDisplayError::None;
    }

    PhxDisplayError setColor(PhxPixelFormat format, PhxColorSpace color) const {
        if (color > PhxColorSpace::Rec2020PQ) return PhxDisplayError::UnsupportedColor;
        if (format > PhxPixelFormat::Unknown || format == PhxPixelFormat::Unknown)
            return PhxDisplayError::UnsupportedColor;
        if (format == PhxPixelFormat::NV12 && !caps_.nv12) return PhxDisplayError::UnsupportedColor;
        if (format == PhxPixelFormat::P010 && !caps_.p010) return PhxDisplayError::UnsupportedColor;
        if (color == PhxColorSpace::Rec2020PQ &&
            !((format == PhxPixelFormat::RGB10A2 || format == PhxPixelFormat::P010) && caps_.hdr10))
            return PhxDisplayError::UnsupportedColor;
        if (color == PhxColorSpace::DisplayP3 && !caps_.displayP3) return PhxDisplayError::UnsupportedColor;
        return PhxDisplayError::None;
    }

    PhxDisplayError setBacklight(uint32_t level) {
        if (caps_.backlight == PhxBacklightKind::None) return PhxDisplayError::UnsupportedBacklight;
        backlight_ = (uint16_t)(level > 1000 ? 1000 : level);
        return PhxDisplayError::None;
    }

    PhxDisplayError setCursor(uint32_t width, uint32_t height, uint64_t bytes, bool argbPremultiplied) const {
        if (!caps_.cursor || !argbPremultiplied || !width || !height || width > 256 || height > 256 ||
            (uint64_t)width * 4 > UINT64_MAX / height || (uint64_t)width * height * 4 > bytes)
            return PhxDisplayError::InvalidCursor;
        return PhxDisplayError::None;
    }

    PhxDisplayError setPower(PhxDisplayPower target, bool queuesDrained, bool backendAck) {
        if (target > PhxDisplayPower::SelfRefresh) return PhxDisplayError::InvalidMode;
        if (power_ == PhxDisplayPower::SelfRefresh && target != PhxDisplayPower::SelfRefresh)
            return PhxDisplayError::InvalidMode; // leave PSR only through the firmware-acknowledged exit path
        if (flipPending_) return PhxDisplayError::Busy;
        if (!queuesDrained) return PhxDisplayError::Busy;
        if (!backendAck) return PhxDisplayError::Timeout;
        if (target == PhxDisplayPower::On && power_ != PhxDisplayPower::On) {
            if (generation_ == UINT64_MAX) return PhxDisplayError::StaleGeneration;
            ++generation_;
        }
        if (target == PhxDisplayPower::SelfRefresh) return PhxDisplayError::UnsupportedMode; // enterPsr checks DMUB/DCN drain explicitly
        power_ = target;
        return PhxDisplayError::None;
    }

    PhxDisplayError enterPsr(bool queuesDrained, bool dcnIdle, bool firmwareAck) {
        if (!caps_.psr) return PhxDisplayError::UnsupportedMode;
        if (power_ != PhxDisplayPower::On) return PhxDisplayError::InvalidMode;
        if (!queuesDrained || !dcnIdle || flipPending_) return PhxDisplayError::Busy;
        if (!firmwareAck) return PhxDisplayError::Timeout;
        power_ = PhxDisplayPower::SelfRefresh;
        return PhxDisplayError::None;
    }
    PhxDisplayError exitPsr(bool firmwareAck) {
        if (power_ != PhxDisplayPower::SelfRefresh) return PhxDisplayError::InvalidMode;
        if (!firmwareAck) { fallback_ = true; return PhxDisplayError::Timeout; }
        if (generation_ == UINT64_MAX) return PhxDisplayError::StaleGeneration;
        power_ = PhxDisplayPower::On;
        fallback_ = false;
        ++generation_;
        return PhxDisplayError::None;
    }

    PhxDisplayError abortFlip(bool noLatchProven) {
        if (!flipPending_) return PhxDisplayError::InvalidMode;
        fallback_ = true;
        if (!noLatchProven) return PhxDisplayError::Timeout; // retain ownership until hardware outcome is known
        if (generation_ == UINT64_MAX) return PhxDisplayError::StaleGeneration;
        flipPending_ = false;
        pendingBuffer_ = pendingSequence_ = targetVblank_ = 0;
        ++generation_;
        return PhxDisplayError::None;
    }

    PhxDisplayError queueFlip(unsigned buffer, uint64_t sequence, uint64_t generation, uint64_t targetVblank) {
        if (!probed_) return PhxDisplayError::InvalidMode;
        if (generation != generation_) return PhxDisplayError::StaleGeneration;
        if (power_ != PhxDisplayPower::On || !caps_.vblank) return PhxDisplayError::Busy;
        if (flipPending_) return PhxDisplayError::Busy;
        if (!sequence || targetVblank <= vblank_) return PhxDisplayError::InvalidMode;
        if (sequence <= lastFlipSequence_) return PhxDisplayError::StaleSequence;
        pendingBuffer_ = buffer;
        pendingSequence_ = sequence;
        targetVblank_ = targetVblank;
        flipPending_ = true;
        lastFlipSequence_ = sequence;
        return PhxDisplayError::None;
    }
    bool tickVblank(uint64_t *latchedBuffer, uint64_t *latchedSequence) {
        if (power_ != PhxDisplayPower::On || !caps_.vblank) return false;
        if (vblank_ == UINT64_MAX) return false;
        ++vblank_;
        if (!flipPending_ || vblank_ < targetVblank_) return false;
        if (latchedBuffer) *latchedBuffer = pendingBuffer_;
        if (latchedSequence) *latchedSequence = pendingSequence_;
        flipPending_ = false;
        return true;
    }

private:
    PhxDisplayCaps caps_;
    PhxDisplayPower power_{PhxDisplayPower::On};
    uint64_t generation_{1}, vblank_{0}, targetVblank_{0}, pendingSequence_{0}, pendingBuffer_{0}, lastFlipSequence_{0};
    uint16_t backlight_{0};
    uint8_t modeIndex_{0};
    bool probed_{false}, fallback_{false}, flipPending_{false};
};

#endif
