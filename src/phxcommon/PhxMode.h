#ifndef PHX_MODE_H
#define PHX_MODE_H

#include <stdint.h>

enum class PhxProfile : uint8_t { Off, BringupDiagnostic, DisplayOnly, FullAccel, RecoveryFramebuffer };
enum class PhxRuntimeMode : uint8_t { Diagnostic, CpuFallback, GpuCopy, DirectScanout, Auto };
enum class PhxPresentPath : uint8_t { Diagnostic, CpuCopy, GpuCopy, DirectScanout };
enum class PhxModeError : uint8_t { None, QueuesBusy, DisplayBusy, StaleGeneration, DeviceFaulted,
                                    InvalidPlan, PathUnavailable };

struct PhxModeEnvironment {
    bool displayReady{false};
    bool gpuCopyReady{false};
    bool directScanoutReady{false};
    bool queuesDrained{false};
    bool displayIdle{false};
    bool faulted{false};
    bool cpuFramebufferReady{false};
};

struct PhxModePlan {
    PhxRuntimeMode requested{PhxRuntimeMode::Auto};
    PhxPresentPath effective{PhxPresentPath::Diagnostic};
    bool fallback{false};
    const char *reason{"no usable display backend"};
};

struct PhxModeState {
    PhxPresentPath active{PhxPresentPath::Diagnostic};
    uint64_t generation{1};
};

inline PhxModePlan phxPlanMode(PhxProfile profile, PhxRuntimeMode requested, const PhxModeEnvironment &env) {
    PhxModePlan plan{requested, PhxPresentPath::Diagnostic, false, "diagnostic profile"};
    if (profile > PhxProfile::RecoveryFramebuffer || requested > PhxRuntimeMode::Auto) {
        plan.fallback = true;
        plan.reason = "invalid profile or mode; diagnostic selected";
        return plan;
    }
    if (profile == PhxProfile::Off || profile == PhxProfile::BringupDiagnostic)
        return plan;
    if (env.faulted) {
        if (env.cpuFramebufferReady && requested != PhxRuntimeMode::Diagnostic) {
            plan.effective = PhxPresentPath::CpuCopy;
            plan.fallback = true;
            plan.reason = "GPU faulted; firmware framebuffer fallback selected";
        } else {
            plan.fallback = requested != PhxRuntimeMode::Diagnostic;
            plan.reason = requested == PhxRuntimeMode::Diagnostic ? "diagnostic requested" :
                                                                    "GPU faulted and no CPU framebuffer is ready";
        }
        return plan;
    }
    if (!env.displayReady) {
        if (requested != PhxRuntimeMode::Diagnostic && env.cpuFramebufferReady) {
            plan.effective = PhxPresentPath::CpuCopy;
            plan.fallback = true;
            plan.reason = "display backend unavailable; firmware framebuffer fallback selected";
        } else {
            plan.fallback = requested != PhxRuntimeMode::Diagnostic;
            plan.reason = requested == PhxRuntimeMode::Diagnostic ? "diagnostic requested" :
                                                                     "display backend not ready";
        }
        return plan;
    }
    if (requested == PhxRuntimeMode::Diagnostic) {
        plan.reason = "diagnostic requested";
        return plan;
    }
    if (requested == PhxRuntimeMode::DirectScanout || requested == PhxRuntimeMode::Auto) {
        if (env.directScanoutReady) {
            plan.effective = PhxPresentPath::DirectScanout;
            plan.reason = "direct scanout capabilities verified";
            return plan;
        }
        if (requested == PhxRuntimeMode::DirectScanout) {
            plan.fallback = true;
            if (!env.cpuFramebufferReady) {
                plan.reason = "direct scanout unavailable and no CPU framebuffer is ready";
                return plan;
            }
            plan.reason = "direct scanout unavailable; CPU fallback selected";
        }
    }
    if (requested == PhxRuntimeMode::GpuCopy || requested == PhxRuntimeMode::Auto) {
        if (profile == PhxProfile::FullAccel && env.gpuCopyReady) {
            plan.effective = PhxPresentPath::GpuCopy;
            plan.reason = "GPU-copy prerequisites ready";
            return plan;
        }
        if (requested == PhxRuntimeMode::GpuCopy) {
            plan.fallback = true;
            plan.reason = profile != PhxProfile::FullAccel ? "profile does not enable GPU-copy clients" :
                                                            "GPU-copy prerequisites unavailable";
            if (!env.cpuFramebufferReady) {
                plan.reason = "GPU-copy unavailable and no CPU framebuffer is ready";
                return plan;
            }
        }
    }
    plan.effective = PhxPresentPath::CpuCopy;
    if (!env.cpuFramebufferReady) {
        plan.effective = PhxPresentPath::Diagnostic;
        plan.fallback = true;
        plan.reason = "no usable presentation path; CPU framebuffer unavailable";
        return plan;
    }
    if (!plan.fallback) plan.reason = "CPU framebuffer fallback";
    return plan;
}

inline PhxModeError phxCommitMode(PhxModeState &state, const PhxModePlan &plan, uint64_t expectedGeneration,
                                  const PhxModeEnvironment &env) {
    if (expectedGeneration != state.generation) return PhxModeError::StaleGeneration;
    if (plan.requested > PhxRuntimeMode::Auto || plan.effective > PhxPresentPath::DirectScanout || !plan.reason ||
        (plan.requested == PhxRuntimeMode::Diagnostic && plan.effective != PhxPresentPath::Diagnostic) ||
        (plan.effective == PhxPresentPath::GpuCopy && plan.requested != PhxRuntimeMode::GpuCopy &&
         plan.requested != PhxRuntimeMode::Auto) ||
        (plan.effective == PhxPresentPath::DirectScanout && plan.requested != PhxRuntimeMode::DirectScanout &&
         plan.requested != PhxRuntimeMode::Auto))
        return PhxModeError::InvalidPlan;
    if (env.faulted && plan.effective != PhxPresentPath::CpuCopy && plan.effective != PhxPresentPath::Diagnostic)
        return PhxModeError::DeviceFaulted;
    switch (plan.effective) {
    case PhxPresentPath::Diagnostic: break;
    case PhxPresentPath::CpuCopy:
        if (!env.cpuFramebufferReady) return PhxModeError::PathUnavailable;
        break;
    case PhxPresentPath::GpuCopy:
    case PhxPresentPath::DirectScanout:
        if (!env.displayReady) return PhxModeError::PathUnavailable;
        break;
    default: return PhxModeError::InvalidPlan;
    }
    if (plan.effective == PhxPresentPath::GpuCopy && !env.gpuCopyReady)
        return PhxModeError::PathUnavailable;
    if (plan.effective == PhxPresentPath::DirectScanout && !env.directScanoutReady)
        return PhxModeError::PathUnavailable;
    if (!env.queuesDrained) return PhxModeError::QueuesBusy;
    if (!env.displayIdle) return PhxModeError::DisplayBusy;
    if (state.generation == UINT64_MAX) return PhxModeError::StaleGeneration;
    state.active = plan.effective;
    state.generation++;
    return PhxModeError::None;
}

#endif
