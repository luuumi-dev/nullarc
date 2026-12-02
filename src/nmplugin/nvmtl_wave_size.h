/* nvmtl_wave_size.h - compute wave size (subgroup size) pinning for nvmtl_vk.c. Pure logic, no Vulkan types.
 *
 * Why: Metal sizes its simdgroup_* machinery (thread_execution_width arrays, simd_shuffle, simdgroup_matrix)
 * by the subgroup width, and this plugin reports threadExecutionWidth = 32. RADV/ACO on gfx1103 chooses
 * wave64 for a compute kernel unless the pipeline asks for wave32, so a kernel written for a 32-wide
 * subgroup is compiled for a 64-wide one. With VK_EXT_subgroup_size_control (core 1.3) a compute pipeline
 * can require wave32.
 *
 * Vulkan validity for VkPipelineShaderStageCreateInfo + VkPipelineShaderStageRequiredSubgroupSizeCreateInfo
 * (compute stage), all of which must hold before a request is sent:
 *   - the subgroupSizeControl feature is enabled;
 *   - minSubgroupSize <= size <= maxSubgroupSize;
 *   - size >= the local size x, OR the stage flag REQUIRE_FULL_SUBGROUPS is set and the computeFullSubgroups
 *     feature is enabled and size divides the local size x.
 * A request that fails any rule is not sent: the pipeline is built unpinned, exactly as before. This RADV does not
 * itself reject a request that breaks the local-size rule (measured under the mock: a plain wave32 request at
 * 64 x 1 x 1 compiles), so the rules here are what keeps the plugin inside the specification, not a workaround
 * for a driver refusal.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#ifndef NVMTL_WAVE_SIZE_H
#define NVMTL_WAVE_SIZE_H

#include <stdint.h>
#include <string.h>

typedef struct {
    uint32_t want;        /* 0 = auto (no pin, the driver chooses), 32 or 64 = required subgroup size */
    uint32_t min;         /* VkPhysicalDeviceSubgroupSizeControlProperties::minSubgroupSize (0 = not queried) */
    uint32_t max;         /* ...::maxSubgroupSize */
    int      control;     /* subgroupSizeControl feature supported and enabled */
    int      full;        /* computeFullSubgroups feature supported and enabled */
} nvmtl_wave;

/* What the device supports for a required subgroup size, from the queried limits and features. */
static inline int nvmtl_wave_supported(const nvmtl_wave *w, uint32_t size)
{
    return w->control && w->min && size >= w->min && size <= w->max;
}

/* Decide the pin for one local size. Returns 1 and fills size/full when a required subgroup size should be
   sent, 0 when the pipeline must be built unpinned. `lin` is the linearize flag the variant passes as
   SpecConstant 3: a linearized threadgroup is dispatched as (x*y*z) x 1 x 1, so x is the invocation count. */
static inline int nvmtl_wave_pin(const nvmtl_wave *w, const uint32_t l[3], int lin, uint32_t *size, int *full)
{
    if (!w->want || !nvmtl_wave_supported(w, w->want)) return 0;
    const uint32_t x = lin ? l[0] * l[1] * l[2] : l[0];
    if (!x) return 0;
    if (x <= w->want) { *size = w->want; *full = 0; return 1; }        /* size >= local x: plain request */
    /* size < local x: only legal as full subgroups, and x must be a whole number of subgroups */
    if (w->full && x % w->want == 0) { *size = w->want; *full = 1; return 1; }
    return 0;
}

/* Parse NVMTL_COMPUTE_WAVE_SIZE: "auto" (or unset / anything else) = 0, "32" = 32, "64" = 64. */
static inline uint32_t nvmtl_wave_parse(const char *s)
{
    if (!s) return 0;
    if (!strcmp(s, "32")) return 32;
    if (!strcmp(s, "64")) return 64;
    return 0;
}

/* ---- belt-and-suspenders for the W32 pin: RADV_PERFTEST=cswave32 ----
 *
 * The Vulkan pin (requiredSubgroupSize) is only valid for a threadgroup that is a whole number of subgroups, so a
 * threadgroup of 48 or 80 x 1 x 1 is built UNPINNED (see nvmtl_wave_pin), and RADV/ACO then picks wave64 for it on
 * gfx1103. RADV's cswave32 perftest option makes ACO compile EVERY compute shader for wave32 instead, whatever the
 * threadgroup and whether or not a pin was asked for. It is read once, when the driver initializes, so it must be in
 * the environment before the driver is dlopen'ed. */

