#!/usr/bin/env python3
"""Unit-test the compute wave size (subgroup size) pinning logic and verify its wiring in the plugin.

nvmtl_wave_size.h holds three pure-C decisions:
  - nvmtl_wave_pin: for one threadgroup size, whether a required subgroup size may be sent to the driver and
    whether the full-subgroups stage flag must accompany it. The rules are the Vulkan validity requirements for
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo on a compute stage; a request that breaks one is never sent,
    so the pipeline is built exactly as before.
  - nvmtl_radv_perftest_with_cswave32: the RADV_PERFTEST value that holds the exact token cswave32.
  - nvmtl_nn_allow_process: who may load the neural-network libraries, and the interlock that refuses them on AMD
    unless compute is pinned to wave32.

The header needs no Vulkan and no device: the tests compile it with sanitizers and exercise every rule, including
the degradations (feature absent, size out of range, threadgroup not a whole number of subgroups). They then check
that nvmtl_vk.c and NVMTLDevice.m call the same functions where they are used.
"""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "src/nmplugin/nvmtl_wave_size.h"
VK_SRC = ROOT / "src/nmplugin/nvmtl_vk.c"
DEVICE_SRC = ROOT / "src/nmplugin/NVMTLDevice.m"


def compile_and_run(source: str) -> None:
    with tempfile.TemporaryDirectory() as d:
        c = Path(d) / "t.c"
        c.write_text(source)
        bin_ = Path(d) / "t"
        subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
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

    def test_radv_perftest_cswave32_rules_under_sanitizers(self):
        compile_and_run(r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "nvmtl_wave_size.h"

static void expect(const char *existing, const char *want, const char *label) {
    char out[64];
    memset(out, 0x7f, sizeof out);
    const int rc = nvmtl_radv_perftest_with_cswave32(existing, out, sizeof out);
    assert(rc == 1 && !strcmp(out, want)); (void)label;
    printf("  %-28s -> %s\n", label, out);
}
static void reject(const char *existing, size_t sz, const char *label) {
    char out[64];
    memset(out, 0x7f, sizeof out);
    const int rc = nvmtl_radv_perftest_with_cswave32(existing, out, sz);
    assert(rc == 0);                                 /* too small: refused, never truncated */
    for (size_t i = 0; i < sizeof out; i++) assert(out[i] == (char)0x7f);   /* and the buffer is left untouched */
    (void)label;
}

int main(void) {
    /* NULL, empty, a single token, already present in the middle, trailing commas */
    expect(NULL, "cswave32", "NULL");
    expect("", "cswave32", "empty");
    expect("gpl", "gpl,cswave32", "gpl");
    expect("cswave32", "cswave32", "cswave32 (unchanged)");
    expect("gpl,cswave32,sam", "gpl,cswave32,sam", "gpl,cswave32,sam (unchanged)");
    expect("gpl,", "gpl,cswave32", "gpl, (trailing comma trimmed)");
    expect("gpl,, ", "gpl,cswave32", "gpl,, (all trailing commas trimmed)");
    expect(",", "cswave32", ", (only commas)");
    expect("mycswave32", "mycswave32,cswave32", "mycswave32 (substring: appended)");
    expect("cswave32_extra", "cswave32_extra,cswave32", "cswave32_extra (substring: appended)");
    expect("mycswave32,x", "mycswave32,x,cswave32", "mycswave32,x (substring: appended)");
    expect("sam,gpl", "sam,gpl,cswave32", "sam,gpl");
    /* the token never becomes a substring of a neighbour: whole tokens only */
    expect("gpl,cswave32", "gpl,cswave32", "gpl,cswave32 (unchanged, no second one)");
    /* ---- small-buffer overflow rejection: nothing is ever truncated ---- */
    reject("gpl", 10, "gpl into 10 bytes (needs 13)");
    reject("gpl,cswave32,sam", 16, "unchanged value into 16 bytes (needs 17)");
    reject(NULL, 8, "cswave32 alone into 8 bytes (needs 9)");
    reject("gpl,", 12, "gpl, into 12 bytes (needs 13)");
    /* exactly enough room works */
    { char out[13]; assert(nvmtl_radv_perftest_with_cswave32("gpl", out, 13) == 1 && !strcmp(out, "gpl,cswave32")); }
    { char out[10]; assert(nvmtl_radv_perftest_with_cswave32(NULL, out, 10) == 1 && !strcmp(out, "cswave32")); }
    puts("RADV_PERFTEST cswave32: OK");
    return 0;
}
""")

    def test_nn_allow_process_interlock_under_sanitizers(self):
        compile_and_run(r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "nvmtl_wave_size.h"

/* every AMD combination that must be REFUSED: the pin is missing, so the interlock wins over any knob */
static void amd_refuses(const char *allow, const char *probe, const char *wave, const char *prog) {
    int r = -1;
    assert(nvmtl_nn_allow_process(allow, probe, wave, prog, 1, &r) == 0);
    assert(r == 1);                                  /* and the caller is told why */
    assert(nvmtl_nn_allow_process(allow, probe, wave, prog, 1, NULL) == 0);   /* a NULL flag pointer is fine */
}
/* every AMD combination that is ALLOWED: the pin is present and the process asked for it */
static void amd_allows(const char *allow, const char *probe, const char *wave, const char *prog) {
    int r = 1;
    assert(nvmtl_nn_allow_process(allow, probe, wave, prog, 1, &r) == 1);
    assert(r == 0);
}
/* a request that is refused for a reason other than the pin leaves the flag at 0 */
static void refused(const char *allow, const char *probe, const char *wave, const char *prog, int is_amd) {
    int r = -1;
    assert(nvmtl_nn_allow_process(allow, probe, wave, prog, is_amd, &r) == 0);
    assert(r == 0);
}
/* non-AMD keeps the old behaviour: the knobs work without any pin */
static void other_allows(const char *allow, const char *probe, const char *wave, const char *prog) {
    int r = 1;
    assert(nvmtl_nn_allow_process(allow, probe, wave, prog, 0, &r) == 1);
    assert(r == 0);
}

int main(void) {
    /* ---- AMD: HARD interlock, no pin -> refused whatever the knob says, and the flag is set ---- */
    amd_refuses("1", NULL, NULL, "Preview");
    amd_refuses("1", NULL, "auto", "Preview");
    amd_refuses("1", NULL, "64", "Preview");
    amd_refuses("Preview", NULL, NULL, "Preview");
    amd_refuses("Preview,qlmanage,QuickLookUIService", NULL, "auto", "qlmanage");
    amd_refuses(NULL, "1", NULL, "nnprobe");
    /* ---- AMD: with the pin, exact token matches ---- */
    amd_allows("1", NULL, "32", "WindowServer");
    amd_allows("Preview,qlmanage,QuickLookUIService", NULL, "32", "Preview");
    amd_allows("Preview,qlmanage,QuickLookUIService", NULL, "32", "QuickLookUIService");
    amd_allows("Preview, qlmanage ,\tQuickLookUIService", NULL, "32", "qlmanage");   /* spaces/tabs around tokens */
    amd_allows(" Preview , qlmanage ", NULL, "32", "Preview");                         /* ... and at the ends */
    amd_allows(NULL, "1", "32", "nnprobe");                                          /* the probe knob, for nnprobe only */
    /* ... and never a substring: the refusal here is "not requested", so the flag stays 0 */
    refused("Preview,qlmanage", NULL, "32", "magpie", 1);
    refused("Preview,qlmanage", NULL, "32", "PreviewHelper", 1);
    refused("Preview,qlmanage", NULL, "32", "Preview2", 1);
    refused("Preview,qlmanage", NULL, "32", "WindowServer", 1);
    refused("Preview,qlmanage", NULL, "32", "", 1);
    refused(NULL, "1", "32", "nnprobex", 1);            /* the probe knob is for the exact name nnprobe */
    refused(NULL, "1", "32", "mynprobe", 1);
    refused(NULL, "0", "32", "nnprobe", 1);             /* NVMTL_NN_PROBE must start with '1' */
    refused("true", NULL, "32", "Preview", 1);          /* NVMTL_ALLOW_NN is "1" or a NAME LIST: "true"/"yes" name no process */
    refused("yes", NULL, "32", "Preview", 1);
    refused("01", NULL, "32", "Preview", 1);           /* not "1" exactly */
    refused(NULL, NULL, NULL, "Preview", 1);            /* nothing asked for at all */

    /* ---- non-AMD: existing behaviour, no pin needed ---- */
    other_allows("1", NULL, NULL, "Preview");
    other_allows("1", NULL, "auto", "Preview");
    other_allows("1", NULL, "64", "Preview");          /* wave64 is fine off AMD */
    other_allows("Preview,qlmanage", NULL, NULL, "Preview");
    other_allows(NULL, "1", NULL, "nnprobe");
    refused("Preview,qlmanage", NULL, NULL, "magpie", 0);
    refused(NULL, "1", NULL, "nnprobex", 0);
    refused(NULL, NULL, NULL, "Preview", 0);

    /* ---- edge cases ---- */
    refused("", NULL, "32", "", 1);                      /* an empty list matches nothing, not even an empty name */
    refused("", NULL, "32", "Preview", 1);
    other_allows("1", NULL, "32", "");                  /* ALLOW_NN=1 needs no name */
    { int r = -1; assert(nvmtl_nn_allow_process("1", NULL, "32", NULL, 1, &r) == 1); assert(r == 0); }   /* NULL progname */
    assert(nvmtl_nn_allow_process("1", NULL, "64", NULL, 1, NULL) == 0);   /* NULL progname and NULL flag: still refused */
    { char big[300]; memset(big, 'a', sizeof big); big[sizeof big - 1] = 0;   /* a list too long for the stack copy: ignored, never matched */
      int r = -1; assert(nvmtl_nn_allow_process(big, NULL, "32", "Preview", 1, &r) == 0); assert(r == 0); }
    { char big[300]; memset(big, 'a', sizeof big); memcpy(big, "Preview", 7); big[sizeof big - 1] = 0;
      int r = -1; assert(nvmtl_nn_allow_process(big, NULL, "32", "Preview", 1, &r) == 0); assert(r == 0); }

    puts("NN allow process interlock: OK");
    return 0;
}
""")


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

    def test_radv_perftest_is_set_before_the_radv_dlopen(self):
        """Belt-and-suspenders: RADV reads RADV_PERFTEST once at initialization, so it must be in the environment
        before the driver is dlopen'ed, and only for the RADV ICD under the W32 pin."""
        src = VK_SRC.read_text()
        self.assertIn('#include "nvmtl_wave_size.h"', src)
        self.assertEqual(src.count("nvmtl_radv_perftest_with_cswave32("), 1)
        i_set = src.index('setenv("RADV_PERFTEST", pt, 1)')
        i_dlopen = src.index("g_lib = dlopen(NVMTL_ICD_LIB, RTLD_NOW | RTLD_LOCAL)")
        self.assertLess(i_set, i_dlopen, "RADV_PERFTEST must be set before the RADV dlopen")
        # guarded by the pin and by AMD: neither Intel/NVK nor an unpinned process touches RADV_PERFTEST
        self.assertIn('nvmtl_wave_parse(getenv("NVMTL_COMPUTE_WAVE_SIZE")) == 32 && nvmtl_vk_vendor() == 0x1002', src)
        self.assertIn('if (strstr(base, "radeon"))', src)
        self.assertIn("set before RADV dlopen (compute wave32 belt-and-suspenders)", src)
        # never overwrites a value it could not extend: a refusal is logged, nothing is truncated
        self.assertIn("too long to add cswave32", src)

    def test_nn_library_gate_uses_the_interlock_with_real_amd_detection(self):
        """The NN library gate must go through nvmtl_nn_allow_process, with is_amd from the plugin's real vendor
        detection (nvmtl_vk_vendor() == 0x1002, the same test the rest of the file uses for AMD)."""
        dev = DEVICE_SRC.read_text()
        self.assertIn('#include "nvmtl_wave_size.h"', dev)
        self.assertIn("nvmtl_nn_allow_process(getenv(\"NVMTL_ALLOW_NN\"), getenv(\"NVMTL_NN_PROBE\"), getenv(\"NVMTL_COMPUTE_WAVE_SIZE\")", dev)
        self.assertIn("getprogname(), nvmtl_vk_vendor() == 0x1002, &refused_no_w32)", dev)
        # the three outcomes are each logged, once per process
        self.assertIn("ignored on AMD without NVMTL_COMPUTE_WAVE_SIZE=32 (Wave64 hangs RDNA3)", dev)
        self.assertIn("neural-network libraries allowed in %s (wave32 interlock active)", dev)
        self.assertIn("neural-network kernels hang this GPU, the framework runs them on the CPU", dev)
        # the old ad-hoc parse is gone: exactly one call site, and no bare e[0] == '1' shortcut
        self.assertEqual(dev.count("nvmtl_nn_allow_process("), 1)
        self.assertNotIn('allow = e && e[0] == \'1\'', dev)

    def test_conf_file_value_with_commas_survives_the_knob_reader(self):
        """NVMTL_ALLOW_NN=Preview,qlmanage,QuickLookUIService is set from nvrm610.conf. The conf reader trims only
        newline/CR/space/tab from the value and tracks what it set in NVMTL_CONF_SET ';' delimited, so a value with
        commas (no ';') round-trips exactly."""
        objs = (ROOT / "src/nmplugin/NVMTLObjects.m").read_text()
        m = re.search(r"static void nvmtl_conf_knobs\(void\).*?\n\}\n", objs, re.S)
        self.assertIsNotNone(m, "the conf reader must exist")
        body = m.group(0)
        # the value is the rest of the line after '=' and only whitespace is trimmed from its end: a comma survives
        self.assertIn("char *key = p, *val = eq + 1;", body)
        self.assertIn("(end[-1] == '\\n' || end[-1] == '\\r' || end[-1] == ' ' || end[-1] == '\\t')", body)
        # tracking is ';' delimited, so a comma-separated value is one token and is forgotten whole
        self.assertIn('"%s%s=%s", recn ? ";" : ""', body)
        self.assertIn('strtok_r(dup, ";", &save)', body)


if __name__ == "__main__":
    unittest.main()
