#ifndef PHX_OPTIONAL_ENGINE_MODEL_H
#define PHX_OPTIONAL_ENGINE_MODEL_H

#include <stdint.h>
#include <string.h>

enum class PhxOptionalEngineState : uint8_t { Off, FirmwareReady, Running, Faulted };
enum class PhxMediaCodec : uint8_t { H264, HEVC, AV1 };
enum class PhxEngineResult : uint8_t { None, InvalidState, FirmwareMismatch, UnsupportedCodec, BadSurface,
                                      NoMemory, Timeout, Busy };

struct PhxFirmwareIdentity {
    uint32_t version{0};
    uint64_t expectedBytes{0}, actualBytes{0};
    uint8_t expectedSha256[32]{};
    uint8_t actualSha256[32]{};
};

inline bool phxFirmwareIdentityValid(const PhxFirmwareIdentity &fw) {
    return fw.version && fw.expectedBytes && fw.expectedBytes == fw.actualBytes &&
           memcmp(fw.expectedSha256, fw.actualSha256, sizeof(fw.expectedSha256)) == 0;
}

class PhxVcnModel {
public:
    PhxOptionalEngineState state() const { return state_; }
    uint64_t submitted() const { return submitted_; }
    uint64_t retired() const { return retired_; }
    PhxEngineResult loadFirmware(const PhxFirmwareIdentity &fw, bool coreReady, bool timeout) {
        if (state_ != PhxOptionalEngineState::Off) return PhxEngineResult::InvalidState;
        if (!coreReady) return PhxEngineResult::Busy;
        if (!phxFirmwareIdentityValid(fw)) { state_ = PhxOptionalEngineState::Faulted; return PhxEngineResult::FirmwareMismatch; }
        state_ = PhxOptionalEngineState::FirmwareReady;
        if (timeout) { state_ = PhxOptionalEngineState::Faulted; return PhxEngineResult::Timeout; }
        state_ = PhxOptionalEngineState::Running;
        return PhxEngineResult::None;
    }
    PhxEngineResult decode(PhxMediaCodec codec, uint64_t inputBytes, uint32_t width, uint32_t height,
                           uint64_t outputBytes, bool allocationSucceeded, bool fenceSignals) {
        if (state_ != PhxOptionalEngineState::Running) return PhxEngineResult::InvalidState;
        if (codec != PhxMediaCodec::H264) return PhxEngineResult::UnsupportedCodec;
        if (!inputBytes || !width || !height || (width & 1u) || (height & 1u) ||
            width > UINT64_MAX / height)
            return PhxEngineResult::BadSurface;
        const uint64_t pixels = (uint64_t)width * height;
        if (pixels > UINT64_MAX - pixels / 2 || outputBytes < pixels + pixels / 2)
            return PhxEngineResult::BadSurface;
        if (!allocationSucceeded) return PhxEngineResult::NoMemory;
        if (submitted_ == UINT64_MAX) return PhxEngineResult::InvalidState;
        ++submitted_;
        if (!fenceSignals) { state_ = PhxOptionalEngineState::Faulted; return PhxEngineResult::Timeout; }
        retired_ = submitted_;
        return PhxEngineResult::None;
    }
private:
    PhxOptionalEngineState state_{PhxOptionalEngineState::Off};
    uint64_t submitted_{0}, retired_{0};
};

class PhxDmubModel {
public:
    PhxOptionalEngineState state() const { return state_; }
    PhxEngineResult start(const PhxFirmwareIdentity &fw, bool timeout) {
        if (state_ != PhxOptionalEngineState::Off) return PhxEngineResult::InvalidState;
        if (!phxFirmwareIdentityValid(fw)) { state_ = PhxOptionalEngineState::Faulted; return PhxEngineResult::FirmwareMismatch; }
        state_ = PhxOptionalEngineState::FirmwareReady;
        if (timeout) { state_ = PhxOptionalEngineState::Faulted; return PhxEngineResult::Timeout; }
        state_ = PhxOptionalEngineState::Running;
        return PhxEngineResult::None;
    }
    PhxEngineResult command(uint32_t commandId, bool queuesDrained, bool dcnIdle, bool acknowledged) {
        if (state_ != PhxOptionalEngineState::Running) return PhxEngineResult::InvalidState;
        if (!commandId) return PhxEngineResult::InvalidState;
        if (!queuesDrained || !dcnIdle) return PhxEngineResult::Busy;
        if (!acknowledged) {
            state_ = PhxOptionalEngineState::Faulted; // command outcome is unknown; do not accept more DMUB work
            return PhxEngineResult::Timeout;
        }
        return PhxEngineResult::None;
    }
private:
    PhxOptionalEngineState state_{PhxOptionalEngineState::Off};
};

#endif
