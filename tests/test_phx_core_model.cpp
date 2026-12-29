#include <cassert>
#include "phxcommon/PhxCoreModel.h"

int main() {
    PhxHangEvidence hang{};
    assert(phxClassifyHang(hang)==PhxHangClass::Unknown);
    hang.snapshotValid=true;
    assert(phxClassifyHang(hang)==PhxHangClass::NoStall);
    hang.queueHasPendingWork=true;
    assert(phxClassifyHang(hang)==PhxHangClass::QueueStalled);
    hang.shaderWaveActive=true;
    assert(phxClassifyHang(hang)==PhxHangClass::WaveStalled);
    hang.fenceAdvanced=true;
    assert(phxClassifyHang(hang)==PhxHangClass::NoStall);
    hang={}; hang.snapshotValid=true; hang.vmFaultPending=true;
    assert(phxClassifyHang(hang)==PhxHangClass::VmTlbStalled);
    hang={}; hang.snapshotValid=true; hang.tlbInvalidateTimedOut=true;
    assert(phxClassifyHang(hang)==PhxHangClass::VmTlbStalled);
    hang={}; hang.snapshotValid=true; hang.firmwareHeartbeatLost=true;
    assert(phxClassifyHang(hang)==PhxHangClass::FirmwareLost);
    hang.displayEngineError=true;
    assert(phxClassifyHang(hang)==PhxHangClass::FirmwareLost); // direct firmware loss has higher precedence
    hang.resetObserved=true;
    assert(phxClassifyHang(hang)==PhxHangClass::DeviceReset);

    PhxCoreModel resetModel(PhxProfile::FullAccel);
    assert(resetModel.start()==PhxModelResult::None);
    uint64_t resetSequence=0;
    assert(resetModel.submit(&resetSequence)==PhxModelResult::None && resetSequence==1);
    assert(resetModel.reportHang(PhxHangClass::Unknown)==PhxModelResult::Busy && resetModel.state()==PhxCoreState::Running);
    assert(resetModel.reportHang(PhxHangClass::DeviceReset)==PhxModelResult::Timeout);
    assert(resetModel.state()==PhxCoreState::Faulted && resetModel.quarantined() && resetModel.cpuFallback());
    PhxResetRecoveryProof resetProof{};
    assert(resetModel.recoverAfterReset(resetProof)==PhxModelResult::Busy);
    resetProof.resetAcknowledged=true; resetProof.firmwareReady=true; resetProof.memoryReady=true;
    resetProof.enginesReady=true; resetProof.displayReady=true; resetProof.queuesDrained=true;
    resetProof.cpuFramebufferPreserved=true; resetProof.framebufferVerified=true;
    resetProof.invalidatedVmidsMask=0x7F; resetProof.retrySequence=2; resetProof.retiredFence=2;
    resetProof.framebufferGeneration=resetModel.generation();
    assert(resetModel.recoverAfterReset(resetProof)==PhxModelResult::Busy);
    assert(resetModel.state()==PhxCoreState::Faulted && resetModel.quarantined() && resetModel.cpuFallback());
    resetProof.invalidatedVmidsMask=0xFF;
    resetProof.framebufferGeneration++;
    assert(resetModel.recoverAfterReset(resetProof)==PhxModelResult::Busy);
    resetProof.framebufferGeneration=resetModel.generation();
    resetProof.framebufferVerified=false;
    assert(resetModel.recoverAfterReset(resetProof)==PhxModelResult::Busy);
    resetProof.framebufferVerified=true;
    assert(resetModel.recoverAfterReset(resetProof)==PhxModelResult::None);
    assert(resetModel.state()==PhxCoreState::Running && !resetModel.quarantined() && !resetModel.cpuFallback());
    assert(resetModel.generation()==2 && resetModel.retired()==2);
    assert(resetModel.submit(&resetSequence)==PhxModelResult::None && resetSequence==3);

    PhxCoreModel firmwareLost(PhxProfile::FullAccel);
    assert(firmwareLost.start()==PhxModelResult::None);
    assert(firmwareLost.reportHang(PhxHangClass::FirmwareLost)==PhxModelResult::Timeout);
    assert(firmwareLost.recoverAfterReset(resetProof)==PhxModelResult::InvalidState);

    PhxCoreModel off(PhxProfile::Off);
    assert(off.start()==PhxModelResult::InvalidState && off.state()==PhxCoreState::Detached);
    PhxCoreModel diag(PhxProfile::BringupDiagnostic);
    assert(diag.start()==PhxModelResult::None && diag.state()==PhxCoreState::EnginesReady);
    uint64_t seq=77;
    assert(diag.submit(&seq)==PhxModelResult::InvalidState && seq==77);
    PhxCoreModel recovery(PhxProfile::RecoveryFramebuffer);
    assert(recovery.start()==PhxModelResult::None && recovery.state()==PhxCoreState::Running);
    assert(recovery.submit(&seq)==PhxModelResult::InvalidState && seq==77);
    PhxCoreModel displayOnly(PhxProfile::DisplayOnly);
    assert(displayOnly.start()==PhxModelResult::None && displayOnly.state()==PhxCoreState::Running);
    assert(displayOnly.submit(&seq)==PhxModelResult::InvalidState && seq==77);

    PhxFaultInjection alloc{}; alloc.allocationFailure=true;
    PhxCoreModel allocation(PhxProfile::FullAccel);
    assert(allocation.start(alloc)==PhxModelResult::None);
    seq=9;
    assert(allocation.submit(&seq)==PhxModelResult::NoMemory && seq==9 && allocation.submitted()==0);

    PhxCoreModel healthy(PhxProfile::FullAccel);
    assert(healthy.start()==PhxModelResult::None && healthy.state()==PhxCoreState::Running);
    assert(healthy.submit(&seq)==PhxModelResult::None && seq==1);
    assert(!healthy.signalFence(0));
    assert(healthy.releaseResource(seq,healthy.generation())==PhxModelResult::UnsafeRelease);
    assert(healthy.quarantined());

    PhxFaultInjection stalled{}; stalled.tlbTimeout=true;
    PhxCoreModel stuck(PhxProfile::FullAccel);
    assert(stuck.start(stalled)==PhxModelResult::None);
    assert(stuck.submit(&seq)==PhxModelResult::Timeout && stuck.state()==PhxCoreState::Faulted);
    assert(stuck.faultKind()==PhxFaultKind::RuntimeTlb);
    assert(stuck.quarantined());
    assert(stuck.cpuFallback());
    assert(stuck.releaseResource(seq,stuck.generation())==PhxModelResult::UnsafeRelease);
    PhxRecoveryProof proof{};
    assert(stuck.recover(proof)==PhxModelResult::Busy && stuck.state()==PhxCoreState::Faulted);
    proof.queuesDrained=true;proof.invalidatedVmidsMask=0x7F;proof.retrySequence=2;proof.retiredFence=2;
    proof.framebufferGeneration=stuck.generation();proof.framebufferVerified=true;
    assert(stuck.recover(proof)==PhxModelResult::Busy);
    proof.expectedVmidsMask=1; proof.invalidatedVmidsMask=1;
    assert(stuck.recover(proof)==PhxModelResult::Busy);
    proof.expectedVmidsMask=0xFF;
    proof.invalidatedVmidsMask=0xFF;
    proof.retiredFence=3;
    assert(stuck.recover(proof)==PhxModelResult::Busy);
    proof.retiredFence=2;
    assert(stuck.recover(proof)==PhxModelResult::None);
    assert(stuck.faultKind()==PhxFaultKind::None);
    assert(stuck.state()==PhxCoreState::Running && !stuck.quarantined() && stuck.cpuFallback() && stuck.generation()==2);
    assert(stuck.releaseResource(stuck.retired(),stuck.generation())==PhxModelResult::None);
    assert(stuck.submit(&seq)==PhxModelResult::None && seq==3);
    assert(stuck.signalFence(seq));
    assert(stuck.suspend()==PhxModelResult::None && stuck.state()==PhxCoreState::Suspended);
    PhxResumeProof resume{};
    assert(stuck.resume(resume)==PhxModelResult::Busy);
    resume.queuesDrained=true;resume.displayAcknowledged=true;resume.framebufferVerified=true;
    assert(stuck.resume(resume)==PhxModelResult::None && stuck.generation()==3);

    PhxFaultInjection noDisplay{}; noDisplay.displayFailure=true;
    PhxCoreModel display(PhxProfile::FullAccel);
    assert(display.start(noDisplay)==PhxModelResult::None && display.state()==PhxCoreState::Running && display.cpuFallback());
    PhxFaultInjection badFirmware{}; badFirmware.firmwareFailure=true;
    PhxCoreModel firmwareFault(PhxProfile::FullAccel);
    assert(firmwareFault.start(badFirmware)==PhxModelResult::BackendFailed);
    assert(firmwareFault.faultKind()==PhxFaultKind::FirmwareInit);
    proof={true,0xFF,0xFF,1,1,1,true};
    assert(firmwareFault.recover(proof)==PhxModelResult::InvalidState);
    PhxFaultInjection wake{}; wake.resumeFailure=true;
    PhxCoreModel sleeping(PhxProfile::DisplayOnly);
    assert(sleeping.start(wake)==PhxModelResult::None);
    assert(sleeping.suspend()==PhxModelResult::None);
    resume={true,true,true};
    assert(sleeping.resume(resume)==PhxModelResult::BackendFailed && sleeping.state()==PhxCoreState::Faulted);
    assert(sleeping.faultKind()==PhxFaultKind::Resume);
    assert(sleeping.recover(proof)==PhxModelResult::InvalidState);

    // The IP graph must match the sequence PhxBringup/full.sh actually executes and stay internally consistent.
    size_t nodeCount=0;
    const PhxIpNode *graph=phxIpGraph(&nodeCount);
    assert(nodeCount==7 && phxIpOrderValid());
    const PhxIpBlock expectedOrder[]={PhxIpBlock::Pci,PhxIpBlock::Psp,PhxIpBlock::Gmc,PhxIpBlock::Mes,
                                      PhxIpBlock::Rings,PhxIpBlock::Dcn,PhxIpBlock::Accel};
    uint32_t ready=0;
    for(size_t i=0;i<nodeCount;i++){
        assert(graph[i].block==expectedOrder[i]);
        for(size_t j=0;j<nodeCount;j++) if(graph[i].requires & phxIpMask(graph[j].block)) assert(j<i);
        assert(graph[i].requires==0 || !phxIpReadyFor(graph[i].block, graph[i].requires & ~ready));
        ready |= phxIpMask(graph[i].block);
        assert(phxIpReadyFor(graph[i].block, ready));
    }
    assert(!phxIpReadyFor(PhxIpBlock::Accel, ready & ~phxIpMask(PhxIpBlock::Psp)));
    assert(!phxIpReadyFor(PhxIpBlock::Dcn, phxIpMask(PhxIpBlock::Pci)|phxIpMask(PhxIpBlock::Psp)));
    assert(phxIpReadyFor(PhxIpBlock::Pci, 0));
    assert(graph[6].readyAt==PhxCoreState::Running && graph[5].readyAt==PhxCoreState::DisplayReady);

    // Per-stage budget and fail-safe policy: the numbers are the ones the branch already enforces.
    size_t policyCount=0;
    const PhxStagePolicy *policies=phxStagePolicies(&policyCount);
    assert(policyCount==7);
    for(size_t i=0;i<policyCount;i++) assert(phxStagePolicy(policies[i].block)==&policies[i]);
    assert(phxStagePolicy(PhxIpBlock::Pci)->timeoutMs==0);
    assert(phxStagePolicy(PhxIpBlock::Psp)->timeoutMs==2000);
    assert(phxStagePolicy(PhxIpBlock::Gmc)->timeoutMs==240000);
    assert(phxStagePolicy(PhxIpBlock::Dcn)->timeoutMs==90000);
    assert(phxStagePolicy(PhxIpBlock::Accel)->timeoutMs==20000);
    assert(phxStagePolicy(PhxIpBlock::Dcn)->keepsFramebuffer);
    PhxStageTimer timer;
    assert(!timer.arm(PhxIpBlock::Pci,1000));
    assert(timer.arm(PhxIpBlock::Accel,1000));
    assert(!timer.expired(20999) && timer.expired(21000));
    PhxCoreState failSafe=PhxCoreState::Detached;
    uint32_t up=phxIpMask(PhxIpBlock::Pci)|phxIpMask(PhxIpBlock::Psp)|phxIpMask(PhxIpBlock::Gmc)|
                phxIpMask(PhxIpBlock::Mes)|phxIpMask(PhxIpBlock::Rings)|phxIpMask(PhxIpBlock::Dcn);
    assert(timer.expire(up,&failSafe)==PhxModelResult::Timeout && failSafe==PhxCoreState::DisplayReady);
    up &= ~phxIpMask(PhxIpBlock::Dcn);
    assert(timer.expire(up,&failSafe)==PhxModelResult::Timeout && failSafe==PhxCoreState::EnginesReady);
    assert(timer.expire(phxIpMask(PhxIpBlock::Pci),&failSafe)==PhxModelResult::Timeout &&
           failSafe==PhxCoreState::Attached);
    assert(timer.expire(0,&failSafe)==PhxModelResult::Timeout && failSafe==PhxCoreState::Detached);
    PhxStageTimer fresh;
    assert(fresh.expire(up,&failSafe)==PhxModelResult::InvalidState && !fresh.expired(1000000));
}
