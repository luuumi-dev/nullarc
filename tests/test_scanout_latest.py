"""Run the plugin's frame handoff with ARC and concurrent producers on macOS."""
import pathlib
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


@unittest.skipUnless(sys.platform == 'darwin', 'requires Foundation and libdispatch')
class LatestFrameTest(unittest.TestCase):
    def test_latest_and_retirement(self):
        src = (ROOT / 'src/nmplugin/NVMTLEventSync.m').read_text()
        start = src.index('static _Atomic int sc_pending;')
        end = src.index('static BOOL nvmtl_ws_mark_pending(', start)
        code = '''#import <Foundation/Foundation.h>
#include <stdatomic.h>
#include <assert.h>
typedef NSObject NVMTLTexture;
''' + src[start:end] + r'''
int main(void) { @autoreleasepool {
    NSObject *a = [NSObject new], *b = [NSObject new], *c = [NSObject new];
    BOOL warn = NO;
    assert(nvmtl_frame_offer(a, 0, YES, &warn));
    __weak NSObject *discarded;
    @autoreleasepool {
        NSObject *tmp = [NSObject new];
        discarded = tmp;
        assert(!nvmtl_frame_offer(tmp, 2, YES, &warn));
    }
    assert(discarded);
    assert(!nvmtl_frame_offer(b, 3, YES, &warn));
    assert(!discarded && !warn);
    assert(!nvmtl_frame_offer(c, 505, YES, &warn) && warn);
    assert(nvmtl_frame_next(506) == c);
    assert(!nvmtl_frame_next(507));
    assert(nvmtl_frame_offer(a, 508, NO, &warn));
    assert(!nvmtl_frame_offer(b, 509, NO, &warn));
    assert(!nvmtl_frame_next(510));
    for (unsigned j = 0; j < 100; ++j) {
        __block _Atomic int winners = 0;
        dispatch_apply(128, dispatch_get_global_queue(0,0), ^(size_t i) {
            BOOL w = NO;
            if (nvmtl_frame_offer(i & 1 ? a : b, 800, YES, &w))
                atomic_fetch_add(&winners,1);
        });
        assert(atomic_load(&winners)==1);
        assert(!nvmtl_frame_offer(c, 801, YES, &warn));
        assert(nvmtl_frame_next(802)==c);
        assert(!nvmtl_frame_next(803));
    }
}}
'''
        with tempfile.TemporaryDirectory() as d:
            exe = pathlib.Path(d) / 'frames'
            subprocess.run(['clang','-x','objective-c','-fobjc-arc','-fblocks',
                            '-framework','Foundation','-','-o',exe],input=code,text=True,check=True)
            subprocess.run([exe],check=True,timeout=15)

    def test_latch_retry_restores_output_capacity(self):
        from test_native_bo_lifetime import method
        src = (ROOT / 'src/nmplugin/nvmtl_cpdma.c').read_text()
        code = r'''
#include <stdint.h>
#include <stddef.h>
#include <assert.h>
typedef int kern_return_t;
enum { KERN_SUCCESS, kIOReturnBadArgument, kIOReturnNotReady };
static struct { int conn; } g_sc;
static int calls, waits, ready, short_reply;
static int elapsed;
static double cd_now_us(void) { return elapsed; }
static void usleep(int us) { assert(us == 500 || us == 250); elapsed += us; ++waits; }
static int IOConnectCallScalarMethod(int c,int op,void *in,int n,uint64_t *out,uint32_t *count) {
    assert(op==0x100 && *count==6);
    if (++calls < ready) { *count=0; return kIOReturnNotReady; }
    if (short_reply) *count=3;
    return KERN_SUCCESS;
}
''' + method(src, 'void nvmtl_cpdma_wait_latch(') + method(src, 'static kern_return_t cd_getinfo(') + r'''
int main(void) {
    uint64_t out[6];
    uint32_t count=6;
    ready=33;
    nvmtl_cpdma_wait_latch();
    assert(calls==33 && elapsed==8000);
    calls=elapsed=waits=0; ready=1000;
    nvmtl_cpdma_wait_latch();
    assert(calls==36 && elapsed==9000);
    calls=elapsed=waits=0;
    ready=8;
    assert(cd_getinfo(out,&count)==KERN_SUCCESS && calls==8 && waits==7);
    calls=waits=0; ready=9;
    assert(cd_getinfo(out,&count)==kIOReturnNotReady && calls==8 && waits==7);
    count=6; short_reply=1;
    assert(cd_getinfo(out,&count)==kIOReturnBadArgument);
}
'''
        with tempfile.TemporaryDirectory() as d:
            exe = pathlib.Path(d) / 'latch'
            subprocess.run(['clang','-x','c','-','-o',exe],input=code,text=True,check=True)
            subprocess.run([exe],check=True)
