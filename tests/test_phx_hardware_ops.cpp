#include <cassert>
#include <cstdint>
#include "phxcommon/PhxHardwareOps.h"
#include "phxcommon/PhxMmioWindow.h"

struct FakeHardware {
    uint32_t reg{0x12345678};
    uint32_t writes{0};
    uint64_t nextHandle{1}, sequence{7}, vblank{11};
    unsigned reads{0}, maps{0}, unmaps{0}, submits{0}, firmwareReleases{0};
    bool failRead{false}, failSubmit{false}, zeroHandle{false}, zeroSequence{false}, badFirmware{false};
    int32_t failMapRange{0};
    int32_t failSubmitIb{0};
    int32_t failFenceWait{0};
    uint8_t firmware[4]{1,2,3,4};
};

static bool read32(void *p, uint64_t, uint32_t *value) {
    auto &h=*static_cast<FakeHardware *>(p); ++h.reads;
    if(h.failRead) return false;
    *value=h.reg; return true;
}
static bool write32(void *p, uint64_t, uint32_t value) {
    static_cast<FakeHardware *>(p)->writes=value; return true;
}
static bool allocate(void *p,uint64_t,uint64_t,uint64_t *handle) {
    auto &h=*static_cast<FakeHardware *>(p); *handle=h.zeroHandle?0:h.nextHandle++; return true;
}
static bool release(void *,uint64_t) { return true; }
static bool map(void *p,uint8_t,uint64_t,uint64_t,uint64_t,uint32_t) {
    ++static_cast<FakeHardware *>(p)->maps; return true;
}
static bool unmap(void *p,uint8_t,uint64_t,uint64_t) {
    ++static_cast<FakeHardware *>(p)->unmaps; return true;
}
static bool submit(void *p,uint8_t,const uint32_t *,uint32_t,uint64_t *sequence) {
    auto &h=*static_cast<FakeHardware *>(p); ++h.submits;
    if(h.failSubmit) return false;
    *sequence=h.zeroSequence?0:h.sequence; return true;
}
static bool waitFence(void *,uint8_t,uint64_t,uint64_t) { return true; }
static bool readVblank(void *p,uint8_t,uint64_t *sequence) {
    *sequence=static_cast<FakeHardware *>(p)->vblank; return true;
}
static bool waitVblank(void *,uint8_t,uint64_t,uint64_t) { return true; }
static bool waitVblankFail(void *,uint8_t,uint64_t,uint64_t) { return false; }
static bool readRetired(void *p,uint64_t *sequence) {
    *sequence=static_cast<FakeHardware *>(p)->vblank; return true;
}
static int32_t mapRange(void *p,uint8_t,uint64_t,uint64_t,uint64_t,uint64_t,uint32_t) {
    auto &h=*static_cast<FakeHardware *>(p); ++h.maps; return h.failMapRange;
}
static int32_t unmapRange(void *p,uint8_t,uint64_t,uint64_t) {
    auto &h=*static_cast<FakeHardware *>(p); ++h.unmaps; return 0;
}
static int32_t submitIb(void *p,uint8_t,uint32_t,const uint64_t *,const uint32_t *,uint32_t,uint32_t,uint64_t *sequence) {
    auto &h=*static_cast<FakeHardware *>(p); ++h.submits;
    *sequence=h.sequence; return h.failSubmitIb;
}
static int32_t fenceWaitRange(void *p,uint8_t,uint64_t,uint64_t) {
    return static_cast<FakeHardware *>(p)->failFenceWait;
}
static bool loadFirmware(void *p,uint32_t,const void **bytes,uint64_t *length,uint32_t *version) {
    auto &h=*static_cast<FakeHardware *>(p); *bytes=h.firmware; *length=sizeof(h.firmware);
    *version=h.badFirmware?0:7; return true;
}
static void releaseFirmware(void *p,const void *,uint64_t) { ++static_cast<FakeHardware *>(p)->firmwareReleases; }

