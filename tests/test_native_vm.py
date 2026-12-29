"""Exercise real GPUVM mapping and ioctl validation, including rollback failures."""
import pathlib
import subprocess
import tempfile
import unittest
from test_native_bo_lifetime import method

ROOT = pathlib.Path(__file__).resolve().parents[1]


class NativeVmTest(unittest.TestCase):
    def test_mapping_boundaries_and_partial_failure(self):
        source = (ROOT / 'src/phxbringup/PhxBringup.cpp').read_text()
        code = r'''
#include <cassert>
#include <cstdint>
using SInt64=long long;
#include "phxbringup/PhxRange.h"
#include "phxbringup/PhxNativeABI.h"
using IOReturn=int; using IOByteCount=uint64_t; using addr64_t=uint64_t;
constexpr int kIOReturnSuccess=0, kIOReturnBadArgument=1, kIOReturnNotReady=2;
constexpr int kIOReturnVMError=3, kIOReturnNoMemory=4, kIOReturnNotFound=5;
constexpr int kIOReturnUnsupported=6, kIOReturnNoResources=7, kIOReturnBusy=8, kIOReturnTimeout=9;
constexpr int kIOMemoryMapperNone=0, kMaxMaps=2, kMaxDeferredBos=2;
constexpr uint64_t kPtAddrMask=0x0000fffffffff000ull, kPteSysFlags=0x77;
constexpr uint64_t kVaMask=(1ull<<48)-1;
enum { TR_BO_MAP=2, TR_BO_UNMAP=3, TR_DEFERRED=4 };
SInt64 gUnmapHeld=0, gVmMapFailed=0, gVmFlushFailed=0, gMapSlotsFull=0, gMapSlotsUsed=0, gMapHwm=0;
SInt64 gDeferredFull=0, gDeferredSlotsUsed=0, gDeferredHwm=0, gDeferredBytes=0;
uint64_t mach_absolute_time() { return 100; }
SInt64 OSAddAtomic64(SInt64 delta, volatile SInt64 *value) { return __sync_add_and_fetch(value, delta); }
int proc_selfpid() { return 1; }
template<class... T> void IOLog(const char *, T...) {}
template<class... T> void phxTrace(T...) {}
template<class... T> void phxDefTrace(T...) {}
struct Lock { bool held=false; };
void IOLockLock(Lock *l) { assert(!l->held); l->held=true; }
void IOLockUnlock(Lock *l) { assert(l->held); l->held=false; }
void flushLine(void *) {}
struct IOMemoryDescriptor {
    int failPage=-1, shortPage=-1;
    unsigned reads=0;
    uint64_t base=0x100000;
    uint64_t getLength() { return 8192; }
    addr64_t getPhysicalSegment(uint64_t off, IOByteCount *len, int) {
        reads++; *len=(off/4096==static_cast<uint64_t>(shortPage)) ? 2048 : 4096;
        return off/4096==static_cast<uint64_t>(failPage) ? 0 : base+off;
    }
};
struct PhxBringup {
    struct VmCtx { bool busy=true; unsigned hw=8; } vm[1];
    uint64_t ptes[20]{};
    int failPte=-1;
    unsigned tlbs=0;
    Lock mutex; Lock *gpuLock=&mutex;
    VmCtx *vmCtx(uint32_t h) { return h==1 && vm[0].busy ? vm : nullptr; }
    uint64_t *vmPte(VmCtx &, uint64_t va, bool allocate, IOReturn * = nullptr) {
        assert(gpuLock->held);
        unsigned index=(va-0x10000)/4096; assert(index<20);
        return allocate && index==static_cast<unsigned>(failPte) ? nullptr : ptes+index;
    }
    bool flushOk=true, healthy=true, tlbFlushed=false;
    bool vmHealthy() const { return healthy; }
    uint64_t gpuRetired() { return 0; }
    bool vmFlushTlb(unsigned) { assert(gpuLock->held); tlbs++; return flushOk; }
    bool ready=true, debug=false;
    bool gpuReady() { return ready; }
    bool debugEnabled() { return debug; }
    bool finishUnmap(VmCtx &c,uint64_t,uint64_t){return !c.hw || vmFlushTlb(c.hw);}
    IOReturn vmUnmapNative(uint32_t, uint64_t, uint64_t);
    IOReturn vmMapNative(uint32_t, uint64_t, IOMemoryDescriptor *, uint64_t, uint64_t);
    // The ABI-2 facade talks to PhxHardwareOps; this harness exercises the native implementations directly.
    IOReturn vmUnmap(uint32_t vmid, uint64_t va, uint64_t size) { return vmUnmapNative(vmid, va, size); }
    IOReturn vmMap(uint32_t vmid, uint64_t va, IOMemoryDescriptor *md, uint64_t off, uint64_t size) {
        return vmMapNative(vmid, va, md, off, size);
    }
};
struct IOExternalMethodArguments { void *structureInput; };
bool shape(IOExternalMethodArguments *, unsigned, unsigned, unsigned, unsigned) { return true; }
struct IOAccelPhxNativeClient {
    struct Bo { uint64_t size=8192; IOMemoryDescriptor *md; uint32_t gen=1, domain=2, bits=0; } bo;
    struct DeferredBo { bool used=false; uint64_t va=0,size=0,seq=0,ts=0; uint32_t vmid=0; } deferred[kMaxDeferredBos]{};
    uint32_t pendingUnmaps=0;
    bool retireMappings(uint64_t);
    struct Map {
        bool used; uint32_t handle; uint64_t va,size,off; uint32_t flags;
    uint64_t retireSeq=0; } maps[2]{};
    PhxBringup *owner;
    unsigned vmid=1;
    uint32_t cid=1;
    uint64_t lastSeq=0;
    Bo *findBo(unsigned h) { return h==1 ? &bo : nullptr; }
    bool ensureVmid() { return true; }
    bool waitIdle() { return true; }
    IOReturn doGemVa(IOExternalMethodArguments *);
};
'''
        code += method(source, 'bool IOAccelPhxNativeClient::retireMappings(')
        code += method(source, 'static bool vaCanonical(')
        code += method(source, 'IOReturn PhxBringup::vmMapNative(')
        code += method(source, 'IOReturn PhxBringup::vmUnmapNative(')
        code += method(source, 'IOReturn IOAccelPhxNativeClient::doGemVa(')
        code += r'''
int main() {
    assert(phxRangeFits(0,8192,8192) && phxRangeFits(8192,0,8192));
    assert(!phxRangeFits(~0ull-4095,8192,8192));
    assert(!phxRangeFits(8192,~0ull-4095,8192));
    PhxBringup owner;
    IOMemoryDescriptor md;
    md.failPage=1;
    assert(owner.vmMap(1,0x10000,&md,0,8192)==kIOReturnVMError);
    assert(!owner.ptes[0] && !owner.ptes[1] && owner.tlbs==1);
    md.failPage=-1; owner.failPte=1;
    assert(owner.vmMap(1,0x10000,&md,0,8192)==kIOReturnNoMemory);
    assert(!owner.ptes[0] && !owner.ptes[1] && owner.tlbs==2);
    owner.failPte=-1; md.shortPage=1;
    assert(owner.vmMap(1,0x10000,&md,0,8192)==kIOReturnVMError);
    assert(!owner.ptes[0] && !owner.ptes[1]);
    md.shortPage=-1;
    md.base=1ull<<48;
    assert(owner.vmMap(1,0x10000,&md,0,4096)==kIOReturnVMError && !owner.ptes[0]);
    md.base=0x100000;
    owner.ptes[1]=0x900077;
    assert(owner.vmMap(1,0x10000,&md,0,8192)==kIOReturnBusy);
    assert(!owner.ptes[0] && owner.ptes[1]==0x900077);
    owner.ptes[1]=0;
    unsigned reads=md.reads;
    assert(owner.vmMap(1,0x10000,&md,~0ull-4095,8192)==kIOReturnBadArgument);
    assert(owner.vmMap(1,0x10000,&md,0,0)==kIOReturnBadArgument);
    assert(owner.vmMap(1,0x10001,&md,0,4096)==kIOReturnBadArgument);
    assert(owner.vmUnmap(1,0x10000,0)==kIOReturnBadArgument);
    assert(owner.vmUnmap(1,0x10001,4096)==kIOReturnBadArgument);
    assert(owner.vmUnmap(1,0xFFFFFFFFF000ull,8192)==kIOReturnBadArgument);
    assert(md.reads==reads);
    IOAccelPhxNativeClient client; client.owner=&owner; client.bo.md=&md;
    phxn_gem_va input{}; input.handle=1; input.operation=PHX_AMDGPU_VA_OP_MAP;
    input.va_address=0x10000; input.offset_in_bo=8192; input.map_size=~0ull-4095;
    IOExternalMethodArguments args{&input};
    assert(client.doGemVa(&args)==kIOReturnBadArgument && !client.maps[0].used);
    input.offset_in_bo=~0ull-4095; input.map_size=8192;
    assert(client.doGemVa(&args)==kIOReturnBadArgument && !client.maps[0].used);
    input.offset_in_bo=0; input.map_size=8192;
    owner.ready=false; client.vmid=0;
    assert(client.doGemVa(&args)==kIOReturnNotReady && !client.maps[0].used);
    owner.debug=true;
    assert(client.doGemVa(&args)==0 && !owner.ptes[0]);
    owner.ready=true;
    assert(client.doGemVa(&args)==kIOReturnNotReady);
    input.operation=PHX_AMDGPU_VA_OP_UNMAP;
    assert(client.doGemVa(&args)==0 && !client.maps[0].used);
    input.operation=PHX_AMDGPU_VA_OP_MAP;
    client.vmid=1;
    md.failPage=1;
    assert(client.doGemVa(&args)==kIOReturnVMError && !client.maps[0].used);
    assert(!owner.ptes[0] && !owner.ptes[1]);
    md.failPage=-1;
    assert(client.doGemVa(&args)==0 && client.maps[0].used);
    assert(owner.ptes[0] && owner.ptes[1] && !owner.gpuLock->held);
    input.operation=PHX_AMDGPU_VA_OP_UNMAP;
    client.lastSeq=7;
    assert(client.doGemVa(&args)==0 && client.pendingUnmaps==1);
    input.operation=PHX_AMDGPU_VA_OP_MAP;
    assert(client.doGemVa(&args)==kIOReturnBusy && owner.ptes[0]);
    /* a fresh VA is not held up by an unrelated deferred unmap (the Safari/black-tiles regression) */
    input.va_address=0x20000;
    assert(client.doGemVa(&args)==0 && client.maps[0].used && client.maps[1].used && client.pendingUnmaps==1);
    assert(owner.ptes[16] && owner.ptes[17]);
    input.operation=PHX_AMDGPU_VA_OP_UNMAP;
    assert(client.doGemVa(&args)==0 && client.pendingUnmaps==2);
    input.operation=PHX_AMDGPU_VA_OP_MAP;
    input.va_address=0x10000;
    assert(client.retireMappings(6) && owner.ptes[1]);
    owner.flushOk=false;
    assert(!client.retireMappings(7) && client.maps[0].used);
    owner.flushOk=true;
    assert(client.retireMappings(7) && !client.pendingUnmaps && !owner.ptes[0] && !owner.ptes[1] && !owner.ptes[16] && !owner.ptes[17]);
    client.lastSeq=0;
    assert(client.doGemVa(&args)==0);
    input.operation=PHX_AMDGPU_VA_OP_UNMAP;
    owner.flushOk=false;
    assert(client.doGemVa(&args)==kIOReturnTimeout && client.maps[0].used);
    owner.flushOk=true;
    assert(client.doGemVa(&args)==0 && !client.maps[0].used);
    input.operation=PHX_AMDGPU_VA_OP_MAP;
    owner.flushOk=false;
    assert(client.doGemVa(&args)==kIOReturnTimeout && client.maps[0].used);
    owner.healthy=false;
    reads=md.reads;
    assert(owner.vmMap(1,0x10000,&md,0,8192)==kIOReturnNotReady && md.reads==reads);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp)
            (path / 'test.cpp').write_text(code)
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-I' + str(ROOT / 'src'),
                            str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
            subprocess.run([str(path / 'test')], check=True)

    def test_tlb_ack_timeout_and_unavailable_mmio(self):
        source = (ROOT / 'src/phxbringup/PhxBringup.cpp').read_text()
        code = r'''