/* Build the RADV_PERFTEST value that contains the exact token cswave32, into out (out_sz bytes incl. the NUL).
 * NULL or empty -> "cswave32"; already contains the exact token -> unchanged; otherwise the token is appended after a
 * comma, with any trailing commas of the existing value trimmed first ("gpl,," -> "gpl,cswave32"). Tokens are compared
 * whole (delimited by commas or the ends of the string): "mycswave32" and "cswave32_extra" do not count.
 * Returns 1 on success, 0 when out is too small - the output buffer is then left alone, nothing is truncated. */
static inline int nvmtl_radv_perftest_with_cswave32(const char *existing, char *out, size_t out_sz)
{
    char cur[256];
    if (!existing || !*existing) cur[0] = 0;
    else {
        const size_t n = strlen(existing);
        if (n >= sizeof cur) return 0;                     /* not a value this plugin wrote: leave it alone */
        memcpy(cur, existing, n + 1);
        size_t end = n;                                    /* trim trailing commas (and the spaces around them) */
        while (end && (cur[end - 1] == ',' || cur[end - 1] == ' ' || cur[end - 1] == '\t')) end--;
        cur[end] = 0;                                      /* a value of only commas becomes empty: the token alone */
    }
    /* is the exact token already there? (then the value is returned as trimmed, nothing is added) */
    for (const char *p = cur; *p; ) {
        const char *q = strchr(p, ','); const size_t len = q ? (size_t)(q - p) : strlen(p);
        if (len == sizeof "cswave32" - 1 && !memcmp(p, "cswave32", sizeof "cswave32" - 1)) { if (strlen(cur) + 1 > out_sz) return 0; strcpy(out, cur); return 1; }
        if (!q) break; p = q + 1;
    }
    const size_t need = strlen(cur) + (cur[0] ? 1 : 0) + (sizeof "cswave32" - 1) + 1;   /* token, a comma when joining, the NUL */
    if (need > out_sz) return 0;
    if (cur[0]) { strcpy(out, cur); strcat(out, ","); }
    else out[0] = 0;
    strcat(out, "cswave32");
    return 1;
}

/* ---- who may run the neural-network libraries ----
 *
 * Apple's neural-network kernels (Espresso, MPSNeuralNetwork) used to hang this GPU, so their libraries are refused by
 * default and the frameworks fall back to the CPU. They run safely only when every compute kernel is wave32, so on
 * AMD the two knobs that let them through are honoured only under the W32 pin. The decision is pure logic, made once
 * per process, and lives here so it can be tested under ASan/UBSan with no device.
 *
 * allow_env is NVMTL_ALLOW_NN: "1" lets every process through, or a comma-separated list of process names
 * ("Preview,qlmanage,QuickLookUIService") lets through a process whose progname is exactly one of them (an exact
 * token match, never a substring, with optional spaces/tabs around the tokens). probe_env is NVMTL_NN_PROBE: a value
 * starting with '1' lets them through for ONE process only, nnprobe. wave_env is NVMTL_COMPUTE_WAVE_SIZE.
 *
 * Returns 1 when the libraries may be loaded, 0 when they are refused. When they are asked for but refused because the
 * GPU is AMD and the wave size is not 32, *refused_no_w32 is set to 1 (it is cleared on entry when non-NULL). */
static inline int nvmtl_nn_allow_process(const char *allow_env, const char *probe_env, const char *wave_env, const char *progname, int is_amd, int *refused_no_w32)
{
    if (refused_no_w32) *refused_no_w32 = 0;
    int requested = 0;
    if (allow_env && !strcmp(allow_env, "1")) requested = 1;
    if (!requested && allow_env) {
        char list[256];
        if (strlen(allow_env) < sizeof list) {
            strcpy(list, allow_env);
            for (char *tok = strtok(list, ","); tok && !requested; tok = strtok(NULL, ",")) {
                while (*tok == ' ' || *tok == '\t') tok++;
                char *end = tok + strlen(tok);
                while (end > tok && (end[-1] == ' ' || end[-1] == '\t')) end--;
                *end = 0;
                if (progname && !strcmp(tok, progname)) requested = 1;
            }
        }
    }
    if (!requested && probe_env && probe_env[0] == '1' && progname && !strcmp(progname, "nnprobe")) requested = 1;
    if (!requested) return 0;
    /* HARD SAFETY INTERLOCK: on AMD the NN libraries are wave32 only. Wave64 hangs RDNA3 (the 2026-10-21 and
       2026-10-22 WindowServer hangs), so a request without the W32 pin is refused here, whatever asked for it. */
    if (is_amd && nvmtl_wave_parse(wave_env) != 32) { if (refused_no_w32) *refused_no_w32 = 1; return 0; }
    return 1;
}

#endif
