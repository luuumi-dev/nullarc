#include <cassert>
#include <cstdio>
#include <string>
#include "phxcommon/PhxCoreModel.h"
#include "phxcommon/PhxPresent.h"

static const PhxProfile profiles[] = {PhxProfile::Off, PhxProfile::BringupDiagnostic, PhxProfile::DisplayOnly,
                                      PhxProfile::FullAccel, PhxProfile::RecoveryFramebuffer};
static const PhxRuntimeMode modes[] = {PhxRuntimeMode::Diagnostic, PhxRuntimeMode::CpuFallback,
                                       PhxRuntimeMode::GpuCopy, PhxRuntimeMode::DirectScanout, PhxRuntimeMode::Auto};
static const char *profileName(PhxProfile p) {
    switch (p) {
    case PhxProfile::Off: return "off";
    case PhxProfile::BringupDiagnostic: return "bringup-diagnostic";
    case PhxProfile::DisplayOnly: return "display-only";
    case PhxProfile::FullAccel: return "full-accel";
    case PhxProfile::RecoveryFramebuffer: return "recovery-framebuffer";
    }
    return "invalid";
}
static const char *modeName(PhxRuntimeMode m) {
    switch (m) {
    case PhxRuntimeMode::Diagnostic: return "diagnostic";
    case PhxRuntimeMode::CpuFallback: return "cpu-fallback";
    case PhxRuntimeMode::GpuCopy: return "gpu-copy";
    case PhxRuntimeMode::DirectScanout: return "direct-scanout";
    case PhxRuntimeMode::Auto: return "auto";
    }
    return "invalid";
}
static const char *pathName(PhxPresentPath p) {
    switch (p) {
    case PhxPresentPath::Diagnostic: return "diagnostic";
    case PhxPresentPath::CpuCopy: return "cpu-fallback";
    case PhxPresentPath::GpuCopy: return "gpu-copy";
    case PhxPresentPath::DirectScanout: return "direct-scanout";
    }
    return "invalid";
}
static const char *scenarioName(unsigned s) {
    static const char *names[] = {"normal", "allocation-failure", "stalled-fence", "tlb-timeout",
                                  "stale-generation", "display-failure", "invalid-format", "no-cpu-framebuffer",
                                  "device-reset"};
    return names[s];
}

