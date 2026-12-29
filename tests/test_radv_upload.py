import os
import pathlib
import subprocess
import tempfile
import unittest
from test_native_bo_lifetime import ROOT, method


class UploadFailure(unittest.TestCase):
    def test_map_failure(self):
        mesa = pathlib.Path(os.getenv('MESA_SRC', ROOT / '../../../mesa-phoenix'))
        src = mesa / 'src/amd/vulkan/radv_cmd_buffer.c'
        if not src.exists():
            self.skipTest('Set MESA_SRC to run against Mesa')
        patch = ROOT / 'mesa-patches-phoenix/0009-radv-transactional-upload.patch'
        with tempfile.TemporaryDirectory() as d:
            target = pathlib.Path(d) / src.name
            target.write_bytes(src.read_bytes())
            subprocess.run(['patch','-s','-p4','-i',str(patch)],cwd=d,check=True)
            s = target.read_text()
            code = r'''
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>
typedef int VkResult;
struct radeon_winsys_bo {int id;} old, fresh;
struct radv_cmd_buffer_upload {
    struct radeon_winsys_bo *upload_bo;
    unsigned size, offset;
    char *map;
    int list;
};
struct radv_cmd_buffer {
    struct radv_cmd_buffer_upload upload;
    struct radv_cmd_stream *cs;
    struct {int record_result;} vk;
};
struct radeon_info {int gfx_level;};
struct radv_physical_device {struct radeon_info info;} gpu;
static int added, destroyed, fail=1;
static char data[16384];
#define MAX2(a,b) ((a)>(b)?(a):(b))
#define VK_SUCCESS 0
#define VK_ERROR_OUT_OF_DEVICE_MEMORY -2
#define VK_ERROR_OUT_OF_HOST_MEMORY -1
#define GFX10 10
#define align(x,a) (((x)+(a)-1)&~((a)-1))
#define radv_cmd_buffer_device(c) NULL
#define radv_device_physical(d) (&gpu)
#define radv_bo_create(...) (bo=&fresh,0)
#define radv_buffer_map(ws,b) (fail ? NULL : data)
#define radv_bo_destroy(d,c,b) do {assert((b)==&fresh);destroyed++;}while(0)
#define vk_command_buffer_set_error(v,e) ((v)->record_result=(e))
#define vk_command_buffer_has_error(v) ((v)->record_result!=0)
#define radv_cs_add_buffer(...) added++
#define list_add(a,b) free(upload)
#define radv_rmv_log_command_buffer_bo_create(...)
''' + method(s,'static bool\nradv_cmd_buffer_resize_upload_buf(') + '\n' + method(s,'bool\nradv_cmd_buffer_upload_alloc_aligned(') + r'''
int main(void){
    struct radv_cmd_buffer c={.upload={&old,64,64,data,0}};
    unsigned off=999;
    void *p=NULL;
    assert(!radv_cmd_buffer_upload_alloc_aligned(&c,32,0,&off,&p));
    assert(c.vk.record_result==-2 && !added && destroyed==1);
    assert(c.upload.upload_bo==&old && c.upload.size==64 && c.upload.offset==64 && c.upload.map==data);
    assert(!radv_cmd_buffer_upload_alloc_aligned(&c,32,0,&off,&p));
    assert(!p && off==999 && destroyed==1);
    c.vk.record_result=0;
    fail=0;
    assert(radv_cmd_buffer_upload_alloc_aligned(&c,32,0,&off,&p));
    assert(p==data && off==0 && added==1 && c.upload.upload_bo==&fresh);
}
'''
            subprocess.run(['clang','-x','c','-','-o',d+'/test'],input=code,text=True,check=True)
            subprocess.run([d+'/test'],check=True)
