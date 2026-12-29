#include <cassert>
#include "phxcommon/PhxColorPipeline.h"
#include "phxcommon/PhxDisplayModel.h"
#include "phxcommon/PhxDisplayTopology.h"
#include "phxcommon/PhxFrontendAdapter.h"
#include "phxcommon/PhxRefreshPolicy.h"

struct Backend { bool prepare=true,publish=true,drain=true,failAllModes=false; int failMode=-1; unsigned unpublished=0; };
static bool prepare(void *p){return static_cast<Backend *>(p)->prepare;}
static bool publish(void *p){return static_cast<Backend *>(p)->publish;}
static bool drain(void *p){return static_cast<Backend *>(p)->drain;}
static bool setMode(void *p,unsigned mode){Backend *b=static_cast<Backend *>(p);return !b->failAllModes && static_cast<int>(mode)!=b->failMode;}
static void unpublish(void *p){static_cast<Backend *>(p)->unpublished++;}

int main() {
    PhxRefreshPolicy refresh(60000,120000,1000,800);
    assert(refresh.initialize(60000,0,true,true)==PhxRefreshResult::None);
    assert(refresh.observe(true,100,true,true,true,true,true)==PhxRefreshResult::None && refresh.current()==120000);
    assert(refresh.observe(false,1099,true,true,true,true,true)==PhxRefreshResult::None && refresh.current()==120000);
    assert(refresh.observe(false,1100,true,true,false,true,true)==PhxRefreshResult::Busy && refresh.current()==120000);
    assert(refresh.observe(false,1200,true,true,true,true,false)==PhxRefreshResult::Timeout && refresh.current()==120000);
    assert(refresh.observe(false,1200,true,true,true,true,true)==PhxRefreshResult::None && refresh.current()==60000);
    assert(refresh.observe(true,1201,true,true,true,true,true)==PhxRefreshResult::None && refresh.current()==120000);
    assert(refresh.observe(false,1200,true,true,true,true,true)==PhxRefreshResult::InvalidTimestamp);
    PhxRefreshPolicy noHigh(60000,120000,1000,800);
    assert(noHigh.initialize(60000,5,true,false)==PhxRefreshResult::None);
    assert(noHigh.observe(true,6,true,false,true,true,true)==PhxRefreshResult::UnsupportedMode && noHigh.current()==60000);
    PhxRefreshPolicy invalidRefresh(120000,60000,1000,800);
    assert(invalidRefresh.initialize(60000,0,true,true)==PhxRefreshResult::InvalidConfiguration);
    PhxRefreshPolicy dwellRefresh(60000,120000,1000,2000);
    assert(dwellRefresh.initialize(120000,0,true,true)==PhxRefreshResult::None);
    assert(dwellRefresh.observe(false,1000,true,true,true,true,true)==PhxRefreshResult::Busy && dwellRefresh.current()==120000);
    assert(dwellRefresh.observe(false,2000,true,true,true,true,true)==PhxRefreshResult::None && dwellRefresh.current()==60000);

    PhxDisplayCaps caps{};
    caps.modes[0]={2880,1800,3080,1840,680000,120000};
    caps.modes[1]={2880,1800,3080,1840,340000,60000};
    caps.modeCount=2;caps.externalConnectorCount=1;caps.physicalWidthMm=302;caps.physicalHeightMm=189;
    caps.backlight=PhxBacklightKind::OledAux;caps.cursor=true;caps.hdr10=true;caps.displayP3=true;
    caps.nv12=true;caps.p010=true;caps.vblank=true;caps.psr=true;
    PhxDisplayModel display(caps);
    assert(display.probe(false,false,false)==PhxDisplayError::InvalidEdid);
    assert(display.probe(false,false,true)==PhxDisplayError::None && display.fallbackActive());
    assert(display.modeIndex()==0 && display.generation()==1);
    assert(display.setMode(8,true)==PhxDisplayError::InvalidMode);
    assert(display.setMode(1,false)==PhxDisplayError::Busy);
    assert(display.setMode(1,true,false)==PhxDisplayError::Timeout && display.modeIndex()==0 && display.generation()==1);
    assert(display.setMode(1,true)==PhxDisplayError::None && display.generation()==2);
    assert(display.setColor(PhxPixelFormat::RGB10A2,PhxColorSpace::Rec2020PQ)==PhxDisplayError::None);
    assert(display.setColor(PhxPixelFormat::BGRA8,PhxColorSpace::Rec2020PQ)==PhxDisplayError::UnsupportedColor);
    assert(display.setColor(PhxPixelFormat::P010,PhxColorSpace::Rec2020PQ)==PhxDisplayError::None);
    assert(display.setColor(PhxPixelFormat::NV12,PhxColorSpace::SRGB)==PhxDisplayError::None);
    assert(display.setColor(PhxPixelFormat::Unknown,PhxColorSpace::SRGB)==PhxDisplayError::UnsupportedColor);
    assert(display.setBacklight(1700)==PhxDisplayError::None && display.backlight()==1000);
    assert(display.setBacklight(0)==PhxDisplayError::None && display.backlight()==0);
    assert(display.setCursor(64,64,64ull*64*4,true)==PhxDisplayError::None);
    assert(display.setCursor(257,64,257ull*64*4,true)==PhxDisplayError::InvalidCursor);
    assert(display.setCursor(64,64,64ull*64*4,false)==PhxDisplayError::InvalidCursor);

    uint64_t buffer=99,sequence=99;
    assert(display.queueFlip(4,17,1,1)==PhxDisplayError::StaleGeneration);
    assert(display.queueFlip(4,17,2,0)==PhxDisplayError::InvalidMode);
    assert(display.queueFlip(4,17,2,2)==PhxDisplayError::None);
    assert(display.setMode(0,true)==PhxDisplayError::Busy);
    assert(!display.tickVblank(&buffer,&sequence) && display.vblank()==1);
    assert(display.tickVblank(&buffer,&sequence) && buffer==4 && sequence==17);
    assert(display.enterPsr(false,true,true)==PhxDisplayError::Busy);
    assert(display.enterPsr(true,true,false)==PhxDisplayError::Timeout);
    assert(display.enterPsr(true,true,true)==PhxDisplayError::None && display.psrActive());
    assert(display.queueFlip(5,18,2,3)==PhxDisplayError::Busy);
    assert(display.exitPsr(false)==PhxDisplayError::Timeout && display.psrActive() && display.fallbackActive());
    assert(display.exitPsr(true)==PhxDisplayError::None && !display.psrActive() && !display.fallbackActive() && display.generation()==3);
    assert(display.queueFlip(6,17,3,3)==PhxDisplayError::StaleSequence);
    assert(display.setPower(PhxDisplayPower::Off,false,true)==PhxDisplayError::Busy);
    assert(display.setPower(PhxDisplayPower::Off,true,true)==PhxDisplayError::None);
    assert(display.setMode(0,true)==PhxDisplayError::Busy);
    assert(display.setPower(PhxDisplayPower::On,true,true)==PhxDisplayError::None && display.generation()==4);
    assert(display.setPower((PhxDisplayPower)99,true,true)==PhxDisplayError::InvalidMode);

    PhxDisplayModel reprobe(caps);
    assert(reprobe.probe(true,true,false)==PhxDisplayError::None);
    assert(reprobe.probe(false,false,false)==PhxDisplayError::InvalidEdid);
    assert(reprobe.queueFlip(0,1,1,1)==PhxDisplayError::InvalidMode);

    PhxDisplayModel pendingFlip(caps);
    assert(pendingFlip.probe(true,true,false)==PhxDisplayError::None);
    assert(pendingFlip.queueFlip(0,1,1,100)==PhxDisplayError::None);
    assert(pendingFlip.probe(false,false,true)==PhxDisplayError::Busy);
    assert(pendingFlip.abortFlip(false)==PhxDisplayError::Timeout);
    assert(pendingFlip.setPower(PhxDisplayPower::Off,true,true)==PhxDisplayError::Busy);
    assert(pendingFlip.abortFlip(true)==PhxDisplayError::None && pendingFlip.generation()==2);
    assert(pendingFlip.queueFlip(0,1,1,101)==PhxDisplayError::StaleGeneration);

    PhxDisplayCaps noBacklight=caps;noBacklight.backlight=PhxBacklightKind::None;
    PhxDisplayModel noBl(noBacklight);
    assert(noBl.setBacklight(50)==PhxDisplayError::UnsupportedBacklight);
    PhxDisplayCaps noPsr=caps;noPsr.psr=false;
    PhxDisplayModel noSelfRefresh(noPsr);
    assert(noSelfRefresh.enterPsr(true,true,true)==PhxDisplayError::UnsupportedMode);

    Backend backend{};
    PhxFrontendOps ops{prepare,publish,drain,setMode,unpublish,&backend};
    PhxIONDRVFrontendAdapter ion(PhxFrontendKind::IONDRVFramebuffer,ops);
    backend.publish=false;
    assert(ion.start()==PhxFrontendResult::BackendFailed && ion.state()==PhxFrontendState::Failed);
    assert(backend.unpublished==1);
    backend.publish=true;
    PhxAMDFBFrontendAdapter amd(PhxFrontendKind::PhxAMDFB,ops);
    assert(amd.start()==PhxFrontendResult::None && amd.state()==PhxFrontendState::Published);
    backend.drain=false;
    assert(amd.setMode(1)==PhxFrontendResult::Busy && amd.activeMode()==0);
    assert(amd.stop()==PhxFrontendResult::Busy && amd.state()==PhxFrontendState::Published);
    backend.drain=true;backend.failMode=1;
    assert(amd.setMode(1)==PhxFrontendResult::BackendFailed && amd.activeMode()==0);
    assert(amd.state()==PhxFrontendState::Published && backend.unpublished==1);
    backend.failAllModes=true;
    assert(amd.setMode(2)==PhxFrontendResult::BackendFailed && amd.activeMode()==0);
    assert(amd.state()==PhxFrontendState::Failed && backend.unpublished==2);

    PhxConnectorModel connector{};
    connector.id=1; connector.type=PhxConnectorType::EmbeddedDisplayPort; connector.connected=true;
    connector.hdr10=true; connector.displayP3=true; connector.nv12=true; connector.p010=true;
    connector.maxBpc=10; connector.modeCount=2; connector.modes[0]=caps.modes[0]; connector.modes[1]=caps.modes[1];
    connector.present.directScanout=true; connector.present.gpuResolve=true; connector.present.cpuReadable=true;
    connector.present.hdr10=true; connector.present.p3=true; connector.present.nv12=true; connector.present.p010=true;
    connector.present.scanoutWidth=2880; connector.present.scanoutHeight=1800; connector.present.generation=7;
    PhxPlaneModel primary{};
    primary.id=2; primary.role=PhxPlaneRole::Primary;
    primary.formatMask=phxPlaneFormatBit(PhxPixelFormat::BGRA8)|phxPlaneFormatBit(PhxPixelFormat::RGB10A2);
    primary.minWidth=1; primary.minHeight=1; primary.maxWidth=4096; primary.maxHeight=4096;
    PhxDisplayTopologyModel topology;
    assert(topology.configure(&connector,1,&primary,1,7)==PhxAtomicError::None);
    assert(topology.configure(&connector,0,&primary,1,7)==PhxAtomicError::InvalidArgument);
    PhxConnectorModel duplicateConnectors[2]={connector,connector};
    assert(topology.configure(duplicateConnectors,2,&primary,1,7)==PhxAtomicError::InvalidTopology);
    assert(topology.generation()==7); // failed reconfiguration leaves the previous topology intact
    PhxAtomicDisplayRequest request{};
    request.connectorId=1; request.primaryPlaneId=2; request.generation=7; request.targetVblank=5;
    request.mode=caps.modes[0];
    request.surface={2880,1800,11520,11520ull*1800,7,8,0,PhxPixelFormat::BGRA8,
                     PhxBacking::ScanoutMemory,PhxColorSpace::SRGB,false};
    PhxAtomicDisplayEnvironment atomicEnv{4,8,true,true,true};
    PhxAtomicDisplayResult atomicResult{};
    assert(topology.commit(request,atomicEnv,&atomicResult)==PhxAtomicError::None);
    assert(atomicResult.sequence==1 && atomicResult.path==PhxPresentPath::DirectScanout &&
           atomicResult.targetVblank==5 && atomicResult.connectorId==1 && atomicResult.primaryPlaneId==2);
    uint64_t switchedGeneration=0;
    request.targetVblank=4;
    assert(topology.commit(request,atomicEnv,&atomicResult)==PhxAtomicError::StaleVblank && topology.sequence()==1);
    request.targetVblank=6; atomicEnv.queuesDrained=false;
    assert(topology.commit(request,atomicEnv,&atomicResult)==PhxAtomicError::Busy && topology.sequence()==1);
    atomicEnv.queuesDrained=true; atomicEnv.backendAck=false;
    assert(topology.commit(request,atomicEnv,&atomicResult)==PhxAtomicError::Timeout && topology.sequence()==1);
    atomicEnv.backendAck=true; atomicEnv.retiredRenderFence=7;
    assert(topology.commit(request,atomicEnv,&atomicResult)==PhxAtomicError::FencePending && topology.sequence()==1);
    atomicEnv.retiredRenderFence=8;
    request.generation=6;
    assert(topology.commit(request,atomicEnv,&atomicResult)==PhxAtomicError::StaleGeneration);
    request.generation=7; request.connectorId=3;
    assert(topology.commit(request,atomicEnv,&atomicResult)==PhxAtomicError::NotFound);
    request.connectorId=1; request.primaryPlaneId=3;
    assert(topology.commit(request,atomicEnv,&atomicResult)==PhxAtomicError::UnsupportedPlane);
    request.primaryPlaneId=2; request.surface.format=PhxPixelFormat::NV12;
    assert(topology.commit(request,atomicEnv,&atomicResult)==PhxAtomicError::UnsupportedFormat);
    request.surface.format=PhxPixelFormat::BGRA8; request.surface.width=1440; request.surface.height=900;
    request.surface.pitch=5760; request.surface.bytes=5760ull*900; request.surface.scaling=true;
    assert(topology.commit(request,atomicEnv,&atomicResult)==PhxAtomicError::UnsupportedMode);
    request.surface={2880,1800,11520,11520ull*1800,7,8,0,PhxPixelFormat::RGB10A2,
                     PhxBacking::ScanoutMemory,PhxColorSpace::Rec2020PQ,false};
    connector.maxBpc=8;
    assert(topology.configure(&connector,1,&primary,1,7)==PhxAtomicError::None);
    assert(topology.commit(request,atomicEnv,&atomicResult)==PhxAtomicError::UnsupportedFormat);
    request.mode=caps.modes[1]; request.targetVblank=6;
    assert(topology.commit(request,atomicEnv,&atomicResult)==PhxAtomicError::UnsupportedMode && topology.sequence()==0);
    assert(topology.setMode(1,caps.modes[1],7,false,true,true,&switchedGeneration)==PhxAtomicError::Busy);
    assert(topology.generation()==7);
    assert(topology.setMode(1,caps.modes[1],7,true,true,false,&switchedGeneration)==PhxAtomicError::Timeout);
    assert(topology.generation()==7);
    assert(topology.setMode(1,caps.modes[1],7,true,true,true,&switchedGeneration)==PhxAtomicError::None);
    assert(switchedGeneration==8 && topology.generation()==8);
    request.generation=7;
    assert(topology.commit(request,atomicEnv,&atomicResult)==PhxAtomicError::StaleGeneration);
    request.generation=switchedGeneration;
    request.surface={2880,1800,11520,11520ull*1800,switchedGeneration,8,0,PhxPixelFormat::BGRA8,
                     PhxBacking::ScanoutMemory,PhxColorSpace::SRGB,false};
    assert(topology.commit(request,atomicEnv,&atomicResult)==PhxAtomicError::None);
    assert(atomicResult.sequence==1 && atomicResult.generation==8);

    // Colour pipeline: gamma/CSC/gamut/depth gating and format-depth agreement.
    PhxColorPipelineCaps colorCaps{};
    colorCaps.gamma=true; colorCaps.csc=true; colorCaps.p3=true; colorCaps.rec2020=true; colorCaps.tenBit=true;
    PhxColorPipeline color(colorCaps);
    assert(color.depth()==8 && color.gamut()==PhxGamut::SRGB && !color.gammaSet() && !color.cscSet());
    uint16_t ramp[1024];
    for(unsigned i=0;i<1024;i++) ramp[i]=(uint16_t)(i*64);
    assert(color.setGamma(ramp,1024,false)==PhxColorError::None);
    assert(color.rampEntries()==1024 && color.rampAt(1)==64 && color.gammaSet());
    assert(color.setGamma(ramp,512,false)==PhxColorError::Unsupported);
    assert(color.setGamma(ramp,256,true)==PhxColorError::Busy);
    assert(color.setGamma(nullptr,256,false)==PhxColorError::Unsupported);
    int32_t csc[9]={1,0,0, 0,1,0, 0,0,1};
    assert(color.setCsc(csc,false)==PhxColorError::None && color.cscSet() && color.cscAt(4)==1);
    int32_t badCsc[9]={1,-1,0, 0,1,0, 0,0,1};
    assert(color.setCsc(badCsc,false)==PhxColorError::InvalidMatrix);
    assert(color.setCsc(csc,true)==PhxColorError::Busy);
    assert(color.setGamut(PhxGamut::DisplayP3)==PhxColorError::None);
    assert(color.setDepth(12)==PhxColorError::InvalidDepth);
    assert(color.setDepth(10)==PhxColorError::None && color.depth()==10);
    assert(color.setGamut(PhxGamut::Rec2020)==PhxColorError::None && color.gamut()==PhxGamut::Rec2020);
    assert(color.verify(PhxPixelFormat::BGRA8)==PhxColorError::InvalidDepth);
    assert(color.verify(PhxPixelFormat::RGB10A2)==PhxColorError::None);
    assert(color.setDepth(8)==PhxColorError::None);
    assert(color.verify(PhxPixelFormat::BGRA8)==PhxColorError::None);
    assert(color.verify(PhxPixelFormat::RGB10A2)==PhxColorError::InvalidDepth);
    PhxColorPipelineCaps sdrCaps{};
    PhxColorPipeline sdr(sdrCaps);
    assert(sdr.setGamma(ramp,256,false)==PhxColorError::Unsupported);
    assert(sdr.setCsc(csc,false)==PhxColorError::Unsupported);
    assert(sdr.setGamut(PhxGamut::DisplayP3)==PhxColorError::Unsupported);
    assert(sdr.setDepth(10)==PhxColorError::Unsupported);
}
