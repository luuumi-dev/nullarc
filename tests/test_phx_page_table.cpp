#include <cassert>
#include <map>
#include "phxbringup/PhxPageTable.h"
#include "phxbringup/PhxRange.h"

int main() {
    constexpr uint64_t root=0x1000, l3=0x2000, l2=0x3000, l1=0x4000, leaf=0x9000;
    std::map<uint64_t,uint64_t> entries{
        {root, l3|3}, {l3, l2|3}, {l2, l1|3}, {l1, leaf|0x77}, {l1+8, 0xA000|0x77},
    };
    auto reader=[&](uint64_t at,uint64_t *value) {
        auto it=entries.find(at);
        if(it==entries.end()) return false;
        *value=it->second;
        return true;
    };
    PhxPtWalk walk;
    assert(phxPtWalk4(root, 0, reader, walk)==PhxPtWalkError::None);
    assert(walk.physical==leaf && walk.entry[3]==(leaf|0x77));
    assert(walk.entryAddress[0]==root && walk.entryAddress[3]==l1);
    assert(phxPtWalk4(root, 0, reader, walk, PhxPtAccessRead|PhxPtAccessExecute)==PhxPtWalkError::None);
    assert(phxPtLeafHasAccess(leaf|0x77, PhxPtAccessRead|PhxPtAccessWrite|PhxPtAccessExecute));
    assert(!phxPtLeafHasAccess(leaf|0x57, PhxPtAccessRead));
    assert(phxPtWalk4(root, 0, reader, walk, 0x80)==PhxPtWalkError::InvalidAccess);
    entries[l1]=leaf|(0x77 & ~(1ull<<5));
    assert(phxPtWalk4(root, 0, reader, walk, PhxPtAccessRead|PhxPtAccessExecute)==
           PhxPtWalkError::InsufficientLeafPermissions);
    entries[l1]=leaf|0x77;
    unsigned visited=0;
    auto visit=[&](uint64_t index,const PhxPtWalk &page,PhxPtWalkError error) {
        assert(index==visited && error==PhxPtWalkError::None);
        assert(page.physical==(visited ? 0xA000 : 0x9000));
        visited++;
    };
    assert(phxPtWalkRange(root,0xff0,32,reader,visit,2)==PhxPtWalkError::None && visited==2);
    visited=0;
    assert(phxPtWalkRange(root,0xff0,32,reader,visit,2,PhxPtAccessRead|PhxPtAccessExecute)==
           PhxPtWalkError::None && visited==2);
    assert(phxPtWalkRange(root,0xff0,32,reader,visit,1)==PhxPtWalkError::RangeTooLarge);
    assert(phxPtWalkRange(root,0xfffffffffffffff0ull,32,reader,visit,2)==PhxPtWalkError::InvalidRange);
    assert(phxPtWalk4(0,0,reader,walk)==PhxPtWalkError::InvalidRoot);
    assert(phxPtWalk4(root,1ull<<48,reader,walk)==PhxPtWalkError::NonCanonicalVa);
    entries[root]=l3|1;
    assert(phxPtWalk4(root,0,reader,walk)==PhxPtWalkError::NonSystemTable);
    entries[root]=l3|3; entries[l3]=0;
    assert(phxPtWalk4(root,0,reader,walk)==PhxPtWalkError::NotPresent);
    entries[l3]=l2|3; entries[l2]=l1|3; entries.erase(l1);
    assert(phxPtWalk4(root,0,reader,walk)==PhxPtWalkError::ReadFailed);

    const uint64_t highRoot=0x1000;
    entries[highRoot+0x800]=0x2000|3;
    entries[0x2000]=0x3000|3;
    entries[0x3000]=0x4000|3;
    // Canonical upper-half VA: all four indices resolve to entry zero.
    entries[0x4000]=0xA000|0x77;
    assert(phxPtWalk4(highRoot,0xFFFF800000000000ull,reader,walk)==PhxPtWalkError::None);
    assert(walk.physical==0xA000);
    assert(walk.va==0xFFFF800000000000ull);
    assert(!phxRangesOverlap(0,0,0,10));
    assert(phxRangesOverlap(0,16,15,2));
    assert(!phxRangesOverlap(0,16,16,2));
    assert(phxRangesOverlap(UINT64_MAX-2,8,1,1));
}
