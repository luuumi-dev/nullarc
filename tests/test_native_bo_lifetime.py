"""Execute the actual native BO-free, deferred-retirement and VMID-release methods against kernel stubs."""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


def method(source, signature):
    start = source.index(signature)
    brace = source.index('{', start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


class NativeLifetimeTest(unittest.TestCase):
    def test_real_bo_free_defers_memory_until_fence(self):
        source = (ROOT / 'src/phxbringup/PhxBringup.cpp').read_text()
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
using IOReturn = int;
using SInt64 = long long;
constexpr int kIOReturnBadArgument=1, kIOReturnNotFound=2, kIOReturnBusy=3, kIOReturnSuccess=0;
constexpr int kIOReturnNotReady=5;
constexpr int kMaxMaps=2, kMaxDeferredBos=2, PHXN_MAX_BOS=2;
constexpr uint32_t PHXN_PLACED_HI_POOL=1;
enum { TR_FREE_REQUEST=4, TR_DEFERRED=5, TR_DESTROY=6 };
SInt64 gHostUsedTotal=0, gGttUsedTotal=0, gHiUsedTotal=0, gVisUsedTotal=0, gMapSlotsUsed=0;
SInt64 gDeferredBytes=0, gDeferredSlotsUsed=0, gDeferredHwm=0, gDeferredFull=0, gLiveBos=1;
SInt64 gUnmapFreedCtx=0, gUnmapHeld=0;
uint64_t mach_absolute_time() { return 100; }
SInt64 OSAddAtomic64(SInt64 delta, volatile SInt64 *value) { return __sync_add_and_fetch(value, delta); }
template<class... T> void IOLog(const char *, T...) {}
template<class... T> void phxTrace(T...) {}
template<class... T> void phxDefTrace(T...) {}
struct Memory { unsigned releases=0, completes=0; void release() { releases++; } void complete() { completes++; } };
struct IOExternalMethodArguments { uint64_t scalarInput[1]; };
bool shape(IOExternalMethodArguments *, int, int, int, int) { return true; }
struct Owner {
    uint64_t retired=0;
    unsigned unmaps=0;
    uint64_t gpuRetired() { return retired; }
    int unmapError=0;
    int vmUnmap(uint32_t, uint64_t, uint64_t) { unmaps++; return unmapError; }
    bool vmCtxGone(uint32_t) const { return false; }
    bool releaseMemory(uint64_t h) { reinterpret_cast<Memory *>(static_cast<uintptr_t>(h))->release(); return true; }
};
struct IOAccelPhxNativeClient {
    struct Bo { Memory *md=nullptr; uint64_t size=0; uint32_t domain=2, bits=0; uint8_t *kva=nullptr; bool host=false; uint32_t gen=1; } storage[2]; Bo *bos=storage;
    uint32_t pendingUnmaps=0;
    bool retireMappings(uint64_t);
    struct Map { bool used=false; uint32_t handle=0; uint64_t va=0, size=0, off=0; uint32_t flags=0; uint64_t retireSeq=0; } records[kMaxMaps]; Map *maps=records;
    struct DeferredBo { bool used=false, host=false; Memory *md=nullptr; uint64_t va=0, size=0, seq=0, ts=0; uint32_t domain=0, bits=0, vmid=0; } deferred[kMaxDeferredBos];
    Owner *owner;
    uint32_t cid=1;
    uint64_t lastSeq=7, hostUsed=0, gttUsed=8, hiUsed=0, visUsed=0;
    uint32_t vmid=1;
    Bo *findBo(uint32_t h) { return h==1 && bos[1].md ? &bos[1] : nullptr; }
    void boRelease(Bo &b) { if (b.host) b.md->complete(); b.md->release(); b=Bo{}; }
    unsigned deferredCount=0;
    void reclaimBeforeAllocation();
    void retireDeferred(uint64_t);
    void retireFences(uint64_t retired, bool=true) { retireDeferred(retired); }
    void freeAll();
    IOReturn doBoFree(IOExternalMethodArguments *);
};
'''
        code += method(source, 'bool IOAccelPhxNativeClient::retireMappings(')
        code += method(source, 'void IOAccelPhxNativeClient::reclaimBeforeAllocation(')
        code += method(source, 'void IOAccelPhxNativeClient::retireDeferred(')
        code += method(source, 'void IOAccelPhxNativeClient::freeAll(')
        code += method(source, 'IOReturn IOAccelPhxNativeClient::doBoFree(')
        code += r'''
int main() {
    Owner owner; Memory memory;
    IOAccelPhxNativeClient client; client.owner=&owner; client.bos[1]={&memory,8,2,0,nullptr,false,1};
    client.maps[0]={true,1,4096,4096,0,0,7};
    client.maps[1]={true,1,8192,4096,0,0,7};
    client.pendingUnmaps=2;
    gMapSlotsUsed=2;
    IOExternalMethodArguments args{{1}};
    /* fence still in flight: refuse so RADV's MEM-1 pending list keeps the wrapper and its VA reservation */
    assert(client.doBoFree(&args)==kIOReturnBusy);
    assert(client.bos[1].md==&memory && !memory.releases && owner.unmaps==0 && client.gttUsed==8);
    assert(client.maps[0].used && client.maps[0].handle==1 && client.maps[0].retireSeq==7 && client.pendingUnmaps==2);
    /* fence retired but the TLB flush fails: the mapping stays held and the free stays refused */
    owner.retired=7; owner.unmapError=4;
    assert(client.doBoFree(&args)==kIOReturnBusy);
    assert(client.bos[1].md==&memory && client.maps[0].used && gMapSlotsUsed==2 && memory.releases==0);
    /* flush succeeds: mappings retire, then the BO is released */
    owner.unmapError=0;
    assert(client.doBoFree(&args)==kIOReturnSuccess);
    assert(owner.unmaps==3 && !client.pendingUnmaps && !gMapSlotsUsed);
    assert(!client.maps[0].used && !client.maps[1].used);
    assert(memory.releases==1 && !client.bos[1].md && client.gttUsed==0);
    assert(client.doBoFree(&args)==kIOReturnNotFound);

    IOAccelPhxNativeClient immediate; immediate.owner=&owner; immediate.lastSeq=0;
    OSAddAtomic64(1, &gLiveBos);
    immediate.bos[1]={&memory,8,2,0,nullptr,false,2};
    immediate.maps[0]={true,1,8192,4096,0,0};
    ++gMapSlotsUsed;
    owner.unmapError=4;
    assert(immediate.doBoFree(&args)==kIOReturnBusy && immediate.bos[1].md==&memory && immediate.maps[0].used);
    assert(memory.releases==1 && immediate.gttUsed==8);
    owner.unmapError=0;
    assert(immediate.doBoFree(&args)==kIOReturnSuccess);
    assert(!immediate.bos[1].md && !immediate.maps[0].used && memory.releases==2);
    assert(gMapSlotsUsed==0);
    IOAccelPhxNativeClient close; close.owner=&owner;
    close.maps[0]={true,1,4096,4096,0,0};
    close.maps[1]={true,0,8192,4096,0,0,8};
    gMapSlotsUsed=2; close.pendingUnmaps=1;
    close.vmid=0; // vmidFree already retired the entire address space
    unsigned calls=owner.unmaps;
    close.freeAll(); close.freeAll();
    assert(owner.unmaps==calls && !gMapSlotsUsed && !close.pendingUnmaps);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp)
            (path / 'test.cpp').write_text(code)
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
            subprocess.run([str(path / 'test')], check=True)

    def test_close_defers_and_reaps_real_client_methods(self):
        source = (ROOT / 'src/phxbringup/PhxBringup.cpp').read_text()
        code = r'''
#include <cassert>
#include <cstdint>
using IOReturn = int;
constexpr int kIOReturnSuccess=0;
struct Lock { bool held=false; };
void IOLockLock(Lock *l) { assert(!l->held); l->held=true; }
void IOLockUnlock(Lock *l) { assert(l->held); l->held=false; }
struct IOAccelPhxNativeClient;
struct PhxBringup {
    Lock gpuMutex; Lock *gpuLock=&gpuMutex;
    IOAccelPhxNativeClient *retiringClients=nullptr;
    uint64_t retired=0;
    unsigned contexts=0, sessions=0;
    uint64_t gpuRetiredLocked() { assert(gpuLock->held); return retired; }
    bool vmidFree(uint32_t, uint64_t seq) {
        assert(!gpuLock->held);
        if (seq > retired) return false;
        contexts++; return true;
    }
    void releaseSession() { sessions++; }
    void deferClient(IOAccelPhxNativeClient *);
    void reapClients();
};
struct IOAccelPhxNativeClient {
    PhxBringup *owner;
    Lock mutex; Lock *lock=&mutex;
    IOAccelPhxNativeClient *retiringNext=nullptr;
    bool closing=false, sessionClaimed=true;
    uint32_t vmid=1;
    uint64_t lastSeq=7;
    unsigned references=1, frees=0, terminations=0;
    void retain() { references++; }
    void release() { assert(references); references--; }
    void freeAll() { assert(!vmid); frees++; }
    void terminate() { terminations++; }
    bool releaseResources();
    IOReturn clientClose();
};
'''
        for signature in ('bool IOAccelPhxNativeClient::releaseResources()',
                          'void PhxBringup::deferClient(',
                          'void PhxBringup::reapClients()',
                          'IOReturn IOAccelPhxNativeClient::clientClose()'):
            code += method(source, signature)
        code += r'''
int main() {
    PhxBringup owner;
    IOAccelPhxNativeClient a, b; a.owner=b.owner=&owner;
    b.lastSeq=9;
    assert(a.clientClose()==0 && a.closing && a.references==2);
    assert(a.vmid==1 && !a.frees && !owner.contexts && !owner.sessions);
    a.clientClose();
    assert(a.references==2); // duplicate close must not enqueue twice
    b.clientClose();
    owner.reapClients();
    assert(!a.frees && !b.frees);
    owner.retired=7;
    owner.reapClients();
    assert(a.references==1 && a.frees==1 && !a.vmid);
    assert(b.references==2 && !b.frees && b.vmid==1);
    assert(owner.contexts==1 && owner.sessions==1);
    owner.retired=9;
    owner.reapClients();
    assert(!owner.retiringClients && b.references==1 && b.frees==1);
    assert(owner.contexts==2 && owner.sessions==2);
    owner.reapClients();
    assert(a.frees==1 && b.frees==1);
    IOAccelPhxNativeClient c; c.owner=&owner; c.lastSeq=9;
    c.clientClose();
    assert(c.references==1 && c.frees==1 && !owner.retiringClients);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp)
            (path / 'test.cpp').write_text(code)
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
            subprocess.run([str(path / 'test')], check=True)

    def test_vmid_release_requires_actual_retirement(self):
        source = (ROOT / 'src/phxbringup/PhxBringup.cpp').read_text()
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
using std::size_t;
void bzero(void *p, size_t n) { std::memset(p, 0, n); }
struct Lock { bool held=false; };
void IOLockLock(Lock *l) { assert(!l->held); l->held=true; }
void IOLockUnlock(Lock *l) { assert(l->held); l->held=false; }
unsigned flushed;
void flushLine(void *) { flushed++; }
constexpr uint32_t kPtChunks=1, kPtChunkPages=1, kFirstUserVmid=8;
struct Buffer { uint8_t bytes[4096]; void *getBytesNoCopy() { return bytes; } };
struct PhxBringup {
    struct VmCtx { Buffer *chunk[1]; uint32_t used=1, hw=8; bool busy=true; } vm[1];
    struct Hw { uint32_t ctx=1; } hwv[1];
    Lock mutex; Lock *gpuLock=&mutex;
    uint64_t retired=0;
    bool stopped=false;
    bool isStopped() const { return stopped; }
    bool vmHealthy() const { return true; }
    unsigned tlb=0;
    uint64_t gpuRetiredLocked() const { assert(gpuLock->held); return retired; }
    VmCtx *vmCtx(uint32_t handle) { return handle==1 && vm[0].busy ? vm : nullptr; }
    bool vmFlushTlb(uint32_t) { assert(gpuLock->held); tlb++; return true; }
    void trimTables(VmCtx&,bool){assert(tlb==1);}
    bool vmidFree(uint32_t, uint64_t);
};
'''
        code += method(source, 'bool PhxBringup::vmidFree(')
        code += r'''
int main() {
    Buffer buffer; std::memset(buffer.bytes, 0xab, sizeof(buffer.bytes));
    PhxBringup owner; owner.vm[0].chunk[0]=&buffer;
    assert(!owner.vmidFree(1, 7));
    assert(owner.vm[0].busy && owner.vm[0].hw==8 && owner.hwv[0].ctx==1);
    assert(buffer.bytes[0]==0xab && !owner.tlb && !flushed);
    owner.retired=7;
    owner.stopped=true;
    assert(!owner.vmidFree(1, 7) && owner.vm[0].busy);
    owner.stopped=false;
    assert(owner.vmidFree(1, 7));
    assert(!owner.vm[0].busy && !owner.vm[0].hw && !owner.hwv[0].ctx);
    assert(!buffer.bytes[0] && !buffer.bytes[4095] && owner.tlb==1 && flushed==64);
    assert(owner.vmidFree(1, 7) && owner.tlb==1);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp)
            (path / 'test.cpp').write_text(code)
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
            subprocess.run([str(path / 'test')], check=True)

    def test_adopt_preserves_unfinished_queue_history(self):
        source = (ROOT / 'src/phxbringup/PhxBringup.cpp').read_text()
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include "phxbringup/PhxGpuQueue.h"
#include "phxbringup/PhxRange.h"
using IOReturn=int;
constexpr int kIOReturnNotReady=1, kIOReturnBadArgument=2, kIOReturnBusy=3, kIOReturnSuccess=0;
void bzero(void *p, size_t n) { std::memset(p,0,n); }
template<class... T> void IOLog(const char *, T...) {}
struct Lock { bool held=false; };
void IOLockLock(Lock *l) { assert(!l->held); l->held=true; }
void IOLockUnlock(Lock *l) { assert(l->held); l->held=false; }
uint64_t mach_absolute_time() { return 100; }
struct Memory {
    alignas(8) uint8_t bytes[4096]{};
    uintptr_t getVirtualAddress() { return reinterpret_cast<uintptr_t>(bytes); }
    uint64_t getLength() { return sizeof(bytes); }
};
#include "phxbringup/PhxVramRegistry.h"
struct PhxBringup {
    using GpuQueue=PhxGpuQueue;
    PhxVramRegistry vramPlan{};
    bool allowPublish=true;
    bool publishVram(const PhxVramRegistry &) { assert(gpuLock->held); return allowPublish; }
    Memory memory, doorbell;
    Memory *fbAper=&memory, *doorbellMap=&doorbell, *mmio=&memory;
    uint64_t fbMcBase=1, fbAperLen=4096, gSeq=7;
    bool hangCall=true;
    bool vmHealthy() const { return true; }
    Lock mutex; Lock *gpuLock=&mutex;
    GpuQueue gq[2]{};
    void hdpFlush() {}
    uint64_t queueFence(const GpuQueue &q) {
        uint64_t done; std::memcpy(&done, memory.bytes+q.fenceOff,8); return done;
    }
    IOReturn adoptQueue(const uint64_t in[6]);
};
'''
        code += method(source, 'IOReturn PhxBringup::adoptQueue(')
        code += r'''
int main() {
    PhxBringup owner;
    auto &q=owner.gq[0]; q.ready=true; q.tail=1; q.fseq[0]=7; q.fenceOff=1536;
    uint64_t in[6]={0,256,1024,0,0,1536};
    assert(owner.adoptQueue(in)==kIOReturnBusy);
    assert(q.tail==1 && q.fseq[0]==7 && q.ready && !owner.gpuLock->held);
    uint64_t done=7; std::memcpy(owner.memory.bytes+1536,&done,8);
    assert(owner.adoptQueue(in)==0 && q.ready && !q.tail && q.ringDw==256);
    assert(owner.vramPlan.count==3 && !owner.gpuLock->held);
    assert(owner.adoptQueue(in)==0 && owner.vramPlan.count==3);
    in[5]=1537;
    assert(owner.adoptQueue(in)==kIOReturnBusy && !owner.gq[1].ready);
    in[5]=1024;
    assert(owner.adoptQueue(in)==kIOReturnBusy && q.fenceOff==1536);
    owner.allowPublish=false;
    in[5]=2048;
    assert(owner.adoptQueue(in)==kIOReturnBusy && q.fenceOff==1536 && owner.vramPlan.count==3);
    in[5]=1536;
    in[0]=~0ull-255;
    assert(owner.adoptQueue(in)==kIOReturnBadArgument && q.ringDw==256);
    in[0]=0;
    in[2]=~0ull-7;
    assert(owner.adoptQueue(in)==kIOReturnBadArgument);
    in[2]=1024;
    owner.hangCall=false;
    assert(owner.adoptQueue(in)==kIOReturnNotReady && q.ringDw==256);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp)
            (path / 'test.cpp').write_text(code)
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-I' + str(ROOT / 'src'),
                            str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
            subprocess.run([str(path / 'test')], check=True)


if __name__ == '__main__':
    unittest.main()
