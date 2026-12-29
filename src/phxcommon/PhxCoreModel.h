#ifndef PHX_CORE_MODEL_H
#define PHX_CORE_MODEL_H

#include "PhxMode.h"
#include <stddef.h>

enum class PhxCoreState : uint8_t { Detached, Attached, FirmwareReady, MemoryReady, EnginesReady, DisplayReady,
                                    Running, Suspended, Faulted };
enum class PhxModelResult : uint8_t { None, InvalidState, BackendFailed, NoMemory, Busy, Timeout, UnsafeRelease };
enum class PhxFaultKind : uint8_t { None, FirmwareInit, MemoryInit, EngineInit, DisplayInit, Resume,
                                    RuntimeFence, RuntimeTlb, RuntimeFirmwareLost, RuntimeDisplay, RuntimeDeviceReset };

enum class PhxHangClass : uint8_t { NoStall, QueueStalled, WaveStalled, VmTlbStalled, FirmwareLost,
                                    DisplayEngineFault, DeviceReset, Unknown };

struct PhxHangEvidence {
    bool snapshotValid{false};
    bool resetObserved{false};
    bool firmwareHeartbeatLost{false};
    bool vmFaultPending{false}, tlbInvalidateTimedOut{false};
    bool displayEngineError{false};
    bool queueHasPendingWork{false}, fenceAdvanced{false}, ringReadPointerAdvanced{false};
    bool shaderWaveActive{false};
};

// Used only after a bounded timeout snapshot. Prefer direct fault/reset evidence over an inferred queue cause.
// Progress at either CP or fence level rules out a queue/wave stall for this sample.
inline PhxHangClass phxClassifyHang(const PhxHangEvidence &e) {
    if (!e.snapshotValid) return PhxHangClass::Unknown;
    if (e.resetObserved) return PhxHangClass::DeviceReset;
    if (e.firmwareHeartbeatLost) return PhxHangClass::FirmwareLost;
    if (e.vmFaultPending || e.tlbInvalidateTimedOut) return PhxHangClass::VmTlbStalled;
    if (e.displayEngineError) return PhxHangClass::DisplayEngineFault;
    if (!e.queueHasPendingWork || e.fenceAdvanced || e.ringReadPointerAdvanced)
        return PhxHangClass::NoStall;
    if (e.shaderWaveActive) return PhxHangClass::WaveStalled;
    return PhxHangClass::QueueStalled;
}

struct PhxFaultInjection {
    bool firmwareFailure{false}, memoryFailure{false}, engineFailure{false}, displayFailure{false};
    bool allocationFailure{false}, fenceStall{false}, tlbTimeout{false}, resumeFailure{false};
};

struct PhxRecoveryProof {
    bool queuesDrained{false};
    uint32_t expectedVmidsMask{0xFF}, invalidatedVmidsMask{0};
    uint64_t retrySequence{0}, retiredFence{0}, framebufferGeneration{0};
    bool framebufferVerified{false};
};

struct PhxResetRecoveryProof {
    bool resetAcknowledged{false}, firmwareReady{false}, memoryReady{false}, enginesReady{false}, displayReady{false};
    bool queuesDrained{false}, cpuFramebufferPreserved{false}, framebufferVerified{false};
    uint32_t expectedVmidsMask{0xFF}, invalidatedVmidsMask{0};
    uint64_t retrySequence{0}, retiredFence{0}, framebufferGeneration{0};
};

struct PhxResumeProof {
    bool queuesDrained{false}, displayAcknowledged{false}, framebufferVerified{false};
};

// Deterministic host-side device model. It has no MMIO or IOKit dependency and cannot touch a physical GPU.
class PhxCoreModel {
public:
    static constexpr uint32_t AllUserVmidsMask = 0xFFu;
    explicit PhxCoreModel(PhxProfile profile=PhxProfile::FullAccel) : profile_(profile) {}
    PhxCoreState state() const { return state_; }
    uint64_t submitted() const { return submitted_; }
    uint64_t retired() const { return retired_; }
    uint64_t generation() const { return generation_; }
    bool quarantined() const { return quarantined_; }
    bool cpuFallback() const { return cpuFallback_; }
    PhxFaultKind faultKind() const { return faultKind_; }

