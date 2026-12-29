// PhxVcnEngine.h — VCN engine lifecycle state machine and fence window (780M-Audit V2).
// The state machine is hardware-agnostic and host-testable; it never releases memory on an ambiguous failure.
#pragma once
#include <stdint.h>
#include "../amd/phx_vcn_profile.h"

namespace phx {
namespace vcn {

enum class EngineState : uint8_t {
    Off, Discovered, FirmwareReady, Booting, Testing, Ready, Draining, Suspended, Faulted
};
enum class Stage : uint8_t { None, Discovery, Firmware, Boot, SelfTest, Drain, Resume };
enum class Fault : uint8_t {
    None, BadFirmware, DiscoveryFailed, BootTimeout, SelfTestFailed, DrainTimeout, PowerRefused, DeviceLost
};

inline const char *stateName(EngineState s) {
    switch (s) {
    case EngineState::Off: return "Off";
    case EngineState::Discovered: return "Discovered";
    case EngineState::FirmwareReady: return "FirmwareReady";
    case EngineState::Booting: return "Booting";
    case EngineState::Testing: return "Testing";
    case EngineState::Ready: return "Ready";
    case EngineState::Draining: return "Draining";
    case EngineState::Suspended: return "Suspended";
    case EngineState::Faulted: return "Faulted";
    }
    return "?";
}
inline const char *stageName(Stage s) {
    switch (s) {
    case Stage::None: return "None";
    case Stage::Discovery: return "Discovery";
    case Stage::Firmware: return "Firmware";
    case Stage::Boot: return "Boot";
    case Stage::SelfTest: return "SelfTest";
    case Stage::Drain: return "Drain";
    case Stage::Resume: return "Resume";
    }
    return "?";
}

// 32-bit hardware fence extended to 64 bits inside one generation (modulo compare, < half the number space in
// flight, delayed/stale samples never advance the counter, a wrap across 0xffffffff advances the upper epoch).
struct FenceExtender {
    uint32_t last32 = 0;
    uint64_t epoch = 0;
    bool valid = false;

    static bool ahead32(uint32_t a, uint32_t b) { return static_cast<int32_t>(a - b) > 0; }
    void reset() { last32 = 0; epoch = 0; valid = false; }

    // Returns true when 'hw' advanced the fence; 'out' always carries the latest accepted 64-bit value.
    bool observe(uint32_t hw, uint64_t &out) {
        if (!valid) { valid = true; last32 = hw; epoch = 0; out = hw; return true; }
        if (hw == last32) { out = epoch | last32; return true; }
        if (ahead32(hw, last32)) {
            if (hw < last32) epoch += 1ull << 32;   // crossed 0xffffffff
            last32 = hw;
            out = epoch | last32;
            return true;
        }
        // Appears behind: a stale/delayed read if less than half the space (ignore), otherwise it is a far-ahead wrap.
        const uint32_t back = last32 - hw;
        if (back >= 0x80000000u) {
            epoch += 1ull << 32;
            last32 = hw;
            out = epoch | last32;
            return true;
        }
        out = epoch | last32;
        return false;
    }

    // Less than half of the 32-bit number space may be issued but unconfirmed relative to the last completed fence.
    bool canIssue(uint32_t next, uint32_t confirmed32) const {
        return static_cast<uint32_t>(next - confirmed32) < 0x80000000u;
    }
    bool complete(uint32_t hwFence, uint32_t ticket32) const {
        return valid && static_cast<int32_t>(hwFence - ticket32) >= 0;
    }
};

struct EngineRecord {
    EngineState state = EngineState::Off;
    Stage stage = Stage::None;       // last stage reached / stage that failed
    Fault fault = Fault::None;
    uint32_t generation = 0;
    uint32_t instance = 0;
    Profile profile = Profile::Unsupported;
    uint32_t rawFirmwareVersion = 0;
    uint64_t lastFence = 0;          // last confirmed ticket fence in this generation
    bool memoryHeld = false;         // true from Discovered onward; Faulted keeps it until a proven stop
};

class Engine {
public:
    const EngineRecord &record() const { return rec_; }
    EngineState state() const { return rec_.state; }
    bool acceptsWork() const { return rec_.state == EngineState::Ready; }
    const FenceExtender &fences() const { return fence_; }

