"""Regression tests for NMPlugin SPIR-V Set-3 bmask and PhxBringup RO host import."""
import pathlib
import subprocess
import tempfile
import unittest
from test_native_bo_lifetime import method

ROOT = pathlib.Path(__file__).resolve().parents[1]


class NmpluginPerfFixesTest(unittest.TestCase):
    def test_spirv_bmask_skips_fetch_set3(self):
        source = (ROOT / 'src/nmplugin/nvmtl_vk.c').read_text()
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#define NVMTL_NBUF 32
#define NVMTL_NTEX 128
#define NVMTL_NSAMP 32
#define NVMTL_ADDRESS_BINDING (NVMTL_NBUF + NVMTL_NTEX + NVMTL_NSAMP)
#define NVMTL_ADDRESS_BINDING_NUMBER 640
#define NVMTL_NSTEX 128
#define NVMTL_STEX_BINDING_NUMBER 480
'''
        code += method(source, 'static int nvmtl_spirv_bmask(')
        code += r'''
int main() {
    // Minimal SPIR-V module declaring:
    //   %1: DescriptorSet 1, Binding 640 (address table)
    //   %2: DescriptorSet 2, Binding 0   (bindless texture heap)
    //   %3: DescriptorSet 3, Binding 192 (framebuffer fetch [[color(0)]])
    //   %4: DescriptorSet 1, Binding 32  (sampled texture 0)
    const uint32_t spv[] = {
        0x07230203u, 0x00010500u, 0u, 16u, 0u,
        (4u << 16) | 71u, 1u, 34u, 1u,
        (4u << 16) | 71u, 1u, 33u, 640u,
        (4u << 16) | 71u, 2u, 34u, 2u,
        (4u << 16) | 71u, 2u, 33u, 0u,
        (4u << 16) | 71u, 3u, 34u, 3u,
        (4u << 16) | 71u, 3u, 33u, 192u,
        (4u << 16) | 71u, 4u, 34u, 1u,
        (4u << 16) | 71u, 4u, 33u, 32u,
    };
    uint64_t mask[4] = {};
    assert(nvmtl_spirv_bmask(spv, sizeof(spv), mask) == 1);
    // Buffer slot 0 (from set 2) must NOT be set; texture slot 32 and address table 192 MUST be set.
    assert((mask[0] & 0xffffffffull) == 0);
    assert((mask[0] & (1ull << 32)) != 0);
    assert((mask[NVMTL_ADDRESS_BINDING >> 6] & (1ull << (NVMTL_ADDRESS_BINDING & 63))) != 0);

    // An unknown binding on set 1 (e.g., 250) must still fail closed (return 0).
    const uint32_t bad_spv[] = {
        0x07230203u, 0x00010500u, 0u, 16u, 0u,
        (4u << 16) | 71u, 1u, 34u, 1u,
        (4u << 16) | 71u, 1u, 33u, 250u,
    };
    assert(nvmtl_spirv_bmask(bad_spv, sizeof(bad_spv), mask) == 0);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp)
            (path / 'test.cpp').write_text(code)
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
            subprocess.run([str(path / 'test')], check=True)

    def test_ro_host_import_fallback(self):
        source = (ROOT / 'src/phxbringup/PhxBringup.cpp').read_text()
        code = r'''
#include <cassert>
#include <cstdint>
#include "phxbringup/PhxRange.h"
using IOReturn = int;
constexpr int kIOReturnSuccess = 0, kIOReturnBadArgument = 1, kIOReturnNoMemory = 2;
constexpr int kIOReturnNoResources = 3, kIOReturnVMError = 4;
constexpr int kIODirectionInOut = 3, kIODirectionOut = 2;
constexpr uint64_t kHostMaxBo = 1024ull << 20, kHostCap = 4096ull << 20;
constexpr uint32_t PHXN_MAX_BOS = 4;
struct IOExternalMethodArguments { uint64_t scalarInput[4]; uint64_t scalarOutput[4]; };
bool shape(IOExternalMethodArguments *, int, int, int, int) { return true; }
struct IOMemoryDescriptor {
    int dir = 0;
    static bool rwFails, roFails;
    static unsigned releases;
    static IOMemoryDescriptor pool[8];
    static unsigned next;
    static IOMemoryDescriptor *withAddressRange(uint64_t, uint64_t, int d, void *) {
        auto *m = &pool[next++ % 8]; m->dir = d; return m;
    }
    IOReturn prepare() {
        if (dir == kIODirectionInOut) return rwFails ? kIOReturnVMError : kIOReturnSuccess;
        return roFails ? kIOReturnVMError : kIOReturnSuccess;
    }
    void release() { releases++; }
};
bool IOMemoryDescriptor::rwFails = false, IOMemoryDescriptor::roFails = false;
unsigned IOMemoryDescriptor::releases = 0, IOMemoryDescriptor::next = 0;
IOMemoryDescriptor IOMemoryDescriptor::pool[8]{};
struct IOAccelPhxNativeClient {
    struct Bo { IOMemoryDescriptor *md; uint64_t size; uint32_t domain; uint32_t bits; uint8_t *kva; bool host; bool ro; };
    Bo bos[PHXN_MAX_BOS]{};
    uint64_t hostUsed = 0;
    void *task = reinterpret_cast<void *>(1);
    IOReturn doBoImportHost(IOExternalMethodArguments *a);
};
'''
        code += method(source, 'IOReturn IOAccelPhxNativeClient::doBoImportHost(')
        code += r'''
int main() {
    IOAccelPhxNativeClient c;
    IOExternalMethodArguments a{{0x100000, 8192, 0, 0}, {0, 0, 0, 0}};
    // Writable pages succeed via kIODirectionInOut with ro == false.
    assert(c.doBoImportHost(&a) == kIOReturnSuccess);
    assert(a.scalarOutput[0] == 1 && c.bos[1].host && !c.bos[1].ro && c.bos[1].md->dir == kIODirectionInOut);

    // Read-only pages fail kIODirectionInOut, fall back to kIODirectionOut with ro == true.
    IOMemoryDescriptor::rwFails = true;
    a.scalarInput[0] = 0x200000;
    assert(c.doBoImportHost(&a) == kIOReturnSuccess);
    assert(a.scalarOutput[0] == 2 && c.bos[2].host && c.bos[2].ro && c.bos[2].md->dir == kIODirectionOut);
    assert(IOMemoryDescriptor::releases == 1);

    // Unmapped/invalid pages fail both directions and release both descriptors.
    IOMemoryDescriptor::roFails = true;
    a.scalarInput[0] = 0x300000;
    assert(c.doBoImportHost(&a) == kIOReturnVMError);
    assert(!c.bos[3].md && IOMemoryDescriptor::releases == 3);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp)
            (path / 'test.cpp').write_text(code)
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-I' + str(ROOT / 'src'),
                            str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
            subprocess.run([str(path / 'test')], check=True)


if __name__ == '__main__':
    unittest.main()
