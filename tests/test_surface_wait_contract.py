import tempfile, subprocess
from test_native_bo_lifetime import method
import pathlib
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[1]


class SurfaceWaitContractTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = (ROOT / "src/phxaccel/accel/nvrm-accel.cpp").read_text()
        cls.framebuffer = (ROOT / "src/phxaccel/accel/phxfb.cpp").read_text()
        cls.events = (ROOT / "src/nmplugin/NVMTLEventSync.m").read_text()

    def test_heartbeat_renewal_beats_stale_timeout(self):
        code = '#include <stdint.h>\n#include <cassert>\nstatic uint64_t gGpuDeadlineNs;\n'
        code += method(self.framebuffer, 'static bool phxRenewGpu(')
        code += method(self.framebuffer, 'static bool phxExpireGpu(')
        code += r'''
int main(){
    gGpuDeadlineNs=100;
    uint64_t stale=gGpuDeadlineNs;
    assert(phxRenewGpu(101));
    assert(!phxExpireGpu(stale,102));
    assert(!phxExpireGpu(gGpuDeadlineNs,100));
    assert(!phxExpireGpu(gGpuDeadlineNs,1000000101));
    assert(phxExpireGpu(gGpuDeadlineNs,1000000102));
    assert(!phxExpireGpu(1000000101,1000000103));
    assert(!phxRenewGpu(1000000104));
}
'''
        with tempfile.TemporaryDirectory() as d:
            exe = pathlib.Path(d) / 'heartbeat'
            subprocess.run(['clang++','-std=c++17','-x','c++','-','-o',exe],input=code,text=True,check=True)
            subprocess.run([exe],check=True)

    def test_vbl_phase_slew(self):
        code = '#include <stdint.h>\n#include <cassert>\n' + method(
            self.framebuffer, 'static uint64_t phaseDeadline(') + r'''
int main() {
    constexpr uint64_t p=8333333, base=100*p;
    for (uint64_t t=0;t<p;t+=1009) {
        uint64_t due=base+2*p+t;
        auto next=phaseDeadline(due,base,7000000,p);
        assert(next>=due-p/50 && next<=due+p/50);
        assert(next==phaseDeadline(due,base+p,7000000,p));
        for(int i=0;i<120;i++) next=phaseDeadline(next,base,7000000,p);
        assert(next%p>=6999993 && next%p<=7000007);
    }
    assert(phaseDeadline(base+p-800,base,0,p)==base+p-700);
    assert(phaseDeadline(base+p+800,base,0,p)==base+p+700);
}
'''
        with tempfile.TemporaryDirectory() as d:
            exe = pathlib.Path(d) / 'phase'
            subprocess.run(['clang++','-std=c++17','-x','c++','-','-o',exe],input=code,text=True,check=True)
            subprocess.run([exe],check=True)

    def test_pipe_intent_precedes_cpu_read(self):
        txn = method(self.source, 'IOReturn NVDisplayPipe::performTransaction(')
        self.assertLess(txn.index('phxPublishGpuSurface('), txn.index('nvSurfWaitReady('))
        self.assertIn('(surfPixelFormat == 0x42475241u || surfL10r) &&', txn)
        code = r'''
#include <cassert>
#include <cstdint>
static constexpr uint32_t kHubpSurfFormatMask = 0x1fu;
''' + method(self.framebuffer, 'static uint32_t phxHubpFormatForPixelFormat(') + r'''
struct IOService {};
struct PhxAMDFB : IOService {
    uint64_t fWidth=2880, fHeight=1800, fRowBytes=11520;
    volatile uint32_t fScanFormat=0x08u;
''' + method(self.framebuffer, 'bool matchesScanout(') + method(self.framebuffer, 'void setScanFormat(') + r'''
} panel, *gHubpFb=&panel;
int gPipePublished, published;
bool enabled;
bool phxGpuCopyWanted(){return enabled;}
void phxSetScanSurface(uint32_t id){published=id;}
void OSAddAtomic64(int v,int *p){*p+=v;}
''' + method(self.framebuffer, 'extern "C" bool phxPublishGpuSurface(') + r'''
int main(){
    IOService other;
    assert(!phxPublishGpuSurface(&panel,2,2880,1800,11520,0x42475241u));
    enabled=true;
    assert(!phxPublishGpuSurface(&other,2,2880,1800,11520,0x42475241u));
    assert(!phxPublishGpuSurface(&panel,0,2880,1800,11520,0x42475241u));
    assert(!phxPublishGpuSurface(&panel,2,2880,900,11520,0x42475241u));
    assert(!phxPublishGpuSurface(&panel,2,2880,1800,11524,0x42475241u));
    assert(!phxPublishGpuSurface(&panel,2,2880,1800,11520,0x12345678u));
    assert(!published && !gPipePublished);
    assert(phxPublishGpuSurface(&panel,3,2880,1800,11520,0x42475241u));
    assert(published==3 && gPipePublished==1 && panel.fScanFormat==0x08u);
    assert(phxPublishGpuSurface(&panel,4,2880,1800,11520,0x6c313072u));
    assert(published==4 && gPipePublished==2 && panel.fScanFormat==0x0au);
    assert(phxPublishGpuSurface(&panel,5,2880,1800,11520,0x42475241u));
    assert(panel.fScanFormat==0x08u);
}
'''
        with tempfile.TemporaryDirectory() as d:
            exe = pathlib.Path(d) / 'pipe'
            subprocess.run(['clang++','-std=c++17','-x','c++','-','-o',exe],input=code,text=True,check=True)
            subprocess.run([exe],check=True)

    def test_hubp_format_follows_surface_pixel_format(self):
        code = r'''
#include <cassert>
#include <cstdint>
static constexpr uint32_t kHubpSurfFormatMask = 0x1fu;
''' + method(self.framebuffer, 'static uint32_t phxHubpFormatForPixelFormat(') + r'''
int main(){
    assert(phxHubpFormatForPixelFormat(0x42475241u)==0x08u);
    assert(phxHubpFormatForPixelFormat(0x6c313072u)==0x0au);
    assert(phxHubpFormatForPixelFormat(0x12345678u)==0u);
}
'''
        with tempfile.TemporaryDirectory() as d:
            exe = pathlib.Path(d) / 'fmt'
            subprocess.run(['clang++','-std=c++17','-x','c++','-','-o',exe],input=code,text=True,check=True)
            subprocess.run([exe],check=True)
        flip = method(self.framebuffer, 'bool carveFlip(')
        self.assertIn('r[b + 0x05e5] = (cfg & ~kHubpSurfFormatMask) | wantFmt;', flip)
        self.assertLess(flip.index('r[b + 0x05e5] ='), flip.index('r[b + 0x060b] = (uint32_t)(va >> 32);'))
        self.assertIn("phxSetScanPixelFormat(0x42475241u);", self.source)

    def test_packed_scanout(self):
        self.assertIn("phxSetScanSurface(l10r ? 0u : sid)", self.source)
        self.assertIn("if (!l10r && phxGpuCopyWanted())", self.source)
        # D4: the CPU copy is the only producer once the GPU handoff refused the frame, so it always flips.
        self.assertNotIn("if (l10r || !phxGpuCopyWanted()) phxCarveFlipIfPending()", self.source)
        self.assertIn("phxCarveFlipIfPending();   // double-buffered carve-out: show the finished frame", self.source)
        # Raw CP DMA copies l10r verbatim; HUBP follows the format published with the surface id.
        self.assertNotIn("IOSurfaceGetPixelFormat(pick->_surf) == 0x6c313072u", self.events)
        self.assertIn("s && (surfPixelFormat == 0x42475241u || surfL10r) &&", self.source)
        self.assertNotIn("sid == pprev", self.events)
        import platform
        if platform.machine() != "x86_64":
            self.skipTest("SSE scanout runs on x86_64")
        code = "#include <stdint.h>\n#include <cassert>\n" + method(self.source, "static void nvIopRowSSE(") + r"""
int main() {
    alignas(16) uint32_t src[1024], dst[1024], expected[1024];
    for (unsigned i=0; i<1024; ++i) {
        unsigned r=i, g=1023-i, b=(i*17)&1023;
        src[i]=((i&3)<<30)|(r<<20)|(g<<10)|b;
        expected[i]=0xff000000u|((r/4)<<16)|((g/4)<<8)|(b/4);
    }
    for (int packed=0; packed<2; ++packed) {
        nvIopRowSSE(src,dst,sizeof(src),packed);
        asm volatile("sfence" ::: "memory");
        for (int i=0; i<1024; ++i) assert(dst[i]==(packed?expected[i]:src[i]));
    }
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = pathlib.Path(tmp) / 'pixels'
            subprocess.run(['clang++','-std=c++17','-msse4.1','-x','c++','-','-o',str(exe)],
                           input=code,text=True,check=True)
            subprocess.run([str(exe)],check=True)

    def test_pageoff_keeps_unfinished_resource_wired(self):
        start = self.source.index("void NVResource::pageoff(")
        end = self.source.index("static bool nvAccelIopFlipNo", start)
        body = self.source[start:end]
        pending = body.index("if (!surfaceLease.acquire(")
        early_return = body.index("return;", pending)
        memory_descriptor = body.index("getMemoryDescriptor", pending)
        self.assertLess(early_return, memory_descriptor)
        self.assertIn("if (out) *out = false", body[pending:early_return])

    def test_sync_and_async_flips_observe_surface_readiness(self):
        sync = self.source.index("static bool nvAccelIopFlip(IOService *fb, unsigned head, IOSurface *s, void *pipe)\n{")
        sync_end = self.source.index("static int nvaccel_crc_sysctl", sync)
        self.assertIn("nvSurfFlipIfReady(s->getSurfaceID(), fb, sym, &f, &scanoutLease)", self.source[sync:sync_end])

        worker = self.source.index("static void nvAccelIopAsyncRun(void *p0, void *)\n{")
        worker_end = self.source.index("static bool nvAccelIopAsyncStart", worker)
        body = self.source[worker:worker_end]
        self.assertIn("nvSurfWaitReadyOffWorkloop(s->getSurfaceID())", body)
        self.assertIn("nvSurfFlipIfReady(s->getSurfaceID(), e->fb, sym, &e->f, &scanoutLease)", body)
        self.assertIn("if (ready)", body)
        self.assertIn("if (queued) { s = queued; goto again; }", body)

    def test_tracker_is_fail_closed_after_timeout_and_capacity_overflow(self):
        header = (ROOT / "src/phxcommon/PhxSurfaceTracker.h").read_text()
        self.assertIn("entry.timedOut = true", header)
        self.assertIn("return false;", header)
        self.assertIn("if (slot == 32) { overflow = true; return; }", header)
        self.assertIn("if (overflow) return false;", header)

    def test_flip_request_is_serialized_with_pending_marks(self):
        start = self.source.index("static IOReturn nvSurfFlipIfReady(")
        end = self.source.index("static bool nvSurfQuarantined", start)
        body = self.source[start:end]
        lock = body.index("IOLockLock(l)")
        ready = body.index("gSurfTracker.ready(")
        flip = body.index("fb->callPlatformFunction")
        unlock = body.index("IOLockUnlock(l)")
        self.assertLess(lock, ready)
        self.assertLess(ready, flip)
        self.assertLess(flip, unlock)

    def test_scanout_query_and_dma_lifetime(self):
        code = r'''
#include <cassert>
#include <cstddef>
#include "phxcommon/PhxSurfaceTracker.h"
using IOLock=int;
using IOReturn=int;
constexpr int kIOReturnSuccess=0,kIOReturnBusy=1,kIOReturnBadArgument=2,
    kIOReturnNoMemory=3,kIOReturnNotReady=4,kPhxUcBufferCount=2;
int lock=0;
IOLock *phxScanLock(){return &lock;}
void IOLockLock(int*){assert(!lock); ++lock;}
void IOLockUnlock(int*){assert(lock==1); --lock;}
PhxSurfaceTracker tracker;
int phxAccelSurfaceReadAcquire(uint32_t id){return tracker.acquireRead(id)?0:-1;}
void phxAccelSurfaceReadRelease(uint32_t id){tracker.releaseRead(id);}
uint32_t gScanSurface=1,gPrevScanSurface=2;
int gGpuCopy=1,gPipeDeferred=0;
void OSAddAtomic64(int v,int *p){*p+=v;}
bool gScanClaimed=true,gPrevEligible=false;
bool phxScanWriterPending(uint32_t id){return !tracker.ready(id,0,100);}
#define PFBLOG(...) ((void)0)
''' + method(self.framebuffer,'static uint32_t phxReadyScanLocked(') + method(self.framebuffer,'static void phxAdvanceScanLocked(') + method(self.framebuffer, 'extern "C" int phxUcScanSurfaces(') + r'''
struct FB {
    bool fCarveOn=true,fFlipArmed=false,fCarveDmaBusy[2]{};
    bool fCarveWanted=false, fAwake=false;
    bool setCarveOut(bool){ return true; }
    unsigned fCarveWrite=1;
    uint32_t fDmaSource[2]{};
''' + method(self.framebuffer, 'IOReturn setCarveDmaBusy(') + r'''
};
int main(){
    FB fb;
    uint64_t ids[2]{};
    for (unsigned frame=0; frame<10000; ++frame) {
        for(int i=0;i<3;i++) assert(!phxUcScanSurfaces(ids,2));
        assert(ids[0]==1 && ids[1]==2 && !tracker.readerCount(1) && !tracker.readerCount(2));
        unsigned id=ids[0];
        assert(fb.setCarveDmaBusy(1,1,ids[1])==kIOReturnBusy);
        gGpuCopy=0;
        assert(fb.setCarveDmaBusy(1,1,id)==kIOReturnBusy);
        gGpuCopy=1;
        gScanSurface=0;
        assert(fb.setCarveDmaBusy(1,1,id)==kIOReturnBusy);
        gScanSurface=id;
        assert(fb.setCarveDmaBusy(1,1,3)==kIOReturnBusy);
        assert(fb.setCarveDmaBusy(0,1,id)==kIOReturnBusy);
        assert(!fb.setCarveDmaBusy(1,1,id));
        assert(fb.setCarveDmaBusy(1,1,id)==kIOReturnBusy);
        assert(!fb.setCarveDmaBusy(0,0,0));
        assert(tracker.readerCount(id)==1 && !tracker.readerCount(3-id));
        assert(!fb.setCarveDmaBusy(1,0,0));
        assert(!tracker.readerCount(id) && !fb.fCarveDmaBusy[1] && !lock);
    }
    phxAdvanceScanLocked(3);
    phxAdvanceScanLocked(1);
    tracker.mark(1,true,1);
    tracker.mark(3,true,1);
    assert(phxReadyScanLocked()==1);
    tracker.mark(3,false,2);
    assert(phxReadyScanLocked()==3);
    assert(!fb.setCarveDmaBusy(1,1,3));
    assert(!fb.setCarveDmaBusy(1,0,0));
    assert(gPipeDeferred==1 && phxReadyScanLocked()==1);
    assert(fb.setCarveDmaBusy(1,1,3)==kIOReturnBusy);
    assert(fb.setCarveDmaBusy(1,1,1)==kIOReturnNotReady && !fb.fCarveDmaBusy[1]);
    fb.fFlipArmed=true;
    assert(fb.setCarveDmaBusy(1,1,1)==kIOReturnBusy && !tracker.readerCount(1));
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            exe = pathlib.Path(tmp) / 'scan'
            subprocess.run(['clang++','-std=c++17','-I',str(ROOT/'src'),'-x','c++','-','-o',str(exe)],
                           input=code,text=True,check=True)
            subprocess.run([str(exe)],check=True)

    def test_dma_claim_protocol(self):
        for backend in ('scanout', 'cpdma'):
            source = (ROOT / f'src/nmplugin/nvmtl_{backend}.c').read_text()
            self.assertIn('1, surfID };', source)
            self.assertEqual(source.count('0x104, own, 3,'), 1)
            self.assertIn('0x104, own, 2,', source)
        self.assertNotIn('phxScanLeaseReleaseAll', self.framebuffer)
        self.assertIn('acquire ? 3u : 2u', self.source)

    def test_scanout_cleanup_order(self):
        vk = (ROOT / 'src/nmplugin/nvmtl_scanout.c').read_text()
        close = method(vk, 'void nvmtl_scanout_close(void)')
        self.assertLess(close.index('nvmtl_vk_buffer_destroy'), close.index('IOConnectUnmapMemory64'))
        self.assertLess(close.index('IOConnectUnmapMemory64'), close.index('IOServiceClose'))
        self.assertIn('msz < span', vk)
        copy = method(vk, 'int nvmtl_scanout_copy(')
        self.assertLess(copy.index('atomic_exchange(&g_sc_busy'), copy.index('0x104, own, 3'))
        self.assertIn('if (rc != -2)', copy)
        dma = (ROOT / 'src/nmplugin/nvmtl_cpdma.c').read_text()
        close = method(dma, 'static void cd_close_conn(void)\n{')
        self.assertLess(close.index('IOConnectUnmapMemory64'), close.index('IOServiceClose'))
        retire = method(dma, 'static void cd_service_quarantine(void)\n{')
        self.assertLess(retire.index('0x104'), retire.index('g_cd.quarantined = 0'))

    def test_scanout_surface_lease_follows_front_and_home_outcomes(self):
        helper = self.source[
            self.source.index("static IOReturn nvSurfFlipIfReady("):
            self.source.index("static bool nvSurfQuarantined", self.source.index("static IOReturn nvSurfFlipIfReady("))
        ]
        self.assertIn("gSurfTracker.acquireRead(id)", helper)
        self.assertIn("if (acquired && result == kIOReturnSuccess) *scanoutLease = id", helper)
        self.assertIn("else if (acquired) gSurfTracker.releaseRead(id)", helper)

        home = self.source[
            self.source.index("static void nvAccelIopHome(IOService *fb, unsigned head)\n{"):
            self.source.index("static void nvAccelSurfScanoutSync", self.source.index("static void nvAccelIopHome(IOService *fb, unsigned head)\n{"))
        ]
        refused = home.index("if (rr != kIOReturnSuccess)")
        release = home.index("phxAccelSurfaceReadRelease(gIopFlipLeaseFront[head])")
        self.assertLess(refused, release)

    def test_dma_frame_drains_final_packet_only(self):
        dma = (ROOT / 'src/nmplugin/nvmtl_cpdma.c').read_text()
        emitter = method(dma, 'static uint32_t *cd_emit(')
        loop = dma[dma.index('for (size_t off = 0; off < bytes; off += kCdChunk)'):]
        loop = loop[:loop.index('const uint32_t ib_bytes')]
        code = '#include <stdint.h>\n#include <stddef.h>\n#define kCdDmaControl 0u\n'
        code += emitter + """
        int main(void) {
            const size_t kCdChunk = 2027520;
            struct { uint64_t va_dst[2]; } g_cd = {{0, 0}};
            unsigned bufidx = 0;
            uint64_t va_src = 0;
            size_t sizes[] = {4, kCdChunk, kCdChunk+4, 2*kCdChunk, 20736000};
            for (int i=0; i<5; ++i) {
                size_t bytes = sizes[i];
                uint32_t words[128], *w = words;
        """ + loop + """
                size_t count = (bytes+kCdChunk-1)/kCdChunk;
                if (w != words + count*7) return 1;
                for (size_t j=0; j<count; ++j)
                    if (words[7*j+1] != (j+1 == count ? 0x80000000u : 0u)) return 2;
            }
            return 0;
        }
        """
        with tempfile.TemporaryDirectory() as d:
            exe = str(pathlib.Path(d) / 'dma')
            subprocess.run(['cc', '-x', 'c', '-', '-o', exe], input=code, text=True, check=True)
            subprocess.run([exe], check=True)

    def test_dma_reader_join_is_scoped_and_rechecks_kernel_mark(self):
        events = self.events
        worker = events[events.index("dispatch_group_enter(nvmtl_dma_group())"):
                        events.index("frame = nvmtl_frame_next(")]
        steps = ["atomic_store(&nvmtl_dma_reader, sid)", "nvmtl_cpdma_copy(base, row, sid, pixfmt)",
                 "atomic_store(&nvmtl_dma_reader, 0)", "dispatch_group_leave(nvmtl_dma_group())",
                 "if (rc == 0) nvmtl_cpdma_wait_latch()"]
        positions = [worker.index(step) for step in steps]
        self.assertEqual(positions, sorted(positions))
        mark = events[events.index("static BOOL nvmtl_ws_mark_pending("):
                      events.index("// The GPU has finished part index")]
        self.assertIn("status == 0x80000007u && !joinedDMA", mark)
        self.assertIn("atomic_load(&nvmtl_dma_reader) == n.unsignedIntValue", mark)
        self.assertIn("dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC)", mark)
        self.assertIn("if (!timedOut) continue", mark)
        self.assertLess(mark.index("nvmtl_ws_mark(n.unsignedIntValue, YES)"),
                        mark.index("dispatch_group_wait("))

    def test_refused_write_mark_fails_command_without_gpu_submit(self):
        mark_start = self.events.index("static BOOL nvmtl_ws_mark_pending(")
        mark_end = self.events.index("// The GPU has finished part index", mark_start)
        mark = self.events[mark_start:mark_end]
        self.assertIn("nvmtl_ws_mark(n.unsignedIntValue, YES)", mark)
        self.assertIn("nvmtl_ws_release(holds, n.unsignedIntValue, settled)", mark)
        self.assertIn("return NO", mark)
        self.assertLess(mark.index("if (refused)"), mark.index("if (holds->early)"))

        submit_start = self.events.index("- (void)nvmtlSubmitWithEvents {")
        submit_end = self.events.index("@end", submit_start)
        submit = self.events[submit_start:submit_end]
        self.assertIn("const BOOL marksReady = nvmtl_ws_mark_pending(self)", submit)
        self.assertIn("if (marksReady) nvmtl_surface_register_writes(self)", submit)
        self.assertIn("else _cbError =", submit)

        advance = self.events[self.events.index("- (BOOL)nvmtlAdvancePart {"):]
        self.assertIn("if (_cbError) { [self nvmtlMarkScheduled]; [self nvmtlFinishExecution:_cbError];", advance)

        native_mark = self.source[
            self.source.index("static bool nvSurfMark("):
            self.source.index("static bool nvSurfWaitReady(", self.source.index("static bool nvSurfMark("))
        ]
        self.assertIn("gSurfTracker.readerCount(id) != 0", native_mark)
        self.assertIn("return false", native_mark)


if __name__ == "__main__":
    unittest.main()
