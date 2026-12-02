//
//  phx_h264_vcn.h — maps parsed H.264 pictures onto Mesa/VCN 4.0.x AVC decode messages,
//  derives the raster-order IT scaling tables, and computes linear NV12 surface geometry.
//
//  Reference: Mesa src/amd/vulkan/radv_video.c (get_h264_param, update_h264_scaling),
//  src/amd/common/ac_vcn_dec.c (build_avc_msg, ac_vcn_dec_dpb_alignment), and ISO/IEC 14496-10
//  (7.4.2.1.1, 7.4.2.2, 8.5.6). Pure CPU; touches no hardware or kext.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../amd/phx_vcn_msg.h"
#include "phx_h264_parser.h"
#include "phx_vcn_session.h"

namespace phx_vcn {

struct CropRect {
    uint32_t left = 0;
    uint32_t top = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

// Computes the display crop rectangle of a 4:2:0 H.264 SPS (ISO/IEC 14496-10 7.4.2.1.1).
// Returns false on invalid or out-of-bounds crop offsets.
bool computeH264CropRect(const H264Sps &sps, CropRect &out);

// Total byte size (256-byte aligned) of a linear NV12 surface for VCN 4.0.x (ADDR_SW_LINEAR = 0).
// Pitch is 256-byte aligned; height is aligned to `dpbAlignment` (default 32 for VCN 4.0.2 AVC).
// Returns 0 on invalid geometry or overflow.
uint64_t linearNv12SurfaceBytes(uint32_t width, uint32_t height, uint32_t dpbAlignment = 32);

// Fills a linear NV12 Surface descriptor at GPU VA `baseVa` (must be non-zero and 256-byte aligned).
// Returns an empty Surface (lumaVa == 0) on invalid input.
Surface makeLinearNv12Surface(uint64_t baseVa, uint32_t width, uint32_t height, uint32_t dpbAlignment = 32);

// Derives the effective H.264 scaling matrices from SPS and PPS and converts them from bitstream
// zigzag order to raster order (Mesa vk_video_derive_h264_scaling_list + update_h264_scaling).
void deriveH264ScalingLists(const H264Sps &sps, const H264Pps &pps,
                            uint8_t out4x4[6][16], uint8_t out8x8[2][64]);

// Builds `MessageAvc`, `AvcIts`, and the TIER2 `dpbArraySize` from a completed H264Picture.
// Leaves `msg` and `its` zero-initialized on failure.
bool buildAvcMessage(const H264Picture &pic, phx_vcn_msg::MessageAvc &msg,
                     phx_vcn_msg::AvcIts &its, uint32_t &dpbArraySizeOut);

} // namespace phx_vcn
