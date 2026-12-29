#include <cassert>
#include <cstdint>
#include "phxcommon/PhxAux.h"

struct FakeAux {
    PhxAuxReply replies[8]{};
    uint8_t replyCount{0}, cursor{0}, payload{0x5A};
    uint32_t address{0};
    uint8_t length{0};
    bool write{false};
};

static PhxAuxReply transfer(void *context,uint32_t address,uint8_t *data,uint8_t length,bool write) {
    auto *fake=static_cast<FakeAux *>(context);
    fake->address=address; fake->length=length; fake->write=write;
    const uint8_t index=fake->cursor++;
    const PhxAuxReply reply=index<fake->replyCount?fake->replies[index]:PhxAuxReply::Timeout;
    if(reply==PhxAuxReply::Ack && !write) for(uint8_t i=0;i<length;i++) data[i]=(uint8_t)(fake->payload+i);
    return reply;
}

int main() {
    FakeAux fake{};
    PhxAuxTransport transport{transfer,&fake};
    uint8_t bytes[4]={1,2,3,4};
    fake.replies[0]=PhxAuxReply::Defer; fake.replies[1]=PhxAuxReply::Defer; fake.replies[2]=PhxAuxReply::Ack;
    fake.replyCount=3;
    PhxAuxOutcome result=phxAuxTransfer(transport,0xF0000,bytes,4,false,2);
    assert(result.error==PhxAuxError::None && result.attempts==3 && result.deferRetries==2);
    assert(bytes[0]==0x5A && bytes[3]==0x5D && fake.address==0xF0000 && fake.length==4 && !fake.write);

    fake={}; fake.replies[0]=PhxAuxReply::Nack; fake.replyCount=1;
    bytes[0]=1; bytes[1]=2; bytes[2]=3; bytes[3]=4;
    result=phxAuxTransfer(transport,0x123,bytes,4,false,4);
    assert(result.error==PhxAuxError::Nack && result.attempts==1);
    assert(bytes[0]==1 && bytes[3]==4);

    fake={}; fake.replies[0]=PhxAuxReply::Defer; fake.replies[1]=PhxAuxReply::Defer; fake.replyCount=2;
    result=phxAuxTransfer(transport,0x123,bytes,4,false,1);
    assert(result.error==PhxAuxError::DeferExhausted && result.attempts==2 && result.deferRetries==1);
    assert(bytes[0]==1 && bytes[3]==4);

    fake={}; fake.replies[0]=PhxAuxReply::Timeout; fake.replyCount=1;
    result=phxAuxTransfer(transport,0x123,bytes,4,false,4);
    assert(result.error==PhxAuxError::Timeout && result.attempts==1);
    assert(bytes[0]==1 && bytes[3]==4);

    fake={}; fake.replies[0]=PhxAuxReply::Ack; fake.replyCount=1;
    result=phxAuxTransfer(transport,0x123,bytes,4,true,0);
    assert(result.error==PhxAuxError::None && fake.write && bytes[0]==1);
    assert(phxAuxTransfer(transport,0x100000,bytes,4,false,1).error==PhxAuxError::InvalidAddress);
    assert(phxAuxTransfer(transport,0xFFFFE,bytes,4,false,1).error==PhxAuxError::InvalidAddress);
    assert(phxAuxTransfer(transport,0,bytes,17,false,1).error==PhxAuxError::InvalidLength);
    assert(phxAuxTransfer(transport,0,bytes,0,false,1).error==PhxAuxError::InvalidLength);
    assert(phxAuxTransfer(transport,0,nullptr,1,false,1).error==PhxAuxError::InvalidLength);
    assert(phxAuxTransfer(transport,0,bytes,1,false,33).error==PhxAuxError::InvalidRetryBudget);
    assert(phxAuxTransfer(PhxAuxTransport{},0,bytes,1,false,1).error==PhxAuxError::InvalidTransport);
}