int main() {
    uint32_t registers[4]={0x10,0x20,0x30,0x40};
    PhxMmioWindow window{reinterpret_cast<volatile uint8_t *>(registers),sizeof(registers)};
    PhxHardwareOps mmioOps{};
    mmioOps.backend=PhxHardwareBackendKind::HostModel; mmioOps.context=&window; mmioOps.mmioBytes=sizeof(registers);
    mmioOps.mmioRead32=phxMmioWindowRead32; mmioOps.mmioWrite32=phxMmioWindowWrite32;
    uint32_t windowValue=0xFFFFFFFF;
    assert(phxHardwareRead32(mmioOps,PhxHardwareBackendKind::HostModel,4,&windowValue)==PhxHardwareError::None);
    assert(windowValue==0x20);
    assert(phxHardwareRead32(mmioOps,PhxHardwareBackendKind::HostModel,2,&windowValue)==PhxHardwareError::InvalidArgument);
    assert(phxHardwareRead32(mmioOps,PhxHardwareBackendKind::HostModel,16,&windowValue)==PhxHardwareError::InvalidArgument);
    assert(phxHardwareWrite32(mmioOps,PhxHardwareBackendKind::HostModel,8,0xABCD)==PhxHardwareError::None);
    assert(registers[2]==0xABCD);
    PhxHardwareOps noWindow=mmioOps; noWindow.context=nullptr;
    assert(phxHardwareRead32(noWindow,PhxHardwareBackendKind::HostModel,0,&windowValue)==PhxHardwareError::InvalidAbi);

    FakeHardware fake{};
    PhxHardwareOps ops{};
    ops.backend=PhxHardwareBackendKind::HostModel; ops.context=&fake; ops.mmioBytes=0x100;
    ops.mmioRead32=read32; ops.mmioWrite32=write32; ops.memoryAllocate=allocate; ops.memoryRelease=release;
    ops.vmMap=map; ops.vmUnmap=unmap; ops.queueSubmit=submit; ops.fenceWait=waitFence;
    ops.vblankRead=readVblank; ops.vblankWait=waitVblank; ops.firmwareLoad=loadFirmware;
    ops.firmwareRelease=releaseFirmware; ops.retiredRead=readRetired;
    ops.vmMapRange=mapRange; ops.vmUnmapRange=unmapRange; ops.submitIb=submitIb;
    ops.fenceWaitRange=fenceWaitRange;
    const uint32_t all=(1u<<15)-1;

    assert(phxHardwareValidate(ops,PhxHardwareBackendKind::HostModel,all)==PhxHardwareError::None);
    assert(phxHardwareValidate(ops,PhxHardwareBackendKind::Native,all)==PhxHardwareError::WrongBackend);
    assert(phxHardwareValidate(ops,PhxHardwareBackendKind::Unspecified,0)==PhxHardwareError::WrongBackend);
    assert(phxHardwareValidate(ops,static_cast<PhxHardwareBackendKind>(99),0)==PhxHardwareError::WrongBackend);
    PhxHardwareOps missing=ops; missing.fenceWait=nullptr;
    assert(phxHardwareValidate(missing,PhxHardwareBackendKind::HostModel,static_cast<uint32_t>(PhxHardwareOp::FenceWait))==
           PhxHardwareError::MissingOperation);
    PhxHardwareOps noContext=ops; noContext.context=nullptr;
    assert(phxHardwareValidate(noContext,PhxHardwareBackendKind::HostModel,0)==PhxHardwareError::InvalidAbi);
    assert(phxHardwareValidate(ops,PhxHardwareBackendKind::HostModel,1u<<20)==PhxHardwareError::InvalidArgument);

    uint32_t reg=0xDEADBEEF;
    assert(phxHardwareRead32(ops,PhxHardwareBackendKind::HostModel,2,&reg)==PhxHardwareError::InvalidArgument);
    assert(phxHardwareRead32(ops,PhxHardwareBackendKind::HostModel,0x100,&reg)==PhxHardwareError::InvalidArgument);
    assert(fake.reads==0 && reg==0xDEADBEEF);
    fake.failRead=true;
    assert(phxHardwareRead32(ops,PhxHardwareBackendKind::HostModel,0,&reg)==PhxHardwareError::BackendFailure);
    assert(reg==0xDEADBEEF);
    fake.failRead=false;
    assert(phxHardwareRead32(ops,PhxHardwareBackendKind::HostModel,0,&reg)==PhxHardwareError::None);
    assert(reg==fake.reg && phxHardwareWrite32(ops,PhxHardwareBackendKind::HostModel,4,0xA5A5)==PhxHardwareError::None);
    assert(fake.writes==0xA5A5);

    uint64_t handle=99;
    assert(phxHardwareAllocate(ops,PhxHardwareBackendKind::HostModel,4096,3000,&handle)==PhxHardwareError::InvalidArgument);
    assert(handle==99);
    PhxHardwareOps noMemoryRelease=ops; noMemoryRelease.memoryRelease=nullptr;
    assert(phxHardwareAllocate(noMemoryRelease,PhxHardwareBackendKind::HostModel,4096,4096,&handle)==
           PhxHardwareError::MissingOperation);
    fake.zeroHandle=true;
    assert(phxHardwareAllocate(ops,PhxHardwareBackendKind::HostModel,4096,4096,&handle)==PhxHardwareError::InvalidResult);
    assert(handle==99);
    fake.zeroHandle=false;
    assert(phxHardwareAllocate(ops,PhxHardwareBackendKind::HostModel,4096,4096,&handle)==PhxHardwareError::None);
    assert(handle==1 && phxHardwareRelease(ops,PhxHardwareBackendKind::HostModel,handle)==PhxHardwareError::None);
    assert(phxHardwareRelease(ops,PhxHardwareBackendKind::HostModel,0)==PhxHardwareError::InvalidArgument);

    assert(phxHardwareMap(ops,PhxHardwareBackendKind::HostModel,16,handle,0x1000,4096,0)==PhxHardwareError::InvalidArgument);
    assert(phxHardwareMap(ops,PhxHardwareBackendKind::HostModel,1,handle,0x1001,4096,0)==PhxHardwareError::InvalidArgument);
    assert(phxHardwareMap(ops,PhxHardwareBackendKind::HostModel,1,handle,0x1000,4097,0)==PhxHardwareError::InvalidArgument);
    PhxHardwareOps noVmUnmap=ops; noVmUnmap.vmUnmap=nullptr;
    assert(phxHardwareMap(noVmUnmap,PhxHardwareBackendKind::HostModel,1,handle,0x1000,4096,0)==
           PhxHardwareError::MissingOperation);
    assert(phxHardwareMap(ops,PhxHardwareBackendKind::HostModel,1,handle,0x1000,4096,0)==PhxHardwareError::None);
    assert(phxHardwareUnmap(ops,PhxHardwareBackendKind::HostModel,1,0x1000,4096)==PhxHardwareError::None);
    assert(fake.maps==1 && fake.unmaps==1);

    const uint32_t commands[2]={0xC0001000,0};
    uint64_t sequence=55;
    assert(phxHardwareSubmit(ops,PhxHardwareBackendKind::HostModel,16,commands,2,&sequence)==PhxHardwareError::InvalidArgument);
    assert(phxHardwareSubmit(ops,PhxHardwareBackendKind::HostModel,0,nullptr,2,&sequence)==PhxHardwareError::InvalidArgument);
    PhxHardwareOps noFence=ops; noFence.fenceWait=nullptr;
    assert(phxHardwareSubmit(noFence,PhxHardwareBackendKind::HostModel,0,commands,2,&sequence)==
           PhxHardwareError::MissingOperation);
    fake.failSubmit=true;
    assert(phxHardwareSubmit(ops,PhxHardwareBackendKind::HostModel,0,commands,2,&sequence)==PhxHardwareError::BackendFailure);
    assert(sequence==55);
    fake.failSubmit=false; fake.zeroSequence=true;
    assert(phxHardwareSubmit(ops,PhxHardwareBackendKind::HostModel,0,commands,2,&sequence)==PhxHardwareError::InvalidResult);
    assert(sequence==55);
    fake.zeroSequence=false;
    assert(phxHardwareSubmit(ops,PhxHardwareBackendKind::HostModel,0,commands,2,&sequence)==PhxHardwareError::None);
    assert(sequence==7 && fake.submits==3);
    assert(phxHardwareWaitFence(ops,PhxHardwareBackendKind::HostModel,0,sequence,1)==PhxHardwareError::None);
    assert(phxHardwareWaitFence(ops,PhxHardwareBackendKind::HostModel,0,sequence,60'000'000'001ull)==
           PhxHardwareError::InvalidArgument);

    uint64_t vblank=0;
    assert(phxHardwareReadVblank(ops,PhxHardwareBackendKind::HostModel,0,&vblank)==PhxHardwareError::None);
    assert(vblank==11 && phxHardwareWaitVblank(ops,PhxHardwareBackendKind::HostModel,0,12,1000)==PhxHardwareError::None);

    const void *firmware=nullptr; uint64_t firmwareLength=0; uint32_t firmwareVersion=0;
    fake.badFirmware=true;
    assert(phxHardwareLoadFirmware(ops,PhxHardwareBackendKind::HostModel,1,&firmware,&firmwareLength,&firmwareVersion)==
           PhxHardwareError::InvalidResult);
    assert(!firmware && !firmwareLength && !firmwareVersion && fake.firmwareReleases==1);
    fake.badFirmware=false;
    assert(phxHardwareLoadFirmware(ops,PhxHardwareBackendKind::HostModel,1,&firmware,&firmwareLength,&firmwareVersion)==
           PhxHardwareError::None);
    assert(firmware==fake.firmware && firmwareLength==4 && firmwareVersion==7);
    assert(phxHardwareReleaseFirmware(ops,PhxHardwareBackendKind::HostModel,firmware,firmwareLength)==PhxHardwareError::None);
    assert(fake.firmwareReleases==2);

    uint64_t retired=0;
    assert(phxHardwareRetired(ops,PhxHardwareBackendKind::HostModel,&retired)==PhxHardwareError::None);
    assert(retired==fake.vblank);
    assert(phxHardwareRetired(ops,PhxHardwareBackendKind::HostModel,nullptr)==PhxHardwareError::InvalidArgument);
    PhxHardwareOps noRetired=ops; noRetired.retiredRead=nullptr;
    assert(phxHardwareRetired(noRetired,PhxHardwareBackendKind::HostModel,&retired)==
           PhxHardwareError::MissingOperation);

    int32_t backendError=-1;
    const unsigned mapsBefore=fake.maps;
    assert(phxHardwareMapRange(ops,PhxHardwareBackendKind::HostModel,1,handle,4096,0x2000,4096,0,&backendError)==
           PhxHardwareError::None);
    assert(backendError==0 && fake.maps==mapsBefore+1);
    assert(phxHardwareMapRange(ops,PhxHardwareBackendKind::HostModel,1,handle,4097,0x2000,4096,0,&backendError)==
           PhxHardwareError::InvalidArgument);
    for (unsigned id = 0; id <= 97; ++id) {
        const auto expected = id && id <= 96 ? PhxHardwareError::None : PhxHardwareError::InvalidArgument;
        assert(phxHardwareMapRange(ops,PhxHardwareBackendKind::HostModel,id,handle,0,0x2000,4096,0,&backendError)==expected);
        assert(phxHardwareUnmapRange(ops,PhxHardwareBackendKind::HostModel,id,0x2000,4096,&backendError)==expected);
    }
    fake.failMapRange=-12;  // kIOReturnNoMemory must survive the journey
    assert(phxHardwareMapRange(ops,PhxHardwareBackendKind::HostModel,1,handle,4096,0x2000,4096,0,&backendError)==
           PhxHardwareError::BackendFailure);
    assert(backendError==-12);
    fake.failMapRange=0;
    PhxHardwareOps noMapRange=ops; noMapRange.vmMapRange=nullptr;
    assert(phxHardwareMapRange(noMapRange,PhxHardwareBackendKind::HostModel,1,handle,4096,0x2000,4096,0,&backendError)==
           PhxHardwareError::MissingOperation);
    assert(phxHardwareUnmapRange(ops,PhxHardwareBackendKind::HostModel,1,0x2000,4096,&backendError)==
           PhxHardwareError::None);
    PhxHardwareOps noUnmapRange=ops; noUnmapRange.vmUnmapRange=nullptr;
    assert(phxHardwareUnmapRange(noUnmapRange,PhxHardwareBackendKind::HostModel,1,0x2000,4096,&backendError)==
           PhxHardwareError::MissingOperation);

    uint64_t ibVa[1]={0x10000}, ibSeq=0; uint32_t ibDw[1]={16};
    assert(phxHardwareSubmitIb(ops,PhxHardwareBackendKind::HostModel,1,1,ibVa,ibDw,1,7,&ibSeq,&backendError)==
           PhxHardwareError::None);
    assert(ibSeq==fake.sequence && backendError==0);
    assert(phxHardwareSubmitIb(ops,PhxHardwareBackendKind::HostModel,1,1,ibVa,ibDw,0,7,&ibSeq,&backendError)==
           PhxHardwareError::InvalidArgument);
    fake.failSubmitIb=-35;  // kIOReturnBusy must survive
    assert(phxHardwareSubmitIb(ops,PhxHardwareBackendKind::HostModel,1,1,ibVa,ibDw,1,7,&ibSeq,&backendError)==
           PhxHardwareError::BackendFailure);
    assert(backendError==-35);
    fake.failSubmitIb=0;
    PhxHardwareOps noSubmitIb=ops; noSubmitIb.submitIb=nullptr;
    assert(phxHardwareSubmitIb(noSubmitIb,PhxHardwareBackendKind::HostModel,1,1,ibVa,ibDw,1,7,&ibSeq,&backendError)==
           PhxHardwareError::MissingOperation);

    assert(phxHardwareFenceWait(ops,PhxHardwareBackendKind::HostModel,1,fake.sequence,50000,&backendError)==
           PhxHardwareError::None);
    assert(backendError==0);
    fake.failFenceWait=-536870186;  // kIOReturnTimeout must survive
    assert(phxHardwareFenceWait(ops,PhxHardwareBackendKind::HostModel,1,fake.sequence,50000,&backendError)==
           PhxHardwareError::BackendFailure);
    assert(backendError==-536870186);
    fake.failFenceWait=0;
    assert(phxHardwareFenceWait(ops,PhxHardwareBackendKind::HostModel,1,0,50000,&backendError)==
           PhxHardwareError::InvalidArgument);
    PhxHardwareOps noFenceWait=ops; noFenceWait.fenceWaitRange=nullptr;
    assert(phxHardwareFenceWait(noFenceWait,PhxHardwareBackendKind::HostModel,1,fake.sequence,50000,&backendError)==
           PhxHardwareError::MissingOperation);

    uint64_t vseq=0;
    assert(phxHardwareVblankRead(ops,PhxHardwareBackendKind::HostModel,0,&vseq)==PhxHardwareError::None);
    assert(vseq==fake.vblank);
    assert(phxHardwareVblankRead(ops,PhxHardwareBackendKind::HostModel,16,&vseq)==PhxHardwareError::InvalidArgument);
    assert(phxHardwareVblankWait(ops,PhxHardwareBackendKind::HostModel,0,vseq,16000000)==PhxHardwareError::None);
    assert(phxHardwareVblankWait(ops,PhxHardwareBackendKind::HostModel,0,0,16000000)==PhxHardwareError::InvalidArgument);
    PhxHardwareOps noVblankWait=ops; noVblankWait.vblankWait=waitVblankFail;
    assert(phxHardwareVblankWait(noVblankWait,PhxHardwareBackendKind::HostModel,0,vseq,16000000)==
           PhxHardwareError::BackendFailure);
    PhxHardwareOps noVblankRead=ops; noVblankRead.vblankRead=nullptr;
    assert(phxHardwareVblankRead(noVblankRead,PhxHardwareBackendKind::HostModel,0,&vseq)==
           PhxHardwareError::MissingOperation);
}
