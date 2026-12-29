#include <cassert>
#include <cstdio>
#include "phxcommon/PhxMode.h"
#include "phxcommon/PhxPresent.h"

static const char *profileName(PhxProfile p) {
    switch(p) {
    case PhxProfile::Off: return "off";
    case PhxProfile::BringupDiagnostic: return "bringup-diagnostic";
    case PhxProfile::DisplayOnly: return "display-only";
    case PhxProfile::FullAccel: return "full-accel";
    case PhxProfile::RecoveryFramebuffer: return "recovery-framebuffer";
    }
    return "?";
}
static const char *modeName(PhxRuntimeMode m) {
    switch(m) {
    case PhxRuntimeMode::Diagnostic: return "diagnostic";
    case PhxRuntimeMode::CpuFallback: return "cpu-fallback";
    case PhxRuntimeMode::GpuCopy: return "gpu-copy";
    case PhxRuntimeMode::DirectScanout: return "direct-scanout";
    case PhxRuntimeMode::Auto: return "auto";
    }
    return "?";
}
static const char *pathName(PhxPresentPath p) {
    switch(p) {
    case PhxPresentPath::Diagnostic: return "diagnostic";
    case PhxPresentPath::CpuCopy: return "cpu-fallback";
    case PhxPresentPath::GpuCopy: return "gpu-copy";
    case PhxPresentPath::DirectScanout: return "direct-scanout";
    }
    return "?";
}