#include <cassert>
#include <cstdint>
constexpr uint32_t kRegInvEng17Req=1, kRegInvEng17Ack=2;
unsigned delays=0;
void IODelay(unsigned) { delays++; }
template<class... T> void IOLog(const char *,T...) {}
struct PhxBringup {
    bool vmFaulted=false, tlbFlushed=false;
    unsigned reads=0, successAfter=0;
    uint32_t reply=1u<<8, request=0;
    void wreg(uint32_t reg, uint32_t value) { assert(reg==1); request=value; }
    uint32_t rreg(uint32_t reg) { assert(reg==2); return reads++ >= successAfter ? reply : 0; }
    bool vmFlushTlb(uint32_t);
};
'''
        code += method(source, 'bool PhxBringup::vmFlushTlb(')
        code += r'''
int main() {
    PhxBringup owner;
    assert(owner.vmFlushTlb(8) && !owner.vmFaulted && owner.tlbFlushed && !delays);
    assert(owner.request==(0x00F80000u|(1u<<8)|1u));
    owner.reads=0; owner.successAfter=3;
    assert(owner.vmFlushTlb(8) && !owner.vmFaulted && delays==3);
    owner.reads=0; owner.successAfter=1001; delays=0;
    assert(!owner.vmFlushTlb(8) && owner.vmFaulted && delays==1000);
    owner.vmFaulted=false; owner.successAfter=0; owner.reply=~0u; delays=0;
    assert(!owner.vmFlushTlb(8) && owner.vmFaulted && delays==1000);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp)
            (path / 'test.cpp').write_text(code)
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
            subprocess.run([str(path / 'test')], check=True)


if __name__ == '__main__':
    unittest.main()
