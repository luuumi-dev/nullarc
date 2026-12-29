import pathlib
import subprocess
import tempfile
import unittest

from test_native_bo_lifetime import method

PLUGIN = pathlib.Path(__file__).resolve().parents[1] / "src/nmplugin"


class PreSubmitRecovery(unittest.TestCase):
    def test_failed_begin_is_sticky_until_next_submission(self):
        vk = (PLUGIN / 'nvmtl_vk.c').read_text()
        body = method(vk, 'int nvmtl_vk_pre_open(void)')
        code = """
#include <stddef.h>
typedef struct { int cb; } nvk_cmdbuf;
typedef struct { nvk_cmdbuf cb; unsigned nhold, failed, begun; void *hold[4]; } nvmtl_prologue;
static nvmtl_prologue *g_pre_cur;
static int g_pre_fail, attempts;
static int nvmtl_vk_cmd_begin(void *q, nvk_cmdbuf *cb) { return ++attempts == 1; }
#define nvlog(...) ((void)0)
typedef struct { int kind; void *next; int a,b; } VkMemoryBarrier;
#define VK_STRUCTURE_TYPE_MEMORY_BARRIER 0
#define VK_ACCESS_MEMORY_WRITE_BIT 1
#define VK_ACCESS_TRANSFER_READ_BIT 2
#define VK_ACCESS_TRANSFER_WRITE_BIT 4
#define pvkCmdPipelineBarrier(...) ((void)0)
"""
        code += body + """
int main(void) {
    nvmtl_prologue a = {0}, b = {0};
    if (nvmtl_vk_pre_open() != 0) return 1;
    g_pre_cur = &a;
    if (nvmtl_vk_pre_open() != -1 || !a.failed || a.begun) return 2;
    if (nvmtl_vk_pre_open() != -1 || attempts != 1) return 3;
    g_pre_cur = &b;
    if (nvmtl_vk_pre_open() != 1 || !b.begun || b.failed) return 4;
    if (nvmtl_vk_pre_open() != 1 || attempts != 2) return 5;
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as d:
            exe = str(pathlib.Path(d) / 'pre')
            subprocess.run(['cc', '-x', 'c', '-', '-o', exe], input=code, text=True, check=True)
            subprocess.run([exe], check=True)

    def test_no_drain_or_draw_on_failed_begin(self):
        obj = (PLUGIN / 'NVMTLObjects.m').read_text()
        for name in ('managed', 'zero'):
            flush = method(obj, 'static void nvmtl_' + name + '_flush(void)')
            self.assertLess(flush.index('if (batch < 0) return;'), flush.index('removeAllObjects'))
        vk = (PLUGIN / 'nvmtl_vk.c').read_text()
        submit = method(vk, 'int nvmtl_vk_submit_begin_at(')
        failure = submit[submit.index('if (pre->failed)'):submit.index('pvkQueueSubmit(')]
        for op in ('pthread_mutex_unlock', 'pvkDestroyFence', 'nvmtl_cmd_retire(c)', 'return -1;'):
            self.assertIn(op, failure)