    // Off -> Discovered. Allocates a new generation and starts the fence window.
    bool discover(uint8_t instance) {
        if (rec_.state != EngineState::Off || instance != 0) return false;
        rec_.generation++;
        rec_.instance = instance;
        rec_.fault = Fault::None;
        rec_.stage = Stage::Discovery;
        rec_.memoryHeld = true;
        fence_.reset();
        rec_.lastFence = 0;
        rec_.state = EngineState::Discovered;
        return true;
    }
    bool discovered(const ProfileInfo &info) {
        if (rec_.state != EngineState::Discovered || !info.valid() || info.instance != rec_.instance) return false;
        rec_.profile = info.profile;
        rec_.stage = Stage::Discovery;
        return true;
    }
    bool firmwareReady(const PhxVcnFirmwarePlan &plan) {
        if (rec_.state != EngineState::Discovered) return false;
        if (!plan.valid) { fail(Stage::Firmware, Fault::BadFirmware); return false; }
        rec_.rawFirmwareVersion = plan.ucodeVersion;
        rec_.stage = Stage::Firmware;
        rec_.state = EngineState::FirmwareReady;
        return true;
    }
    bool beginBoot() {
        if (rec_.state != EngineState::FirmwareReady) return false;
        rec_.stage = Stage::Boot;
        rec_.state = EngineState::Booting;
        return true;
    }
    bool beginTest() {
        if (rec_.state != EngineState::Booting) return false;
        rec_.stage = Stage::SelfTest;
        rec_.state = EngineState::Testing;
        return true;
    }
    bool testPassed() {
        if (rec_.state != EngineState::Testing) return false;
        rec_.stage = Stage::SelfTest;
        rec_.state = EngineState::Ready;
        return true;
    }
    bool testFailed(Fault f) {
        if (rec_.state != EngineState::Testing) return false;
        fail(Stage::SelfTest, f);
        return true;
    }
    bool drain() {
        if (rec_.state != EngineState::Ready) return false;
        rec_.stage = Stage::Drain;
        rec_.state = EngineState::Draining;
        return true;
    }
    bool suspended() {
        if (rec_.state != EngineState::Draining) return false;
        rec_.stage = Stage::None;
        rec_.state = EngineState::Suspended;
        return true;
    }
    // Suspended -> Testing: a wake always retests before accepting work again; a new generation invalidates old tickets.
    bool resume() {
        if (rec_.state != EngineState::Suspended) return false;
        rec_.generation++;
        rec_.stage = Stage::Resume;
        fence_.reset();
        rec_.lastFence = 0;
        rec_.state = EngineState::Testing;
        return true;
    }
    void deviceLost() { fail(rec_.state == EngineState::Off ? Stage::None : rec_.stage, Fault::DeviceLost); }
    // The only way back to Off from Faulted/Suspended: the caller proved DMA stopped. Ready is never releasable.
    bool release(bool stopProven) {
        if (!stopProven) return false;
        if (rec_.state != EngineState::Faulted && rec_.state != EngineState::Suspended) return false;
        rec_.state = EngineState::Off;
        rec_.memoryHeld = false;
        rec_.profile = Profile::Unsupported;
        rec_.fault = Fault::None;
        rec_.stage = Stage::None;
        rec_.lastFence = 0;
        fence_.reset();
        return true;
    }

    // Confirms a hardware fence value against the current generation; a value from another generation or a stale
    // sample never advances lastFence.
    bool confirmFence(uint32_t hwFence, uint32_t ticketGeneration, uint64_t &outLogical) {
        if (ticketGeneration != rec_.generation) return false;
        return fence_.observe(hwFence, outLogical) && (rec_.lastFence = outLogical, true);
    }

private:
    void fail(Stage s, Fault f) {
        rec_.stage = s;
        rec_.fault = f;
        rec_.state = EngineState::Faulted;
        rec_.memoryHeld = true;   // ambiguous failure keeps the allocation until a proven stop
    }
    EngineRecord rec_;
    FenceExtender fence_;
};

} // namespace vcn
} // namespace phx
