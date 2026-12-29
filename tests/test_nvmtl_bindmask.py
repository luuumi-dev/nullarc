import subprocess
import tempfile
import unittest
from test_native_bo_lifetime import ROOT, method


class BindMask(unittest.TestCase):
    def test_shader_switch(self):
        src = (ROOT / 'src/nmplugin/nvmtl_vk.c').read_text()
        defs = ""
        for name in ('NBUF', 'NTEX', 'NSAMP', 'ADDRESS_BINDING', 'NSTEX',
                     'STEX_BASE', 'NBIND', 'E78_HAS', 'COPY_HAS'):
            defs += next(line for line in src.splitlines()
                         if line.startswith('#define NVMTL_'+name+' ') or
                         line.startswith('#define NVMTL_'+name+'('))+'\n'
        code = '#include <stdint.h>\n#include <assert.h>\n'+defs+method(
            src, 'static int nvmtl_changes_unused(')+r'''
int main(void) {
    for (unsigned i=0; i<NVMTL_NBIND; ++i) {
        uint64_t changed[(NVMTL_NBIND+63)/64]={0}, mask[4]={0};
        changed[i/64] = 1ull << (i%64);
        if (i>=NVMTL_STEX_BASE) {
            assert(!nvmtl_changes_unused(changed,mask));
            if (i>=256) assert(!NVMTL_COPY_HAS(mask,i));
            continue;
        }
        assert(nvmtl_changes_unused(changed,mask));
        mask[i/64] |= 1ull << (i%64);
        assert(!nvmtl_changes_unused(changed,mask));
        if (i<NVMTL_NBUF) {
            mask[0]=0;
            mask[NVMTL_ADDRESS_BINDING/64]=1ull<<(NVMTL_ADDRESS_BINDING%64);
            assert(!nvmtl_changes_unused(changed,mask));
        }
    }
}
'''
        with tempfile.TemporaryDirectory() as d:
            subprocess.run(['clang','-x','c','-','-o',d+'/test'],input=code,text=True,check=True)
            subprocess.run([d+'/test'],check=True)
