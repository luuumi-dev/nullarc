import subprocess
import tempfile
import unittest
from test_native_bo_lifetime import ROOT, method


class TableReuse(unittest.TestCase):
    def test_sparse(self):
        src = (ROOT / 'src/phxbringup/PhxBringup.cpp').read_text()
        code = r'''
#include <cassert>
#include <cstdint>
using IOReturn=int;
constexpr int kFirstUserVmid=8,kNumUserVmids=8,kIOReturnBusy=1,kIOReturnTimeout=2;
constexpr uint64_t kPtAddrMask=0xfffffffff000ULL;
int gPtBusy,gPtFull,gPtReused;
void OSAddAtomic64(int n,int *p){*p+=n;}
struct VmCtx {uint64_t phys=4096,used=1,pages=5,hw=0; unsigned spareCount=0; uint64_t spare[32]{};};
struct PhxBringup {
    uint64_t tables[6][512]{};
    struct Slot {int lastSeq=0;} hwv[8];
    int gpuRetiredLocked(){return 0;}
    void flushLine(uint64_t*){}
    bool flushOK=false;
    bool vmFlushTlb(unsigned){return flushOK;}
    void trimTables(VmCtx&,bool){}
    bool finishUnmap(VmCtx&,uint64_t,uint64_t);
    uint64_t *ptTable(VmCtx&,uint64_t p){assert(p && p<=20480);return tables[p/4096];}
    uint64_t ptTablePhys(VmCtx&,unsigned i){return (i+1)*4096;}
    uint64_t *emptyTableLink(VmCtx&,uint64_t,uint64_t,unsigned);
    uint64_t *vmPte(VmCtx&,uint64_t,bool,int*);
};
''' + method(src,'bool PhxBringup::finishUnmap(') + '\n' + method(src,'uint64_t *PhxBringup::emptyTableLink(') + '\n' + method(src,'uint64_t *PhxBringup::vmPte(') + r'''
int main(){
    VmCtx c;
    PhxBringup b;
    int err=0;
    auto get=[&](uint64_t i,bool alloc=true){return b.vmPte(c,i<<21,alloc,&err);};
    *get(0)=123;
    for(int i=1;i<500;i++){
        auto p=get(i);
        assert(p && !*p && *get(0,false)==123);
        if(i>1) assert(!get(i-1,false));
        *p=17;
        assert(!get(501) && gPtFull==i);
        *p=0;
    }
    assert(gPtReused==498);
    c.hw=8;
    b.flushOK=true;
    b.hwv[0].lastSeq=1;
    assert(b.finishUnmap(c,0,500ULL<<21) && !c.spareCount);
    b.hwv[0].lastSeq=0;
    assert(b.finishUnmap(c,0,500ULL<<21) && c.spareCount==1);
    assert(*get(0,false)==123 && !get(499,false));
    b.hwv[0].lastSeq=1;
    assert(get(499) && !c.spareCount);
    b.flushOK=false;
    c.hw=8;
    b.hwv[0].lastSeq=1;
    assert(!get(500) && err==1 && get(499,false));
    b.hwv[0].lastSeq=0;
    assert(!get(500) && err==2 && !get(499,false) && !get(500,false));
    assert(*get(0,false)==123 && gPtReused==499);
    *get(0,false)=0;
    assert(!b.finishUnmap(c,0,4096) && !c.spareCount);
}
'''
        with tempfile.TemporaryDirectory() as d:
            subprocess.run(['clang++','-std=c++17','-x','c++','-','-o',d+'/test'],
                           input=code,text=True,check=True)
            subprocess.run([d+'/test'],check=True)

    def test_trim(self):
        src = (ROOT / 'src/phxbringup/PhxBringup.cpp').read_text()
        code = r'''
#include <cassert>
#include <cstdint>
int gPtReturned;
void OSAddAtomic64(int n, int *p){*p+=n;}
constexpr unsigned kPtChunkPages=16, kPtChunkBytes=65536;
struct Page {bool released=false; void release(){assert(!released);released=true;}};
struct VmCtx {
    unsigned used=48, spareCount=16;
    uint64_t spare[32]{}, chunkPhys[3]{65536,131072,196608};
    Page *chunk[3]{};
};
struct PhxBringup { void trimTables(VmCtx&,bool); };
''' + method(src,'void PhxBringup::trimTables(') + r'''
int main(){
    PhxBringup b;
    Page root,mid,tail;
    VmCtx c;
    c.chunk[0]=&root;c.chunk[1]=&mid;c.chunk[2]=&tail;
    for(unsigned i=0;i<15;i++) c.spare[i]=196608+i*4096;
    c.spare[15]=131072;
    b.trimTables(c,false);
    assert(!gPtReturned && c.used==48);
    c.spare[c.spareCount++]=196608+15*4096;
    b.trimTables(c,false);
    assert(gPtReturned==1 && tail.released && !c.chunk[2] && !c.chunkPhys[2]);
    assert(c.used==32 && c.spareCount==1 && c.spare[0]==131072);
    b.trimTables(c,true);
    assert(gPtReturned==2 && !root.released && mid.released && !c.spareCount);
}
'''
        with tempfile.TemporaryDirectory() as d:
            subprocess.run(['clang++','-std=c++17','-x','c++','-','-o',d+'/test'],
                           input=code,text=True,check=True)
            subprocess.run([d+'/test'],check=True)