    PhxModelResult reportHang(PhxHangClass hang) {
        if (state_ != PhxCoreState::Running) return PhxModelResult::InvalidState;
        switch (hang) {
        case PhxHangClass::QueueStalled:
        case PhxHangClass::WaveStalled: faultKind_ = PhxFaultKind::RuntimeFence; break;
        case PhxHangClass::VmTlbStalled: faultKind_ = PhxFaultKind::RuntimeTlb; break;
        case PhxHangClass::FirmwareLost: faultKind_ = PhxFaultKind::RuntimeFirmwareLost; break;
        case PhxHangClass::DisplayEngineFault: faultKind_ = PhxFaultKind::RuntimeDisplay; break;
        case PhxHangClass::DeviceReset: faultKind_ = PhxFaultKind::RuntimeDeviceReset; break;
        case PhxHangClass::NoStall:
        case PhxHangClass::Unknown: return PhxModelResult::Busy;
        }
        state_ = PhxCoreState::Faulted;
        quarantined_ = true;
        cpuFallback_ = true;
        return PhxModelResult::Timeout;
    }

    PhxModelResult start(const PhxFaultInjection &faults={}) {
        faults_ = faults;
        if (state_ != PhxCoreState::Detached || profile_ == PhxProfile::Off ||
            profile_ > PhxProfile::RecoveryFramebuffer)
            return PhxModelResult::InvalidState;
        state_ = PhxCoreState::Attached;
        if (!advance(PhxCoreState::FirmwareReady, faults_.firmwareFailure)) return PhxModelResult::BackendFailed;
        if (!advance(PhxCoreState::MemoryReady, faults_.memoryFailure)) return PhxModelResult::BackendFailed;
        if (profile_ == PhxProfile::RecoveryFramebuffer || profile_ == PhxProfile::DisplayOnly) {
            if (!advance(PhxCoreState::DisplayReady, faults_.displayFailure)) {
                cpuFallback_ = true;
                state_ = PhxCoreState::Running;
                return PhxModelResult::None;
            }
            state_ = PhxCoreState::Running;
            if (profile_ == PhxProfile::DisplayOnly) cpuFallback_ = true;
            return PhxModelResult::None;
        }
        if (!advance(PhxCoreState::EnginesReady, faults_.engineFailure)) return PhxModelResult::BackendFailed;
        if (profile_ == PhxProfile::BringupDiagnostic) return PhxModelResult::None;
        if (!advance(PhxCoreState::DisplayReady, faults_.displayFailure)) {
            // Display failure preserves the firmware framebuffer and keeps GPU clients out.
            cpuFallback_ = true;
            state_ = PhxCoreState::Running;
            return PhxModelResult::None;
        }
        state_ = PhxCoreState::Running;
        return PhxModelResult::None;
    }

    PhxModelResult submit(uint64_t *sequence) {
        if (!sequence || state_ != PhxCoreState::Running || quarantined_ || profile_ != PhxProfile::FullAccel)
            return PhxModelResult::InvalidState;
        if (faults_.allocationFailure) return PhxModelResult::NoMemory;
        if (submitted_ == UINT64_MAX) return PhxModelResult::InvalidState;
        *sequence = ++submitted_;
        if (faults_.fenceStall || faults_.tlbTimeout) {
            state_ = PhxCoreState::Faulted;
            faultKind_ = faults_.tlbTimeout ? PhxFaultKind::RuntimeTlb : PhxFaultKind::RuntimeFence;
            quarantined_ = true;
            cpuFallback_ = true;
            return PhxModelResult::Timeout;
        }
        return PhxModelResult::None;
    }

    bool signalFence(uint64_t sequence) {
        if (state_ != PhxCoreState::Running || !sequence || sequence > submitted_ || sequence < retired_) return false;
        retired_ = sequence;
        return true;
    }

