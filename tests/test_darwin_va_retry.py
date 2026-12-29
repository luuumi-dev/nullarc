import pathlib
import tempfile
import subprocess
import unittest


class DarwinMapRetry(unittest.TestCase):
    def test_only_transient_map_is_retried(self):
        patch = (pathlib.Path(__file__).resolve().parents[1] /
                 'mesa-patches-phoenix/0008-radv-darwin-retire-va-before-reuse.patch').read_text()
        added = '\n'.join(line[1:] for line in patch.splitlines() if line.startswith('+'))
        block = added[added.index('   if (kr == kIOReturnBusy'):].split('++ b/')[0]
        code = """
#include <stdint.h>
#include <stddef.h>
#include <assert.h>
#define kIOReturnBusy 7
#define ACD_SEL_GEM_VA 5
#define ACD_SEL_BO_CREATE 3
#define N48N_VA_OP_MAP 1
#define os_log(...) ((void)0)
static int calls, next;
static uint64_t now;
#define usleep(n) (now += (n)*1000)
#define clock_gettime_nsec_np(x) now
#define IOConnectCallMethod(...) (++calls, next)
struct n48n_gem_va { int operation; };
static int run(int kr, int sel, int op) {
    struct n48n_gem_va va = {op};
    struct { int proxy; } ctx = {0}, *c = &ctx;
    void *stin = &va;
    size_t stinsz = sizeof(va);
    int nsin=0, nsout=0, stout=0, stoutsz=0;
""" + block + """
    return kr;
}
int main(void) {
    assert(run(7,5,2)==7 && !calls);
    assert(run(7,3,1)==7 && !calls);
    assert(run(8,5,1)==8 && !calls);
    assert(run(7,5,1)==0 && calls==1);
    next=9;
    assert(run(7,5,1)==9 && calls==2);
    next=7; calls=0;
    assert(run(7,5,1)==7 && calls>0 && calls<=24);
}
"""
        with tempfile.TemporaryDirectory() as d:
            exe = str(pathlib.Path(d) / 'retry')
            subprocess.run(['cc', '-x', 'c', '-', '-o', exe], input=code, text=True, check=True)
            subprocess.run([exe], check=True)

    def test_alternate_reservation_lifetime(self):
        patch = (pathlib.Path(__file__).resolve().parents[1] /
                 'mesa-patches-phoenix/0008-radv-darwin-retire-va-before-reuse.patch').read_text()
        added = '\n'.join(line[1:] for line in patch.splitlines() if line.startswith('+'))
        block = added[added.index('   if (r == -EBUSY'):].split('#endif')[0]
        code = """
#include <stdint.h>
#include <errno.h>
#include <assert.h>
typedef int amdgpu_va_handle;
static int released, attempts, alloc_fail, map_rc;
#define RADEON_FLAG_VM_UPDATE_WAIT 1
#define ac_drm_va_range_alloc(...) (alt_handle=2, alt_va=8192, ++attempts, alloc_fail)
#define radv_amdgpu_bo_va_op(...) (assert(!released),map_rc)
#define ac_drm_va_range_free(h) (assert(!released),released=h)
#define os_log(...) ((void)0)
static int run(int r, int replay_address, int flags) {
    struct { struct { uint64_t va; } base; int va_handle; } b = {{4096},1}, *bo=&b;
    uint64_t va=4096;
    int va_handle=1;
    released=attempts=0;
""" + block + """
    assert(va_handle==b.va_handle && va==b.base.va);
    if(released==1) assert(!r && va_handle==2 && va==8192);
    else assert(va==4096 && va_handle==1);
    return r;
}
int main(void) {
    assert(run(-EBUSY,1,0)==-EBUSY && !attempts);
    assert(run(-EBUSY,0,1)==-EBUSY && !attempts);
    assert(run(-ENOMEM,0,0)==-ENOMEM && !attempts);
    assert(run(-EBUSY,0,0)==0 && released==1);
    map_rc=-EIO;
    assert(run(-EBUSY,0,0)==-EIO && released==2);
    alloc_fail=1;
    assert(run(-EBUSY,0,0)==-EBUSY && !released);
}
"""
        with tempfile.TemporaryDirectory() as d:
            exe = str(pathlib.Path(d) / 'alternate')
            subprocess.run(['cc', '-x', 'c', '-', '-o', exe], input=code, text=True, check=True)
            subprocess.run([exe], check=True)
