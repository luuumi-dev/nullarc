#include <cassert>
#include <cstdint>
#include "phxcommon/PhxDpcd.h"

int main() {
    PhxDpcdCaps caps{};
    const uint8_t dpcd14[4]={0x14,0x1E,0xC4,0x80};
    assert(phxParseDpcdCaps(dpcd14,sizeof(dpcd14),caps)==PhxDpcdError::None);
    assert(caps.revision==0x14 && caps.maxLinkRateMbps==8100 && caps.maxLaneCount==4);
    assert(caps.enhancedFraming && caps.tps3 && caps.tps4);
    PhxDisplayCaps displayCaps{};
    assert(phxDpcdApplyDisplayCaps(caps,displayCaps));
    assert(displayCaps.dpcdRevision==0x14 && displayCaps.maxLinkRateMbps==8100 && displayCaps.maxLaneCount==4);
    PhxDpcdCaps invalidCaps=caps; invalidCaps.tps4=false; invalidCaps.maxLaneCount=3;
    assert(!phxDpcdApplyDisplayCaps(invalidCaps,displayCaps) && displayCaps.maxLaneCount==4);
    assert(phxParseDpcdCaps(dpcd14,3,caps)==PhxDpcdError::Truncated);

    const uint8_t dpcd10[3]={0x10,0x06,0x82};
    assert(phxParseDpcdCaps(dpcd10,sizeof(dpcd10),caps)==PhxDpcdError::None);
    assert(caps.maxLinkRateMbps==1620 && caps.maxLaneCount==2 && !caps.enhancedFraming);
    assert(!caps.tps3 && !caps.tps4);

    const uint8_t badRate[4]={0x14,0x11,4,0};
    assert(phxParseDpcdCaps(badRate,sizeof(badRate),caps)==PhxDpcdError::UnsupportedLinkRate);
    assert(caps.revision==0 && caps.maxLaneCount==0); // failure never leaves partial caps
    const uint8_t badLanes[4]={0x14,0x1E,3,0};
    assert(phxParseDpcdCaps(badLanes,sizeof(badLanes),caps)==PhxDpcdError::InvalidLaneCount);
    const uint8_t future[3]={0x20,0x01,4};
    assert(phxParseDpcdCaps(future,sizeof(future),caps)==PhxDpcdError::UnsupportedRevision);
    assert(phxParseDpcdCaps(dpcd10,2,caps)==PhxDpcdError::Truncated);
    assert(phxParseDpcdCaps(nullptr,3,caps)==PhxDpcdError::InvalidArgument);
}