    PhxModelResult releaseResource(uint64_t sequence, uint64_t generation) {
        if (state_ == PhxCoreState::Faulted || quarantined_ || generation != generation_ || sequence > retired_) {
            quarantined_ = true;
            state_ = PhxCoreState::Faulted;
            cpuFallback_ = true;
            return PhxModelResult::UnsafeRelease;
        }
        return PhxModelResult::None;
    }

    PhxModelResult suspend() {
        if (state_ != PhxCoreState::Running) return PhxModelResult::InvalidState;
        if (quarantined_ || retired_ != submitted_) return PhxModelResult::Busy;
        state_ = PhxCoreState::Suspended;
        return PhxModelResult::None;
    }

    PhxModelResult resume(const PhxResumeProof &proof) {
        if (state_ != PhxCoreState::Suspended) return PhxModelResult::InvalidState;
        if (!proof.queuesDrained || !proof.displayAcknowledged || !proof.framebufferVerified)
            return PhxModelResult::Busy;
        if (faults_.resumeFailure) {
            state_ = PhxCoreState::Faulted;
            faultKind_ = PhxFaultKind::Resume;
            quarantined_ = true;
            cpuFallback_ = true;
            return PhxModelResult::BackendFailed;
        }
        if (generation_ == UINT64_MAX) return PhxModelResult::InvalidState;
        ++generation_;
        state_ = PhxCoreState::Running;
        return PhxModelResult::None;
    }

    // Recovery requires every proof point. A successful invalidate alone never clears the fault latch.
    PhxModelResult recover(const PhxRecoveryProof &proof) {
        if (state_ != PhxCoreState::Faulted ||
            (faultKind_ != PhxFaultKind::RuntimeFence && faultKind_ != PhxFaultKind::RuntimeTlb))
            return PhxModelResult::InvalidState;
        if (!proof.queuesDrained || proof.expectedVmidsMask != AllUserVmidsMask ||
            (proof.invalidatedVmidsMask & AllUserVmidsMask) != AllUserVmidsMask ||
            !proof.framebufferVerified || proof.framebufferGeneration != generation_ ||
            submitted_ == UINT64_MAX || proof.retrySequence != submitted_ + 1 ||
            proof.retiredFence != proof.retrySequence)
            return PhxModelResult::Busy;
        if (generation_ == UINT64_MAX) return PhxModelResult::InvalidState;
        ++generation_;
        submitted_ = proof.retrySequence;
        retired_ = proof.retiredFence;
        quarantined_ = false;
        faults_.fenceStall = faults_.tlbTimeout = false;
        faultKind_ = PhxFaultKind::None;
        state_ = PhxCoreState::Running;
        return PhxModelResult::None;
    }

    // A device-reset recovery is deliberately stricter than queue recovery. Every stage must be re-established,
    // the old mappings invalidated, a CPU framebuffer retained, and one post-reset submission/fence verified.
    PhxModelResult recoverAfterReset(const PhxResetRecoveryProof &proof) {
        if (state_ != PhxCoreState::Faulted || faultKind_ != PhxFaultKind::RuntimeDeviceReset ||
            profile_ != PhxProfile::FullAccel)
            return PhxModelResult::InvalidState;
        if (!proof.resetAcknowledged || !proof.firmwareReady || !proof.memoryReady || !proof.enginesReady ||
            !proof.displayReady || !proof.queuesDrained || !proof.cpuFramebufferPreserved ||
            !proof.framebufferVerified || proof.expectedVmidsMask != AllUserVmidsMask ||
            (proof.invalidatedVmidsMask & AllUserVmidsMask) != AllUserVmidsMask ||
            proof.framebufferGeneration != generation_ || submitted_ == UINT64_MAX ||
            proof.retrySequence != submitted_ + 1 || proof.retiredFence != proof.retrySequence)
            return PhxModelResult::Busy;
        if (generation_ == UINT64_MAX) return PhxModelResult::InvalidState;
        ++generation_;
        submitted_ = proof.retrySequence;
        retired_ = proof.retiredFence;
        quarantined_ = false;
        faultKind_ = PhxFaultKind::None;
        cpuFallback_ = false;
        state_ = PhxCoreState::Running;
        return PhxModelResult::None;
    }

private:
    bool advance(PhxCoreState next, bool failed) {
        if (failed) {
            state_ = PhxCoreState::Faulted;
            faultKind_ = next == PhxCoreState::FirmwareReady ? PhxFaultKind::FirmwareInit :
                         next == PhxCoreState::MemoryReady ? PhxFaultKind::MemoryInit :
                         next == PhxCoreState::DisplayReady ? PhxFaultKind::DisplayInit : PhxFaultKind::EngineInit;
            cpuFallback_ = true;
            return false;
        }
        state_ = next;
        return true;
    }
    PhxProfile profile_;
    PhxCoreState state_{PhxCoreState::Detached};
    PhxFaultInjection faults_{};
    uint64_t submitted_{0}, retired_{0}, generation_{1};
    bool quarantined_{false}, cpuFallback_{false};
    PhxFaultKind faultKind_{PhxFaultKind::None};
};

