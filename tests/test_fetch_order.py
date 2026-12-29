"""Exercise the actual Vulkan command emission with a recording backend."""
from test_native_bo_lifetime import ROOT, method
import pathlib
import subprocess
import tempfile
import unittest


class FetchOrder(unittest.TestCase):
    def test_lists(self):
        src = (ROOT / 'src/nmplugin/nvmtl_vk.c').read_text()
        code = r'''
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <assert.h>
typedef struct {int cb, nobind, fetch_draw, topo;} nvk_cmdbuf;
typedef struct {void *buf;} nvk_buffer;
typedef void *VkBuffer;
#define nvlog(...) ((void)0)
#define nvmtl_index_range_ok(...) 1
#define pvkCmdBindIndexBuffer(...) ((void)0)
#define NVMTL_SEMU_DRAW(c,d) d
static unsigned draws, barriers;
static void nvmtl_fetch_barrier(nvk_cmdbuf *c){assert(draws==barriers+1); barriers++;}
static void pvkCmdDraw(int cb,unsigned count,unsigned n,unsigned first,unsigned inst){
    assert(draws==barriers && count==2 && n==1);
    assert(first==5+2*(draws%3) && inst==7+draws/3);
    draws++;
}
static void pvkCmdDrawIndexed(int cb,unsigned count,unsigned n,unsigned first,int base,unsigned inst){
    assert(base==-3);pvkCmdDraw(cb,count,n,first+5,inst);
}
''' + '\n'.join(method(src, sig) for sig in (
            'static uint32_t nvmtl_fetch_split(', 'void nvmtl_vk_cmd_draw(',
            'void nvmtl_vk_cmd_draw_indexed(')) + r'''
int main(){
    nvk_cmdbuf c={0,0,1,1};
    nvmtl_vk_cmd_draw(&c,5,7,2,7);
    assert(draws==6 && barriers==5);
    draws=barriers=0;
    nvmtl_vk_cmd_draw_indexed(&c,NULL,0,6,0,2,-3,7);
    assert(draws==6 && barriers==5);
    assert(!nvmtl_fetch_split(&c,2,1) && !nvmtl_fetch_split(&c,514,1));
    assert(nvmtl_fetch_split(&c,2,2)==2);
    c.topo=3;assert(nvmtl_fetch_split(&c,6,1)==3);
    c.topo=2;assert(!nvmtl_fetch_split(&c,6,1));
    c.topo=4;assert(!nvmtl_fetch_split(&c,6,1));
    c.topo=1;c.fetch_draw=0;assert(!nvmtl_fetch_split(&c,6,1));
}
'''
        with tempfile.TemporaryDirectory() as d:
            exe = pathlib.Path(d) / 'order'
            subprocess.run(['clang','-x','c','-','-o',exe],input=code,text=True,check=True)
            subprocess.run([exe],check=True)