int main() {
    PhxModeEnvironment env{true,true,false,true,true,false};
    env.cpuFramebufferReady=true;
    const PhxProfile profiles[] = {PhxProfile::Off, PhxProfile::BringupDiagnostic, PhxProfile::DisplayOnly,
                                   PhxProfile::FullAccel, PhxProfile::RecoveryFramebuffer};
    const PhxRuntimeMode modes[] = {PhxRuntimeMode::Diagnostic, PhxRuntimeMode::CpuFallback,
                                    PhxRuntimeMode::GpuCopy, PhxRuntimeMode::DirectScanout, PhxRuntimeMode::Auto};
    for (auto profile : profiles) for (auto mode : modes) {
        const auto p=phxPlanMode(profile,mode,env);
        std::printf("%s | %s | %s | fallback=%s | %s\n", profileName(profile), modeName(mode), pathName(p.effective),
                    p.fallback ? "yes" : "no", p.reason);
        assert(p.effective==PhxPresentPath::Diagnostic || p.effective==PhxPresentPath::CpuCopy ||
               p.effective==PhxPresentPath::GpuCopy || p.effective==PhxPresentPath::DirectScanout);
        if (profile==PhxProfile::Off || profile==PhxProfile::BringupDiagnostic)
            assert(p.effective==PhxPresentPath::Diagnostic);
        if (profile!=PhxProfile::FullAccel) assert(p.effective!=PhxPresentPath::GpuCopy);
        if (mode==PhxRuntimeMode::DirectScanout && !env.directScanoutReady &&
            profile!=PhxProfile::Off && profile!=PhxProfile::BringupDiagnostic)
            assert(p.effective==PhxPresentPath::CpuCopy && p.fallback);
    }
    auto autoPlan=phxPlanMode(PhxProfile::FullAccel,PhxRuntimeMode::Auto,env);
    assert(autoPlan.effective==PhxPresentPath::GpuCopy);
    PhxModeState modeState;
    assert(phxCommitMode(modeState,autoPlan,1,env)==PhxModeError::None && modeState.generation==2);
    auto malformed=autoPlan; malformed.requested=PhxRuntimeMode::Diagnostic;
    assert(phxCommitMode(modeState,malformed,2,env)==PhxModeError::InvalidPlan && modeState.generation==2);
    malformed=autoPlan; malformed.requested=PhxRuntimeMode::CpuFallback;
    assert(phxCommitMode(modeState,malformed,2,env)==PhxModeError::InvalidPlan && modeState.generation==2);
    malformed=autoPlan; malformed.reason=nullptr;
    assert(phxCommitMode(modeState,malformed,2,env)==PhxModeError::InvalidPlan && modeState.generation==2);
    env.queuesDrained=false;
    assert(phxCommitMode(modeState,autoPlan,2,env)==PhxModeError::QueuesBusy && modeState.generation==2);
    env.queuesDrained=true;env.displayIdle=false;
    assert(phxCommitMode(modeState,autoPlan,2,env)==PhxModeError::DisplayBusy);
    env.displayIdle=true;
    assert(phxCommitMode(modeState,autoPlan,1,env)==PhxModeError::StaleGeneration);
    env.faulted=true;
    assert(phxCommitMode(modeState,autoPlan,2,env)==PhxModeError::DeviceFaulted);
    auto faultFallback=phxPlanMode(PhxProfile::FullAccel,PhxRuntimeMode::GpuCopy,env);
    assert(faultFallback.effective==PhxPresentPath::CpuCopy && faultFallback.fallback);
    assert(phxCommitMode(modeState,faultFallback,2,env)==PhxModeError::None);
    env.faulted=false;env.directScanoutReady=true;
    assert(phxPlanMode(PhxProfile::FullAccel,PhxRuntimeMode::DirectScanout,env).effective==PhxPresentPath::DirectScanout);

    PhxPresentCaps caps{};
    caps.directScanout=true;caps.gpuResolve=true;caps.cpuReadable=true;caps.gpuReadsHostMemory=true;
    caps.hdr10=true;caps.p3=true;caps.nv12=true;caps.p010=true;caps.scanoutWidth=2880;caps.scanoutHeight=1800;caps.generation=7;
    PhxSurface surface{2880,1800,11520,11520ull*1800,7,0,0,PhxPixelFormat::BGRA8,
                       PhxBacking::ScanoutMemory,PhxColorSpace::SRGB,false};
    auto decision=phxChoosePresentPath(surface,caps);
    assert(decision.path==PhxPresentPath::DirectScanout && decision.error==PhxPresentError::None);
    surface.generation=6;
    assert(phxChoosePresentPath(surface,caps).error==PhxPresentError::WrongGeneration);
    surface.generation=7;
    surface.width=1440; surface.height=900; surface.pitch=5760; surface.bytes=5760ull*900;
    assert(phxChoosePresentPath(surface,caps).path==PhxPresentPath::GpuCopy);
    surface.format=PhxPixelFormat::RGB10A2; surface.color=PhxColorSpace::Rec2020PQ;
    assert(phxChoosePresentPath(surface,caps).error==PhxPresentError::None);
    caps.hdr10=false;
    assert(phxChoosePresentPath(surface,caps).error==PhxPresentError::UnsupportedColor);
    caps.hdr10=true; surface.pitch=1;
    assert(phxChoosePresentPath(surface,caps).error==PhxPresentError::InvalidLayout);
    surface.format=PhxPixelFormat::NV12; surface.color=PhxColorSpace::SRGB;
    surface.width=641; surface.height=481; surface.pitch=642; surface.bytes=642ull*481*2;
    assert(phxChoosePresentPath(surface,caps).error==PhxPresentError::InvalidLayout);
    surface.width=640; surface.height=480; surface.pitch=640; surface.bytes=640ull*480*3/2;
    caps.directScanout=false; caps.gpuResolve=false; caps.dmaCopy=true; surface.backing=PhxBacking::HostMemory;
    assert(phxChoosePresentPath(surface,caps).error==PhxPresentError::None);
    assert(phxChoosePresentPath(surface,caps).path==PhxPresentPath::CpuCopy);
    caps.cpuReadable=false;
    assert(phxChoosePresentPath(surface,caps).error==PhxPresentError::InvalidLayout);

    // Present transaction: buffer index, vblank target, retired fences and resource validity in one check.
    caps.cpuReadable=true; caps.generation=7;
    PhxSurface txSurface{2880,1800,11520,11520ull*1800,7,4,5,PhxPixelFormat::BGRA8,
                         PhxBacking::ScanoutMemory,PhxColorSpace::SRGB,false};
    PhxPresentTransaction tx{0,txSurface,4,5,10};
    assert(phxValidateTransaction(tx,caps)==PhxPresentError::None);
    tx.bufferIndex=3;
    assert(phxValidateTransaction(tx,caps)==PhxPresentError::InvalidBufferIndex);
    tx.bufferIndex=0; tx.targetVblank=0;
    assert(phxValidateTransaction(tx,caps)==PhxPresentError::InvalidVblank);
    tx.targetVblank=10; tx.retiredRenderFence=3;
    assert(phxValidateTransaction(tx,caps)==PhxPresentError::FencePending);
    tx.retiredRenderFence=4; tx.retiredDmaFence=4;
    assert(phxValidateTransaction(tx,caps)==PhxPresentError::FencePending);
    tx.retiredDmaFence=5; tx.surface.format=PhxPixelFormat::Unknown;
    assert(phxValidateTransaction(tx,caps)==PhxPresentError::InvalidFormat);

    // The lease consumes the transaction: validation first, then the flip under the lease's generation.
    PhxPresentCaps txCaps{};
    txCaps.gpuResolve=true; txCaps.cpuReadable=true; txCaps.gpuReadsHostMemory=true;
    txCaps.scanoutWidth=2880; txCaps.scanoutHeight=1800; txCaps.generation=9;
    PhxPresentLease txLease(9);
    assert(txLease.beginWrite(0,9)==PhxPresentError::None);
    assert(txLease.markReady(0,11,12,9)==PhxPresentError::None);
    PhxSurface txGood{2880,1800,11520,11520ull*1800,9,11,12,PhxPixelFormat::BGRA8,
                      PhxBacking::HostMemory,PhxColorSpace::SRGB,false};
    PhxPresentTransaction good{0,txGood,11,12,5};
    assert(txLease.queueTransaction(good,txCaps)==PhxPresentError::None);
    assert(txLease.buffer(0)->state==PhxBufferState::FlipPending);
    PhxPresentLease staleLease(9);
    assert(staleLease.beginWrite(0,9)==PhxPresentError::None);
    assert(staleLease.markReady(0,11,12,9)==PhxPresentError::None);
    PhxPresentTransaction stale{0,txGood,10,12,5};
    assert(staleLease.queueTransaction(stale,txCaps)==PhxPresentError::FencePending);
    assert(staleLease.buffer(0)->state==PhxBufferState::Ready);

    PhxPresentLease lease(9);
    assert(lease.beginWrite(0,8)==PhxPresentError::WrongGeneration);
    assert(lease.beginWrite(0,9)==PhxPresentError::None);
    assert(lease.markReady(0,11,12,9)==PhxPresentError::None);
    assert(lease.queueFlip(0,1,11,11,9)==PhxPresentError::FencePending);
    assert(lease.queueFlip(0,1,11,12,9)==PhxPresentError::None);
    assert(lease.latch(0,1,9,12)==PhxPresentError::None);
    assert(lease.buffer(0)->state==PhxBufferState::Scanning);
    assert(lease.beginWrite(1,9)==PhxPresentError::None);
    assert(lease.markReady(1,13,13,9)==PhxPresentError::None);
    assert(lease.queueFlip(1,2,13,13,9)==PhxPresentError::None);
    assert(lease.latch(1,1,9,13)==PhxPresentError::StaleLatch);
    assert(lease.latch(1,2,9,13)==PhxPresentError::None);
    assert(lease.buffer(0)->state==PhxBufferState::Free && lease.buffer(1)->state==PhxBufferState::Scanning);
    assert(lease.beginWrite(0,9)==PhxPresentError::None);
    assert(lease.markReady(0,14,14,9)==PhxPresentError::None);
    assert(lease.queueFlip(0,1,14,14,9)==PhxPresentError::StaleSequence);
    PhxPresentLease pendingDma(4);
    assert(pendingDma.beginWrite(0,4)==PhxPresentError::None);
    assert(pendingDma.markReady(0,8,12,4)==PhxPresentError::None);
    assert(pendingDma.queueFlip(0,1,8,12,4)==PhxPresentError::None);
    assert(pendingDma.abortFlip(0,1,4,8,11,true)==PhxPresentError::FencePending);
    assert(pendingDma.buffer(0)->state==PhxBufferState::Quarantined);
    assert(!lease.resetGeneration(10,true,true));
    assert(lease.beginWrite(2,9)==PhxPresentError::None);
    assert(lease.quarantine(2));
    assert(!lease.resetGeneration(10,true,true));
    assert(lease.beginWrite(3,9)==PhxPresentError::InvalidBufferIndex);
    assert(lease.markReady(3,1,1,9)==PhxPresentError::InvalidBufferIndex);
    assert(lease.queueFlip(3,1,1,1,9)==PhxPresentError::InvalidBufferIndex);
    assert(lease.latch(3,1,9,1)==PhxPresentError::InvalidBufferIndex);
    assert(!lease.quarantine(3) && lease.buffer(3)==nullptr);

    PhxPresentLease uncertain(1);
    assert(uncertain.beginWrite(0,1)==PhxPresentError::None);
    assert(uncertain.markReady(0,1,1,1)==PhxPresentError::None);
    assert(uncertain.queueFlip(0,1,1,1,1)==PhxPresentError::None);
    assert(uncertain.abortFlip(0,1,1,1,1,false)==PhxPresentError::FencePending);
    assert(uncertain.buffer(0)->state==PhxBufferState::Quarantined);
    assert(!uncertain.recoverQuarantine(2,0,0,true,true));
    assert(uncertain.recoverQuarantine(2,1,1,true,true));
    assert(uncertain.buffer(0)->state==PhxBufferState::Free && uncertain.generation()==2);
    PhxPresentLease cancelled(1);
    assert(cancelled.beginWrite(0,1)==PhxPresentError::None);
    assert(cancelled.markReady(0,1,1,1)==PhxPresentError::None);
    assert(cancelled.queueFlip(0,1,1,1,1)==PhxPresentError::None);
    assert(cancelled.abortFlip(0,1,1,1,1,true)==PhxPresentError::None);
    assert(cancelled.buffer(0)->state==PhxBufferState::Free && cancelled.resetGeneration(2,true,true));

    PhxModeEnvironment unavailable{};
    auto forged=PhxModePlan{PhxRuntimeMode::GpuCopy,PhxPresentPath::GpuCopy,false,"forged"};
    assert(phxCommitMode(modeState,forged,3,unavailable)==PhxModeError::PathUnavailable);
    auto badPlan=PhxModePlan{PhxRuntimeMode::Auto,(PhxPresentPath)99,false,"invalid"};
    assert(phxCommitMode(modeState,badPlan,3,env)==PhxModeError::InvalidPlan);
    assert(phxPlanMode((PhxProfile)99,PhxRuntimeMode::Auto,env).effective==PhxPresentPath::Diagnostic);
    PhxModeEnvironment noCpu{};
    noCpu.displayReady=true; noCpu.gpuCopyReady=true; noCpu.queuesDrained=true; noCpu.displayIdle=true;
    auto cannotFallback=phxPlanMode(PhxProfile::FullAccel,PhxRuntimeMode::DirectScanout,noCpu);
    assert(cannotFallback.effective==PhxPresentPath::Diagnostic && cannotFallback.fallback);
    auto forgedCpu=PhxModePlan{PhxRuntimeMode::CpuFallback,PhxPresentPath::CpuCopy,false,"forged"};
    assert(phxCommitMode(modeState,forgedCpu,3,noCpu)==PhxModeError::PathUnavailable);
}