// IP dependency graph of the bring-up that this branch actually runs. `requires` is the set of blocks that must already
// be up in the full.sh / phxboot sequence (bringup5 -> gart -> mes -> kiqsched -> claim -> panel -> accelerator);
// `source` names the function or step that establishes the edge. The table is written in dependency order and
// phxIpOrderValid() re-checks that property, so a reordering of the sequence cannot silently break the model.
enum class PhxIpBlock : uint8_t { Pci, Psp, Gmc, Mes, Rings, Dcn, Accel };
enum : uint32_t { PhxIpNone = 0 };

inline uint32_t phxIpMask(PhxIpBlock block) { return 1u << static_cast<unsigned>(block); }

struct PhxIpNode {
    PhxIpBlock block;
    uint32_t requires;
    PhxCoreState readyAt;
    const char *source;
};

inline const PhxIpNode *phxIpGraph(size_t *count) {
    static const PhxIpNode nodes[] = {
        { PhxIpBlock::Pci, PhxIpNone, PhxCoreState::Attached,
          "PhxBringup::start: provider match, BAR0/BAR5 mapping" },
        { PhxIpBlock::Psp, phxIpMask(PhxIpBlock::Pci), PhxCoreState::FirmwareReady,
          "bringup5: readFbLayout, pspRing, SETUP_TMR (fwStage/loadIpFw 104/105)" },
        { PhxIpBlock::Gmc, phxIpMask(PhxIpBlock::Psp), PhxCoreState::MemoryReady,
          "mesboot gart: GART aperture, VM L2, invalidation, SH_MEM" },
        { PhxIpBlock::Mes, phxIpMask(PhxIpBlock::Gmc), PhxCoreState::EnginesReady,
          "mesboot mes: MES pipe reset and startup" },
        { PhxIpBlock::Rings, phxIpMask(PhxIpBlock::Mes), PhxCoreState::EnginesReady,
          "mesboot kiqsched: ADD_QUEUE compute/gfx, adoptQueue" },
        { PhxIpBlock::Dcn, phxIpMask(PhxIpBlock::Rings), PhxCoreState::DisplayReady,
          "PhxFB::start: panel published on the adopted pipe" },
        { PhxIpBlock::Accel, phxIpMask(PhxIpBlock::Dcn), PhxCoreState::Running,
          "NVAccel::start after claim: registerService, carriers" },
    };
    if (count) *count = sizeof(nodes) / sizeof(nodes[0]);
    return nodes;
}

inline bool phxIpOrderValid() {
    size_t n = 0;
    const PhxIpNode *nodes = phxIpGraph(&n);
    uint32_t seen = 0;
    for (size_t i = 0; i < n; i++) {
        if (nodes[i].requires & ~seen) return false;
        seen |= phxIpMask(nodes[i].block);
    }
    return true;
}

