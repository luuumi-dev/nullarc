#include <cassert>
#include <cstdint>
#include <cstring>
#include "phxcommon/PhxEdid.h"

static void checksum(uint8_t *block) {
    block[127]=0;
    uint8_t sum=0;
    for(unsigned i=0;i<127;i++) sum=static_cast<uint8_t>(sum+block[i]);
    block[127]=static_cast<uint8_t>(0u-sum);
}

static void timing(uint8_t *dtd,uint16_t clock10KHz,uint16_t width,uint16_t hBlank,
                   uint16_t height,uint16_t vBlank,bool interlaced=false) {
    std::memset(dtd,0,18);
    dtd[0]=static_cast<uint8_t>(clock10KHz); dtd[1]=static_cast<uint8_t>(clock10KHz>>8);
    dtd[2]=static_cast<uint8_t>(width); dtd[3]=static_cast<uint8_t>(hBlank);
    dtd[4]=static_cast<uint8_t>(((width>>8)&0x0F)<<4 | ((hBlank>>8)&0x0F));
    dtd[5]=static_cast<uint8_t>(height); dtd[6]=static_cast<uint8_t>(vBlank);
    dtd[7]=static_cast<uint8_t>(((height>>8)&0x0F)<<4 | ((vBlank>>8)&0x0F));
    dtd[17]=interlaced?0x9A:0x1A;
}

static void base(uint8_t *edid) {
    std::memset(edid,0,128);
    const uint8_t header[8]={0,255,255,255,255,255,255,0};
    std::memcpy(edid,header,8);
    edid[18]=1; edid[19]=4; edid[21]=30; edid[22]=18;
    timing(edid+54,14850,1920,280,1080,45);
    checksum(edid);
}

int main() {
    uint8_t edid[384]{};
    PhxEdidInfo info{};
    assert(phxParseEdid(nullptr,128,info)==PhxEdidError::InvalidArgument);
    base(edid);
    assert(phxParseEdid(edid,127,info)==PhxEdidError::Truncated);
    assert(phxParseEdid(edid,128,info)==PhxEdidError::None);
    assert(info.version==1 && info.revision==4 && info.modeCount==1);
    assert(info.physicalWidthMm==300 && info.physicalHeightMm==180);
    assert(info.modes[0].width==1920 && info.modes[0].height==1080);
    assert(info.modes[0].totalWidth==2200 && info.modes[0].totalHeight==1125);
    assert(info.modes[0].pixelClockKHz==148500 && info.modes[0].refreshMilliHz==60000);
    PhxDisplayCaps caps{};
    assert(phxEdidApplyDisplayCaps(info,caps));
    PhxDisplayModel display(caps);
    assert(display.probe(true,true,false)==PhxDisplayError::None);
    assert(display.modeIndex()==0 && caps.physicalWidthMm==300 && caps.physicalHeightMm==180);

    uint8_t bad[128]; std::memcpy(bad,edid,128); bad[54] ^= 1;
    assert(phxParseEdid(bad,sizeof(bad),info)==PhxEdidError::BadChecksum);
    std::memcpy(bad,edid,128); bad[0]=1; checksum(bad);
    assert(phxParseEdid(bad,sizeof(bad),info)==PhxEdidError::BadHeader);
    std::memcpy(bad,edid,128); bad[19]=5; checksum(bad);
    assert(phxParseEdid(bad,sizeof(bad),info)==PhxEdidError::UnsupportedVersion);
    std::memcpy(bad,edid,128); std::memcpy(bad+72,edid+54,18);
    bad[72+2]=0; bad[72+3]=0; bad[72+4]=0; checksum(bad);
    assert(phxParseEdid(bad,sizeof(bad),info)==PhxEdidError::InvalidTiming && info.modeCount==0);

    std::memcpy(bad,edid,128); bad[54+17] |= 0x80; checksum(bad);
    assert(phxParseEdid(bad,sizeof(bad),info)==PhxEdidError::NoUsableMode);
    assert(info.modeCount==0 && info.interlacedModesSkipped==1);

    edid[126]=1; checksum(edid);
    uint8_t *cta=edid+128; std::memset(cta,0,128); cta[0]=2; cta[1]=3; cta[2]=4;
    timing(cta+4,14850,1920,280,1080,45); checksum(cta);
    assert(phxParseEdid(edid,256,info)==PhxEdidError::None);
    assert(info.extensionCount==1 && info.modeCount==1); // duplicate CTA timing is de-duplicated
    cta[2]=3; checksum(cta);
    assert(phxParseEdid(edid,256,info)==PhxEdidError::InvalidExtension && info.modeCount==0);
    cta[2]=0; checksum(cta);
    edid[126]=2; checksum(edid);
    assert(phxParseEdid(edid,256,info)==PhxEdidError::Truncated);
}