static void runRow(PhxProfile profile, PhxRuntimeMode mode, unsigned scenario, bool print) {
    const bool displayProfile = profile == PhxProfile::DisplayOnly || profile == PhxProfile::FullAccel ||
                                profile == PhxProfile::RecoveryFramebuffer;
    PhxFaultInjection faults{};
    if (scenario == 1) faults.allocationFailure = true;
    if (scenario == 2) faults.fenceStall = true;
    if (scenario == 3) faults.tlbTimeout = true;
    if (scenario == 5) faults.displayFailure = true;
    PhxCoreModel core(profile);
    const PhxModelResult started = core.start(faults);
    assert((profile == PhxProfile::Off) == (started == PhxModelResult::InvalidState));
    if (profile != PhxProfile::Off) assert(started == PhxModelResult::None);

    PhxModeEnvironment env{};
    env.displayReady = displayProfile && !(scenario == 5 && core.cpuFallback());
    env.gpuCopyReady = profile == PhxProfile::FullAccel && env.displayReady;
    env.queuesDrained = true;
    env.displayIdle = true;
    env.cpuFramebufferReady = profile != PhxProfile::Off && scenario != 7;
    const PhxModePlan plan = phxPlanMode(profile, mode, env);
    PhxModeState modeState{};
    PhxModeError commit = phxCommitMode(modeState, plan, modeState.generation, env);
    assert(commit == PhxModeError::None);
    assert(modeState.active == plan.effective);

    const char *result = "PASS";
    if (scenario == 1 || scenario == 2 || scenario == 3) {
        uint64_t sequence = 0;
        const PhxModelResult submitted = core.submit(&sequence);
        if (profile == PhxProfile::FullAccel && scenario == 1) {
            assert(submitted == PhxModelResult::NoMemory && sequence == 0 && !core.quarantined());
        } else if (profile == PhxProfile::FullAccel) {
            assert(submitted == PhxModelResult::Timeout && core.state() == PhxCoreState::Faulted && core.quarantined());
            env.faulted = true;
            env.gpuCopyReady = false;
            const PhxModePlan fallback = phxPlanMode(profile, mode, env);
            assert(mode == PhxRuntimeMode::Diagnostic ? fallback.effective == PhxPresentPath::Diagnostic :
                                                       fallback.effective == PhxPresentPath::CpuCopy);
            assert(phxCommitMode(modeState, fallback, modeState.generation, env) == PhxModeError::None);
            assert(mode == PhxRuntimeMode::Diagnostic || modeState.active == PhxPresentPath::CpuCopy);
            result = "PASS->CPU";
        } else {
            assert(submitted == PhxModelResult::InvalidState && sequence == 0);
            result = "N/A-profile-gated";
        }
    } else if (scenario == 4) {
        const PhxModeError stale = phxCommitMode(modeState, plan, modeState.generation + 1, env);
        assert(stale == PhxModeError::StaleGeneration);
    } else if (scenario == 5) {
        if (displayProfile) assert(core.cpuFallback() && core.state() == PhxCoreState::Running);
    } else if (scenario == 6) {
        PhxSurface invalid{};
        const PhxPresentDecision decision = phxChoosePresentPath(invalid, PhxPresentCaps{});
        assert(decision.error == PhxPresentError::InvalidFormat);
    } else if (scenario == 7) {
        if (mode == PhxRuntimeMode::CpuFallback || mode == PhxRuntimeMode::DirectScanout ||
            (mode == PhxRuntimeMode::Auto && profile != PhxProfile::FullAccel) ||
            (mode == PhxRuntimeMode::GpuCopy && profile != PhxProfile::FullAccel))
            assert(plan.effective == PhxPresentPath::Diagnostic);
        if (plan.effective == PhxPresentPath::CpuCopy)
            assert(phxCommitMode(modeState, plan, modeState.generation, env) == PhxModeError::PathUnavailable);
    } else if (scenario == 8) {
        if (profile != PhxProfile::FullAccel) {
            result = "N/A-profile-gated";
        } else {
            uint64_t sequence = 0;
            assert(core.submit(&sequence) == PhxModelResult::None && sequence == 1);
            assert(core.reportHang(PhxHangClass::DeviceReset) == PhxModelResult::Timeout);
            env.faulted = true;
            env.gpuCopyReady = false;
            const PhxModePlan fallback = phxPlanMode(profile, mode, env);
            assert(mode == PhxRuntimeMode::Diagnostic ? fallback.effective == PhxPresentPath::Diagnostic :
                                                       fallback.effective == PhxPresentPath::CpuCopy);
            assert(phxCommitMode(modeState, fallback, modeState.generation, env) == PhxModeError::None);

            PhxResetRecoveryProof proof{};
            assert(core.recoverAfterReset(proof) == PhxModelResult::Busy);
            proof.resetAcknowledged = proof.firmwareReady = proof.memoryReady = proof.enginesReady = true;
            proof.displayReady = proof.queuesDrained = proof.cpuFramebufferPreserved = proof.framebufferVerified = true;
            proof.invalidatedVmidsMask = PhxCoreModel::AllUserVmidsMask;
            proof.retrySequence = core.submitted() + 1;
            proof.retiredFence = proof.retrySequence;
            proof.framebufferGeneration = core.generation();
            assert(core.recoverAfterReset(proof) == PhxModelResult::None);
            assert(core.state() == PhxCoreState::Running && !core.quarantined());
            env.faulted = false;
            env.gpuCopyReady = true;
            const PhxModePlan recovered = phxPlanMode(profile, mode, env);
            assert(phxCommitMode(modeState, recovered, modeState.generation, env) == PhxModeError::None);
            result = "PASS->CPU->RECOVERED";
        }
    }

    if (print)
        std::printf("%s | %s | %s | %s | %s | %s\n", profileName(profile), modeName(mode), scenarioName(scenario),
                    result, pathName(modeState.active), plan.reason);
}

int main(int argc, char **argv) {
    const bool print = argc == 2 && std::string(argv[1]) == "--matrix";
    if (argc > 1 && !print) return 2;
    if (print) std::puts("profile | requested-mode | scenario | result | selected-path | reason");
    unsigned rows = 0;
    for (PhxProfile profile : profiles)
        for (PhxRuntimeMode mode : modes)
            for (unsigned scenario = 0; scenario < 9; ++scenario) {
                runRow(profile, mode, scenario, print);
                ++rows;
            }
    if (!print) std::printf("offline profile/mode/scenario matrix: %u rows passed\n", rows);
}