inline bool phxIpReadyFor(PhxIpBlock block, uint32_t readyMask) {
    size_t n = 0;
    const PhxIpNode *nodes = phxIpGraph(&n);
    for (size_t i = 0; i < n; i++) {
        if (nodes[i].block != block) continue;
        if (nodes[i].requires & ~readyMask) return false;
        // Readiness is transitive: a missing lower block keeps every dependent block down as well.
        for (size_t j = 0; j < n; j++)
            if ((nodes[i].requires & phxIpMask(nodes[j].block)) && !phxIpReadyFor(nodes[j].block, readyMask))
                return false;
        return true;
    }
    return false;
}

// Per-stage budget, fail-safe state and diagnostics for every block of the graph. The numbers are the ones the branch
// already enforces, not new policy: pspWaitTos(2000) in the PSP ring, the 240 s GPU reset watchdog in full.sh, the
// 90 x 1 s wait_fb and the 20 x 1 s claim loop in phxboot. Pci has no explicit budget (the provider match is immediate).
struct PhxStagePolicy {
    PhxIpBlock block;
    uint32_t timeoutMs;
    bool keepsFramebuffer;
    const char *diagnostic;
};

inline const PhxStagePolicy *phxStagePolicies(size_t *count) {
    static const PhxStagePolicy policies[] = {
        { PhxIpBlock::Pci,   0,      true,  "no explicit budget: provider match at attach" },
        { PhxIpBlock::Psp,   2000,   true,  "pspWaitTos(2000) in pspRing/pspCtl" },
        { PhxIpBlock::Gmc,   240000, true,  "full.sh GPU reset watchdog (240 s)" },
        { PhxIpBlock::Mes,   240000, true,  "full.sh GPU reset watchdog (240 s)" },
        { PhxIpBlock::Rings, 240000, true,  "full.sh GPU reset watchdog (240 s)" },
        { PhxIpBlock::Dcn,   90000,  true,  "phxboot wait_fb: 90 x 1 s" },
        { PhxIpBlock::Accel, 20000,  true,  "phxboot claim loop: 20 x 1 s" },
    };
    if (count) *count = sizeof(policies) / sizeof(policies[0]);
    return policies;
}

inline const PhxStagePolicy *phxStagePolicy(PhxIpBlock block) {
    size_t n = 0;
    const PhxStagePolicy *policies = phxStagePolicies(&n);
    for (size_t i = 0; i < n; i++)
        if (policies[i].block == block) return &policies[i];
    return nullptr;
}

// A stage timer never releases a block that is already up: on expiry the device lands in the highest ready state and a
// working framebuffer keeps scanning out, so an accelerator timeout degrades to display-only instead of a reboot.
struct PhxStageTimer {
    PhxIpBlock block{PhxIpBlock::Pci};
    uint64_t startedMs{0};
    bool armed{false};

    bool arm(PhxIpBlock next, uint64_t nowMs) {
        const PhxStagePolicy *policy = phxStagePolicy(next);
        if (!policy || !policy->timeoutMs) return false;
        block = next;
        startedMs = nowMs;
        armed = true;
        return true;
    }

    bool expired(uint64_t nowMs) const {
        const PhxStagePolicy *policy = phxStagePolicy(block);
        return armed && policy && policy->timeoutMs && nowMs - startedMs >= policy->timeoutMs;
    }

    PhxModelResult expire(uint32_t readyMask, PhxCoreState *stateOut) const {
        const PhxStagePolicy *policy = phxStagePolicy(block);
        if (!armed || !policy || !policy->timeoutMs || !stateOut) return PhxModelResult::InvalidState;
        if (readyMask & phxIpMask(PhxIpBlock::Dcn)) *stateOut = PhxCoreState::DisplayReady;
        else if (readyMask & phxIpMask(PhxIpBlock::Rings)) *stateOut = PhxCoreState::EnginesReady;
        else if (readyMask & phxIpMask(PhxIpBlock::Gmc)) *stateOut = PhxCoreState::MemoryReady;
        else if (readyMask & phxIpMask(PhxIpBlock::Psp)) *stateOut = PhxCoreState::FirmwareReady;
        else if (readyMask & phxIpMask(PhxIpBlock::Pci)) *stateOut = PhxCoreState::Attached;
        else *stateOut = PhxCoreState::Detached;
        return PhxModelResult::Timeout;
    }
};

#endif
