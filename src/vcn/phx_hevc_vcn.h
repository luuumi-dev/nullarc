//
//  phx_hevc_vcn.h — maps parsed HEVC (H.265) pictures onto Mesa/VCN 4.0.x MessageHevc + HevcIts
//  scaling tables, computes conformance crop rects, and computes linear NV12 / P010 surfaces.
//
//  Reference: Mesa src/amd/vulkan/radv_video.c (get_h265_param), src/amd/common/ac_vcn_dec.c
//  (build_hevc_msg, ac_vcn_dec_dpb_alignment), and ITU-T H.265 (7.4.3.2.1, 7.4.5). Pure CPU.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../amd/phx_vcn_msg.h"
#include "phx_h264_vcn.h"
#include "phx_hevc_parser.h"
#include "phx_vcn_session.h"

namespace phx_vcn {

enum class HevcOutputFormat : uint32_t {
    Nv12,   // 8-bit 4:2:0 semi-planar (or 10-to-8 random dithering for Main10)
    P010,   // 10-bit MSB-aligned 4:2:0 semi-planar (16 bits per sample)
};

// Computes the display crop rectangle of a 4:2:0 HEVC SPS (ITU-T H.265 7.4.3.2.1).
// Returns false on invalid or out-of-bounds crop offsets.
bool computeHevcCropRect(const HevcSps &sps, CropRect &out);

// VCN 4.0.2 DPB height alignment matching Mesa ac_vcn_dec_dpb_alignment:
// 32 for 8-bit Main (or width <= 32), 64 for 10-bit Main10.
uint32_t hevcDpbAlignment(const HevcSps &sps);

// Total byte size (256-byte aligned) of a linear P010 surface for VCN 4.0.x (2 bytes/sample).
// Pitch is 256-byte aligned; height is aligned to `dpbAlignment` (default 64 for 10-bit HEVC).
uint64_t linearP010SurfaceBytes(uint32_t width, uint32_t height, uint32_t dpbAlignment = 64);

// Fills a linear P010 Surface descriptor at GPU VA `baseVa` (must be non-zero and 256-byte aligned).
Surface makeLinearP010Surface(uint64_t baseVa, uint32_t width, uint32_t height, uint32_t dpbAlignment = 64);

// Derives the effective HEVC scaling lists (PPS > SPS > H.265 defaults when scaling_list_enabled_flag
// is set; otherwise flat-16 defaults) matching Mesa vk_video_derive_h265_scaling_list + build_hevc_msg.
void deriveHevcScalingLists(const HevcSps &sps, const HevcPps &pps,
                            phx_vcn_msg::HevcIts &itsOut,
                            uint8_t dcCoef16x16Out[6], uint8_t dcCoef32x32Out[2]);

// Builds `MessageHevc`, `HevcIts`, and TIER2 `dpbArraySize` from a completed HevcPicture.
// Leaves `msg` and `its` zero-initialized on failure.
bool buildHevcMessage(const HevcPicture &pic, phx_vcn_msg::MessageHevc &msg,
                      phx_vcn_msg::HevcIts &its, uint32_t &dpbArraySizeOut,
                      HevcOutputFormat outputFormat = HevcOutputFormat::Nv12);

} // namespace phx_vcn
