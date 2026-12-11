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
#include "phxbringup/PhxRange.h"
#include "phxbringup/PhxNativeABI.h"
using IOReturn=int; using IOByteCount=uint64_t; using addr64_t=uint64_t;
constexpr int kIOReturnSuccess=0, kIOReturnBadArgument=1, kIOReturnNotReady=2;
constexpr int kIOReturnVMError=3, kIOReturnNoMemory=4, kIOReturnNotFound=5;
constexpr int kIOReturnUnsupported=6, kIOReturnNoResources=7, kIOReturnBusy=8, kIOReturnTimeout=9;
constexpr int kIOMemoryMapperNone=0, kMaxMaps=1;
constexpr uint64_t kPtAddrMask=0x0000fffffffff000ull, kPteSysFlags=0x77;
constexpr uint64_t kVaMask=(1ull<<48)-1;
struct Lock { bool held=false; };
void IOLockLock(Lock *l) { assert(!l->held); l->held=true; }
void IOLockUnlock(Lock *l) { assert(l->held); l->held=false; }
void flushLine(void *) {}
struct IOMemoryDescriptor {
    int failPage=-1, shortPage=-1;
    unsigned reads=0;
    uint64_t getLength() { return 8192; }
    addr64_t getPhysicalSegment(uint64_t off, IOByteCount *len, int) {
        reads++; *len=(off/4096==static_cast<uint64_t>(shortPage)) ? 2048 : 4096;
        return off/4096==static_cast<uint64_t>(failPage) ? 0 : 0x100000+off;
    }
};
struct PhxBringup {
    struct VmCtx { bool busy=true; unsigned hw=8; } vm[1];
    uint64_t ptes[2]{};
    int failPte=-1;
    unsigned tlbs=0;
    Lock mutex; Lock *gpuLock=&mutex;
    VmCtx *vmCtx(uint32_t h) { return h==1 && vm[0].busy ? vm : nullptr; }
    uint64_t *vmPte(VmCtx &, uint64_t va, bool allocate) {
        assert(gpuLock->held);
        unsigned index=(va-0x10000)/4096; assert(index<2);
        return allocate && index==static_cast<unsigned>(failPte) ? nullptr : ptes+index;
    }
    bool flushOk=true, healthy=true;
    bool vmHealthy() const { return healthy; }
    bool vmFlushTlb(unsigned) { assert(gpuLock->held); tlbs++; return flushOk; }
    bool gpuReady() { return true; }
    IOReturn vmUnmap(uint32_t, uint64_t, uint64_t);
    IOReturn vmMap(uint32_t, uint64_t, IOMemoryDescriptor *, uint64_t, uint64_t);
};
struct IOExternalMethodArguments { void *structureInput; };
bool shape(IOExternalMethodArguments *, unsigned, unsigned, unsigned, unsigned) { return true; }
struct IOAccelPhxNativeClient {
    struct Bo { uint64_t size=8192; IOMemoryDescriptor *md; } bo;
    struct Map {
        bool used; uint32_t handle; uint64_t va,size,off; uint32_t flags;
    } maps[1]{};
    PhxBringup *owner;
    unsigned vmid=1;
    Bo *findBo(unsigned h) { return h==1 ? &bo : nullptr; }
    bool ensureVmid() { return true; }
    bool waitIdle() { return true; }
    IOReturn doGemVa(IOExternalMethodArguments *);
};
'''
        code += method(source, 'static bool vaCanonical(')
        code += method(source, 'IOReturn PhxBringup::vmMap(')
        code += method(source, 'IOReturn PhxBringup::vmUnmap(')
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
    unsigned reads=md.reads;
    assert(owner.vmMap(1,0x10000,&md,~0ull-4095,8192)==kIOReturnBadArgument);
    assert(owner.vmMap(1,0x10000,&md,0,0)==kIOReturnBadArgument);
    assert(owner.vmMap(1,0x10001,&md,0,4096)==kIOReturnBadArgument);
    assert(md.reads==reads);
    IOAccelPhxNativeClient client; client.owner=&owner; client.bo.md=&md;
    phxn_gem_va input{}; input.handle=1; input.operation=PHX_AMDGPU_VA_OP_MAP;
    input.va_address=0x10000; input.offset_in_bo=8192; input.map_size=~0ull-4095;
    IOExternalMethodArguments args{&input};
    assert(client.doGemVa(&args)==kIOReturnBadArgument && !client.maps[0].used);
    input.offset_in_bo=~0ull-4095; input.map_size=8192;
    assert(client.doGemVa(&args)==kIOReturnBadArgument && !client.maps[0].used);
    input.offset_in_bo=0; input.map_size=8192;
    md.failPage=1;
    assert(client.doGemVa(&args)==kIOReturnVMError && !client.maps[0].used);
    assert(!owner.ptes[0] && !owner.ptes[1]);
    md.failPage=-1;
    assert(client.doGemVa(&args)==0 && client.maps[0].used);
    assert(owner.ptes[0] && owner.ptes[1] && !owner.gpuLock->held);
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
    bool vmFaulted=false, ptVram=false;
    unsigned reads=0, successAfter=0, hdp=0;
    void hdpFlush() { hdp++; }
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
    assert(owner.vmFlushTlb(8) && !owner.vmFaulted && !delays);
    assert(owner.request==(0x00F80000u|(1u<<8)|1u));
    owner.reads=0; owner.successAfter=3;
    assert(owner.vmFlushTlb(8) && !owner.vmFaulted && delays==3);
    owner.reads=0; owner.successAfter=1001; delays=0;
    assert(!owner.vmFlushTlb(8) && owner.vmFaulted && delays==1000);
    owner.vmFaulted=false; owner.successAfter=0; owner.reply=~0u; delays=0;
    assert(!owner.vmFlushTlb(8) && owner.vmFaulted && delays==1000);
    assert(!owner.hdp);
    owner.vmFaulted=false; owner.reply=1u<<8; owner.reads=0; owner.ptVram=true;
    assert(owner.vmFlushTlb(8) && owner.hdp==1);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp)
            (path / 'test.cpp').write_text(code)
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
            subprocess.run([str(path / 'test')], check=True)

    def test_carveout_page_tables(self):
        source = (ROOT / 'src/phxbringup/PhxBringup.cpp').read_text()
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
using std::size_t;
void bzero(void *p, size_t n) { std::memset(p, 0, n); }
void flushLine(const volatile void *) {}
constexpr uint64_t kPtAddrMask=0x0000fffffffff000ull;
constexpr int kernel_task=0, kIODirectionInOut=0, kIOMemoryPhysicallyContiguous=0;
struct IOBufferMemoryDescriptor {
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(int, int, uint32_t, uint64_t) { return nullptr; }
    void *getBytesNoCopy() { return nullptr; }
    uint64_t getPhysicalAddress() { return 0; }
};
constexpr uint32_t kPool=32;
alignas(4096) static uint8_t pool[kPool * 4096];
struct PhxBringup {
    static constexpr uint32_t kPtChunkBytes = 64u << 10, kPtChunkPages = kPtChunkBytes / 4096, kPtChunks = 64;
    struct VmCtx {
        IOBufferMemoryDescriptor *chunk[kPtChunks]{};
        uint64_t chunkPhys[kPtChunks]{};
        uint64_t phys=0;
        uint32_t pages=kPtChunks * kPtChunkPages, used=0;
        uint16_t vpg[kPtChunks * kPtChunkPages]{};
    };
    static constexpr uint64_t kPtvBase = 0xC000000ull;
    static constexpr uint32_t kPtvPages = kPool;
    bool ptVram=true;
    uint32_t ptvBits[kPtvPages / 32]{};
    struct Aper { uintptr_t getVirtualAddress() const { return reinterpret_cast<uintptr_t>(pool) - kPtvBase; } } aper, *fbAper=&aper;
    uint64_t fbPhys=0x17E0000000ull;
    int ptvAlloc();
    uint64_t *ptTable(const VmCtx &c, uint64_t phys) const;
    uint64_t ptTablePhys(VmCtx &c, uint32_t i);
    uint64_t *vmPte(VmCtx &c, uint64_t va, bool alloc);
};
'''
        code += method(source, 'int PhxBringup::ptvAlloc(')
        code += method(source, 'uint64_t *PhxBringup::ptTable(')
        code += method(source, 'uint64_t PhxBringup::ptTablePhys(')
        code += method(source, 'uint64_t *PhxBringup::vmPte(')
        code += r'''
int main() {
    std::memset(pool, 0xee, sizeof(pool));   // fresh tables must come back zeroed
    PhxBringup o; PhxBringup::VmCtx c;
    const uint64_t lo = o.fbPhys + o.kPtvBase, hi = lo + uint64_t(o.kPtvPages) * 4096;
    c.phys = o.ptTablePhys(c, 0); c.used = 1;
    assert(c.phys == lo);
    const uint64_t va = 0x800100002000ull;   // upper half, as RADV maps
    uint64_t *pte = o.vmPte(c, va, true);
    assert(pte && !*pte && c.used == 4);
    *pte = 0x123456000ull | 0x77;
    uint64_t tbl = c.phys;
    for (int shift = 39; shift >= 21; shift -= 9) {   // every PDE: a pool page, VALID only
        const uint64_t e = o.ptTable(c, tbl)[(va >> shift) & 511];
        assert((e & 0xfff) == 1);
        tbl = e & kPtAddrMask;
        assert(tbl >= lo && tbl < hi);
    }
    assert(o.ptTable(c, tbl) + ((va >> 12) & 511) == pte && o.vmPte(c, va, false) == pte);
    assert(!o.ptTable(c, o.fbPhys) && !o.ptTable(c, hi) && !o.ptTable(c, lo - 4096) && !o.ptTable(c, 0x1000));
    PhxBringup::VmCtx d; d.phys = o.ptTablePhys(d, 0); d.used = 1;   // a second context gets its own pages
    assert(d.phys >= lo && d.phys < hi && d.phys != c.phys);
    unsigned walks = 0;
    for (uint64_t v = 1; v < 64 && o.vmPte(d, v << 39, true); v++)
        walks++;
    assert(walks == (o.kPtvPages - 5) / 3);   // the pool runs out cleanly: 4 + 1 pages taken before
    assert(!o.vmPte(d, 63ull << 39, true) && o.vmPte(c, va, false) == pte && *pte == (0x123456000ull | 0x77));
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
