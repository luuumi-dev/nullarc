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

#endif
