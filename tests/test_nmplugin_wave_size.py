#!/usr/bin/env python3
"""Unit-test the compute wave size (subgroup size) pinning logic and verify its wiring in nvmtl_vk.c.

nvmtl_wave_size.h decides, for one threadgroup size, whether a required subgroup size may be sent to the driver and
whether the full-subgroups stage flag must accompany it. The rules are the Vulkan validity requirements for
VkPipelineShaderStageRequiredSubgroupSizeCreateInfo on a compute stage; a request that breaks one is never sent, so
the pipeline is built exactly as before.

The header needs no Vulkan and no device: the test compiles it with sanitizers and exercises every rule, including the
degradations (feature absent, size out of range, threadgroup not a whole number of subgroups). It then checks that
nvmtl_vk.c calls the same function where it creates threadgroup-size variants and enables the device feature only
when the knob asks for a pin.
"""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "src/nmplugin/nvmtl_wave_size.h"
VK_SRC = ROOT / "src/nmplugin/nvmtl_vk.c"


def compile_and_run(source: str) -> None:
    with tempfile.TemporaryDirectory() as d:
        c = Path(d) / "t.c"
        c.write_text(source)
        bin_ = Path(d) / "t"
        subprocess.run(["xcrun", "clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                        "-fno-omit-frame-pointer", "-g", "-I", str(HEADER.parent), "-o", str(bin_), str(c)], check=True)
        subprocess.run([str(bin_)], check=True)


class WaveSizeTests(unittest.TestCase):
    def test_pin_rules_under_sanitizers(self):
        compile_and_run(r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "nvmtl_wave_size.h"

/* gfx1103 as RADV reports it: subgroup size 32..64, both features present. A compound literal, so its address can be taken. */
#define GFX1103(want) ((nvmtl_wave){ (want), 32, 64, 1, 1 })

static int pin(const nvmtl_wave *w, uint32_t x, uint32_t y, uint32_t z, int lin, uint32_t *size, int *full) {
    uint32_t l[3] = { x, y, z };
    return nvmtl_wave_pin(w, l, lin, size, full);
}

int main(void) {
    uint32_t size = 0; int full = 0;

    /* auto (the default): nothing is ever sent, whatever the device or the threadgroup */
    assert(!pin(&GFX1103(0), 64, 1, 1, 0, &size, &full));
    assert(!pin(&GFX1103(0), 16, 16, 1, 0, &size, &full));
    assert(!pin(&GFX1103(0), 32, 1, 1, 0, &size, &full));

    /* the declared size of Apple's MPS and Espresso kernels: 64 x 1 x 1, a pin of 32 is SMALLER than local x,
       so it is legal only with the full-subgroups flag, and 64 is one whole number of 32-wide subgroups */
    assert(pin(&GFX1103(32), 64, 1, 1, 0, &size, &full) == 1); assert(size == 32 && full == 1);

    /* a pin of 64 at local x 64: size >= local x, a plain request, no flag */
    assert(pin(&GFX1103(64), 64, 1, 1, 0, &size, &full) == 1); assert(size == 64 && full == 0);

    /* local x 16: a pin of 32 is larger than the threadgroup: plain request */
    assert(pin(&GFX1103(32), 16, 1, 1, 0, &size, &full) == 1); assert(size == 32 && full == 0);
    /* and the same for a 2-D threadgroup whose x is small */
    assert(pin(&GFX1103(32), 8, 8, 1, 0, &size, &full) == 1); assert(size == 32 && full == 0);

    /* a 256-thread tile (16 x 16 x 1): x = 16, so 32 > x: plain request */
    assert(pin(&GFX1103(32), 16, 16, 1, 0, &size, &full) == 1); assert(size == 32 && full == 0);

    /* local x larger than the pin but not a whole number of subgroups (48, 80): the flag cannot rescue it, so the
       pin is not sent and the pipeline is built exactly as today */
    assert(!pin(&GFX1103(32), 48, 1, 1, 0, &size, &full));
    assert(!pin(&GFX1103(32), 80, 1, 1, 0, &size, &full));
    /* 96, 128 and 256 are whole numbers of 32-wide subgroups: sent with the flag */
    assert(pin(&GFX1103(32), 96, 1, 1, 0, &size, &full) == 1 && size == 32 && full == 1);
    assert(pin(&GFX1103(32), 128, 1, 1, 0, &size, &full) == 1 && full == 1);
    assert(pin(&GFX1103(32), 256, 1, 1, 0, &size, &full) == 1 && full == 1);
    /* a pin of 64 follows the same rule: 64 threads are one whole wave64, 32 threads are smaller than the pin */
    assert(pin(&GFX1103(64), 128, 1, 1, 0, &size, &full) == 1 && full == 1);
    assert(!pin(&GFX1103(64), 96, 1, 1, 0, &size, &full));

    /* a linearized threadgroup runs as (x*y*z) x 1 x 1, so the invocation count is what matters */
    assert(pin(&GFX1103(32), 16, 16, 1, 1, &size, &full) == 1); assert(size == 32 && full == 1);   /* 256 threads */
    assert(pin(&GFX1103(32), 8, 8, 1, 1, &size, &full) == 1); assert(size == 32 && full == 1);     /* 64 threads */
    assert(pin(&GFX1103(32), 8, 4, 3, 1, &size, &full) == 1); assert(size == 32 && full == 1);     /* 96 threads, a multiple of 32 */
    assert(!pin(&GFX1103(32), 6, 5, 3, 1, &size, &full));                                         /* 90 threads: not a multiple of 32 */
    assert(pin(&GFX1103(32), 16, 1, 1, 1, &size, &full) == 1 && full == 0);                      /* 16 threads: 32 > 16, plain */

    /* ---- safe degradation: the device cannot honour the pin ---- */
    /* subgroupSizeControl is not supported (control = 0): never sent */
    { nvmtl_wave w = { 32, 32, 64, 0, 1 }; assert(!pin(&w, 64, 1, 1, 0, &size, &full)); assert(!pin(&w, 16, 1, 1, 0, &size, &full)); }
    /* the limits were never queried (min = 0): never sent */
    { nvmtl_wave w = { 32, 0, 64, 1, 1 }; assert(!pin(&w, 64, 1, 1, 0, &size, &full)); }
    /* the asked-for size is out of the device's range */
    { nvmtl_wave w = { 32, 64, 64, 1, 1 }; assert(!pin(&w, 64, 1, 1, 0, &size, &full)); }   /* a wave64-only device */
    { nvmtl_wave w = { 64, 32, 32, 1, 1 }; assert(!pin(&w, 64, 1, 1, 0, &size, &full)); }   /* a wave32-only device */
    /* computeFullSubgroups is not supported: a plain request still works where size >= local x ... */
    { nvmtl_wave w = { 32, 32, 64, 1, 0 }; assert(pin(&w, 16, 1, 1, 0, &size, &full) == 1 && full == 0); }
    /* ... but the case that needs the flag (a 64-wide threadgroup) degrades to no pin, which is what happens today */
    { nvmtl_wave w = { 32, 32, 64, 1, 0 }; assert(!pin(&w, 64, 1, 1, 0, &size, &full)); assert(!pin(&w, 256, 1, 1, 0, &size, &full)); }

    /* a zero threadgroup: never sent */
    assert(!pin(&GFX1103(32), 0, 1, 1, 0, &size, &full));

    /* the output variables are untouched when no pin is sent */
    size = 123; full = 7; assert(!pin(&GFX1103(32), 48, 1, 1, 0, &size, &full)); assert(size == 123 && full == 7);

    /* ---- the knob ---- */
    assert(nvmtl_wave_parse(NULL) == 0);
    assert(nvmtl_wave_parse("") == 0);
    assert(nvmtl_wave_parse("auto") == 0);
    assert(nvmtl_wave_parse("32") == 32);
    assert(nvmtl_wave_parse("64") == 64);
    assert(nvmtl_wave_parse("16") == 0);     /* anything else is auto: an unknown value never pins */
    assert(nvmtl_wave_parse("1") == 0);
    assert(nvmtl_wave_parse("032") == 0);
    assert(nvmtl_wave_parse("32 ") == 0);

    /* nvmtl_wave_supported: the size must be inside the queried range, and control must be on */
    { nvmtl_wave w = GFX1103(32); assert(nvmtl_wave_supported(&w, 32) && nvmtl_wave_supported(&w, 64)); assert(!nvmtl_wave_supported(&w, 16)); }
    puts("wave size pin rules: OK");
    return 0;
}
""")

    def test_header_is_pure_c_and_self_contained(self):
        text = HEADER.read_text()
        self.assertIn("SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0", text)
        # code only: strip block and line comments, which may name Vulkan types in prose
        code = re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)
        self.assertNotIn("#include <vulkan", code)
        for forbidden in ("Vk", "nvlog(", "malloc(", "pthread_", "dispatch_"):
            self.assertNotRegex(code, r"(?<![A-Za-z_])" + re.escape(forbidden),
                                f"the decision header must stay pure C (found {forbidden!r} in code)")

    def test_variant_creation_pins_and_falls_back(self):
        src = VK_SRC.read_text()
        self.assertIn('#include "nvmtl_wave_size.h"', src)
        # the variant is where the real local size is known: the pin is decided there, from the linearize constant
        self.assertIn("nvmtl_wave_pin(&g_wave, l, sd[3], &wsize, &wfull)", src)
        # the required subgroup size travels on the stage's pNext chain, and the flag on the same stage
        self.assertIn("VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO", src)
        self.assertIn("VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT", src)
        # safety property: a refused pinned pipeline is rebuilt unpinned rather than skipping the dispatch
        self.assertIn("built UNPINNED instead", src)
        # the base pipeline (no threadgroup size) is never dispatched, so it carries no pin: exactly one pin site
        self.assertEqual(src.count("nvmtl_wave_pin("), 1)

    def test_feature_is_enabled_only_on_request(self):
        src = VK_SRC.read_text()
        self.assertIn('getenv("NVMTL_COMPUTE_WAVE_SIZE")', src)
        # the enable sits inside the knob's branch: 'if (g_wave.want) {'
        m = re.search(r"if \(g_wave\.want\) \{(.*?)\n        \}\n", src, re.S)
        self.assertIsNotNone(m, "the feature enable must be guarded by the knob")
        block = m.group(1)
        self.assertIn("VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES", block)
        self.assertIn("v13.subgroupSizeControl = VK_TRUE", block)
        # guarded by the queried support, as every other optional feature in this file is
        self.assertIn("q13.subgroupSizeControl == VK_TRUE", block)
        self.assertIn("wsp.minSubgroupSize <= g_wave.want && g_wave.want <= wsp.maxSubgroupSize", block)
        # computeFullSubgroups is enabled only when the device reports it
        self.assertRegex(block, r"if \(q13\.computeFullSubgroups == VK_TRUE\) \{ v13\.computeFullSubgroups = VK_TRUE;")

    def test_wave_knob_is_documented_as_an_escape(self):
        """The knob changes how kernels are compiled, so it must be an explicit opt-in with a default of auto."""
        src = VK_SRC.read_text()
        self.assertIn("NVMTL_COMPUTE_WAVE_SIZE=auto|32|64", src)
        header = HEADER.read_text()
        self.assertIn("NVMTL_COMPUTE_WAVE_SIZE", header)


if __name__ == "__main__":
    unittest.main()
