#include <cassert>
#include "phxcommon/PhxOptionalEngineModel.h"

static PhxFirmwareIdentity firmware() {
    PhxFirmwareIdentity fw{}; fw.version=0x402; fw.expectedBytes=1024; fw.actualBytes=1024;
    for (unsigned i=0;i<32;i++) fw.expectedSha256[i]=fw.actualSha256[i]=(uint8_t)(i*7+1);
    return fw;
}

int main() {
    auto fw=firmware();
    PhxVcnModel vcn;
    assert(vcn.loadFirmware(fw,false,false)==PhxEngineResult::Busy && vcn.state()==PhxOptionalEngineState::Off);
    auto bad=fw;bad.actualBytes--;
    assert(vcn.loadFirmware(bad,true,false)==PhxEngineResult::FirmwareMismatch && vcn.state()==PhxOptionalEngineState::Faulted);
    PhxVcnModel failed;
    assert(failed.loadFirmware(fw,true,true)==PhxEngineResult::Timeout && failed.state()==PhxOptionalEngineState::Faulted);
    PhxVcnModel ready;
    assert(ready.loadFirmware(fw,true,false)==PhxEngineResult::None && ready.state()==PhxOptionalEngineState::Running);
    assert(ready.decode(PhxMediaCodec::HEVC,100,1920,1080,1000,true,true)==PhxEngineResult::UnsupportedCodec);
    assert(ready.decode(PhxMediaCodec::H264,100,0,1080,1000,true,true)==PhxEngineResult::BadSurface);
    assert(ready.decode(PhxMediaCodec::H264,100,1920,1080,1920ull*1080,true,true)==PhxEngineResult::BadSurface);
    assert(ready.decode(PhxMediaCodec::H264,100,1921,1080,1921ull*1080*2,true,true)==PhxEngineResult::BadSurface);
    assert(ready.decode(PhxMediaCodec::H264,100,1920,1080,1920ull*1080*3/2,false,true)==PhxEngineResult::NoMemory);
    assert(ready.decode(PhxMediaCodec::H264,100,1920,1080,1920ull*1080*3/2,true,true)==PhxEngineResult::None);
    assert(ready.submitted()==1 && ready.retired()==1);
    assert(ready.loadFirmware(fw,true,false)==PhxEngineResult::InvalidState);
    PhxVcnModel hung;
    assert(hung.loadFirmware(fw,true,false)==PhxEngineResult::None);
    assert(hung.decode(PhxMediaCodec::H264,100,1920,1080,1920ull*1080*3/2,true,false)==PhxEngineResult::Timeout);
    assert(hung.state()==PhxOptionalEngineState::Faulted && hung.retired()==0);

    PhxDmubModel dmub;
    assert(dmub.start(fw,false)==PhxEngineResult::None);
    assert(dmub.command(1,false,true,true)==PhxEngineResult::Busy);
    assert(dmub.command(1,true,false,true)==PhxEngineResult::Busy);
    assert(dmub.command(1,true,true,false)==PhxEngineResult::Timeout);
    assert(dmub.state()==PhxOptionalEngineState::Faulted);
    assert(dmub.command(1,true,true,true)==PhxEngineResult::InvalidState);
}
