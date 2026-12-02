//
//  phx_vcn40_expected.h — VCN 4.0 register offsets and bit masks as Linux defines them, for test_phx_vcn40.cpp.
//
//  Every value below was parsed on 2026-11-28 from Linux master include/asic_reg/vcn/vcn_4_0_0_offset.h and
//  vcn_4_0_0_sh_mask.h (the headers of the IP 4.0.2 block), drivers/gpu/drm/amd/amdgpu/amdgpu_vcn.h and
//  psp_gfx_if.h, not typed by hand; the third column names the definition each value came from. The test requires
//  src/amd/phx_vcn40.h to match every row and every k* constant there to have a row.
//
#pragma once
#include <string.h>
#include "phx_vcn40.h"

using namespace phx_vcn40;

#define PHX_VCN40_REGISTER_OFFSETS(X) \
    X(kUvdStatus, 0x0143, "regUVD_STATUS") \
    X(kUvdVcpuCntl, 0x0196, "regUVD_VCPU_CNTL") \
    X(kUvdMastintEn, 0x00e1, "regUVD_MASTINT_EN") \
    X(kUvdLmiCtrl2, 0x02ae, "regUVD_LMI_CTRL2") \
    X(kUvdSoftReset, 0x0147, "regUVD_SOFT_RESET") \
    X(kUvdLmiCtrl, 0x02b0, "regUVD_LMI_CTRL") \
    X(kUvdLmiStatus, 0x02b1, "regUVD_LMI_STATUS") \
    X(kUvdMpcCntl, 0x01d4, "regUVD_MPC_CNTL") \
    X(kUvdMpcSetMuxa0, 0x01d6, "regUVD_MPC_SET_MUXA0") \
    X(kUvdMpcSetMuxb0, 0x01d8, "regUVD_MPC_SET_MUXB0") \
    X(kUvdMpcSetMux, 0x01da, "regUVD_MPC_SET_MUX") \
    X(kUvdLmiVcpuCacheBarLo, 0x0244, "regUVD_LMI_VCPU_CACHE_64BIT_BAR_LOW") \
    X(kUvdLmiVcpuCacheBarHi, 0x0245, "regUVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH") \
    X(kUvdVcpuCacheOffset0, 0x0180, "regUVD_VCPU_CACHE_OFFSET0") \
    X(kUvdVcpuCacheSize0, 0x0181, "regUVD_VCPU_CACHE_SIZE0") \
    X(kUvdLmiVcpuCache1BarLo, 0x0270, "regUVD_LMI_VCPU_CACHE1_64BIT_BAR_LOW") \
    X(kUvdLmiVcpuCache1BarHi, 0x0271, "regUVD_LMI_VCPU_CACHE1_64BIT_BAR_HIGH") \
    X(kUvdVcpuCacheOffset1, 0x0182, "regUVD_VCPU_CACHE_OFFSET1") \
    X(kUvdVcpuCacheSize1, 0x0183, "regUVD_VCPU_CACHE_SIZE1") \
    X(kUvdLmiVcpuCache2BarLo, 0x0274, "regUVD_LMI_VCPU_CACHE2_64BIT_BAR_LOW") \
    X(kUvdLmiVcpuCache2BarHi, 0x0275, "regUVD_LMI_VCPU_CACHE2_64BIT_BAR_HIGH") \
    X(kUvdVcpuCacheOffset2, 0x0184, "regUVD_VCPU_CACHE_OFFSET2") \
    X(kUvdVcpuCacheSize2, 0x0185, "regUVD_VCPU_CACHE_SIZE2") \
    X(kUvdLmiVcpuNc0BarLo, 0x0240, "regUVD_LMI_VCPU_NC0_64BIT_BAR_LOW") \
    X(kUvdLmiVcpuNc0BarHi, 0x0241, "regUVD_LMI_VCPU_NC0_64BIT_BAR_HIGH") \
    X(kUvdVcpuNoncacheOffset0, 0x0192, "regUVD_VCPU_NONCACHE_OFFSET0") \
    X(kUvdVcpuNoncacheSize0, 0x0193, "regUVD_VCPU_NONCACHE_SIZE0") \
    X(kUvdGfx8AddrConfig, 0x0041, "regUVD_GFX8_ADDR_CONFIG") \
    X(kUvdGfx10AddrConfig, 0x0042, "regUVD_GFX10_ADDR_CONFIG") \
    X(kUvdRbArbCtrl, 0x0106, "regUVD_RB_ARB_CTRL") \
    X(kUvdRbBaseLo, 0x00ea, "regUVD_RB_BASE_LO") \
    X(kUvdRbBaseHi, 0x00eb, "regUVD_RB_BASE_HI") \
    X(kUvdRbSize, 0x00ec, "regUVD_RB_SIZE") \
    X(kUvdRbRptr, 0x00ac, "regUVD_RB_RPTR") \
    X(kUvdRbWptr, 0x00ad, "regUVD_RB_WPTR") \
    X(kVcnRbEnable, 0x0085, "regVCN_RB_ENABLE") \
    X(kVcnRb1DbCtrl, 0x0072, "regVCN_RB1_DB_CTRL") \
    X(kUvdCgcCtrl, 0x00c2, "regUVD_CGC_CTRL") \
    X(kUvdCgcGate, 0x00c1, "regUVD_CGC_GATE") \
    X(kUvdSuvdCgcGate, 0x00c4, "regUVD_SUVD_CGC_GATE") \
    X(kUvdSuvdCgcCtrl, 0x00c6, "regUVD_SUVD_CGC_CTRL")

#define PHX_VCN40_MASKS(X) \
    X(kCgcGateAll, 0x160e7d, "UVD_CGC_GATE__{SYS,MPEG2,REGS,RBC,LMI_MC,LMI_UMC,MPC,LBSI,LRBBM,WCB,VCPU,MMSCH}_MASK") \
    X(kCgcCtrlModes, 0xbe7d0000, "UVD_CGC_CTRL__{SYS,MPEG2,REGS,RBC,LMI_MC,LMI_UMC,MPC,LBSI,LRBBM,WCB,VCPU,MMSCH}_MODE_MASK") \
    X(kSuvdCgcGateAll, 0x1fa9fff, "UVD_SUVD_CGC_GATE__{SRE,SIT,SMP,SCM,SDB,SRE_H264,SRE_HEVC,SIT_H264,SIT_HEVC,SCM_H264,SCM_HEVC,SDB_H264,SDB_HEVC,ENT,SIT_HEVC_DEC,SITE,SRE_VP9,SCM_VP9,SIT_VP9_DEC,SDB_VP9,IME_HEVC}_MASK") \
    X(kSuvdCgcCtrlModes, 0x39f, "UVD_SUVD_CGC_CTRL__{SRE,SIT,SMP,SCM,SDB,ENT,IME,SITE}_MODE_MASK") \
    X(kLmiStatusCleanAll, 0xf, "UVD_LMI_STATUS__{VCPU_LMI_WRITE_CLEAN,READ_CLEAN,WRITE_CLEAN,WRITE_CLEAN_RAW}_MASK") \
    X(kLmiStatusUmcClean, 0x240, "UVD_LMI_STATUS__{UMC_READ_CLEAN_RAW,UMC_WRITE_CLEAN_RAW}_MASK") \
    X(kStatusVcpuReport, 0xfe, "UVD_STATUS__VCPU_REPORT_MASK") \
    X(kVcpuCntlClkEn, 0x200, "UVD_VCPU_CNTL__CLK_EN_MASK") \
    X(kVcpuCntlBlkRst, 0x10000000, "UVD_VCPU_CNTL__BLK_RST_MASK") \
    X(kMastintEnVcpuEn, 0x2, "UVD_MASTINT_EN__VCPU_EN_MASK") \
    X(kLmiCtrl2StallArbUmc, 0x100, "UVD_LMI_CTRL2__STALL_ARB_UMC_MASK") \
    X(kSoftResetLmi, 0x4, "UVD_SOFT_RESET__LMI_SOFT_RESET_MASK") \
    X(kSoftResetLmiUmc, 0x2000, "UVD_SOFT_RESET__LMI_UMC_SOFT_RESET_MASK") \
    X(kLmiCtrlWriteCleanTimerEn, 0x100, "UVD_LMI_CTRL__WRITE_CLEAN_TIMER_EN_MASK") \
    X(kLmiCtrlMaskMcUrgent, 0x1000, "UVD_LMI_CTRL__MASK_MC_URGENT_MASK") \
    X(kLmiCtrlDataCoherencyEn, 0x2000, "UVD_LMI_CTRL__DATA_COHERENCY_EN_MASK") \
    X(kLmiCtrlVcpuDataCoherencyEn, 0x200000, "UVD_LMI_CTRL__VCPU_DATA_COHERENCY_EN_MASK") \
    X(kMpcCntlReplacementMode, 0x38, "UVD_MPC_CNTL__REPLACEMENT_MODE_MASK") \
    X(kRbArbCtrlVcpuDis, 0x8, "UVD_RB_ARB_CTRL__VCPU_DIS_MASK") \
    X(kRbEnableRbEn, 0x1, "VCN_RB_ENABLE__RB_EN_MASK") \
    X(kRb1DbCtrlEn, 0x40000000, "VCN_RB1_DB_CTRL__EN_MASK") \
    X(kRb1DbCtrlOffsetMask, 0xffffffc, "VCN_RB1_DB_CTRL__OFFSET_MASK") \
    X(kCgcCtrlDynClockMode, 0x1, "UVD_CGC_CTRL__DYN_CLOCK_MODE_MASK") \
    X(kCgcCtrlClkGateDlyShift, 0x2, "UVD_CGC_CTRL__CLK_GATE_DLY_TIMER__SHIFT") \
    X(kCgcCtrlClkOffDelayShift, 0x6, "UVD_CGC_CTRL__CLK_OFF_DELAY__SHIFT") \
    X(kStatusVcpuBooted, 0x2, "1 << UVD_STATUS__VCPU_REPORT__SHIFT") \
    X(kStatusVcpuBusyReport, 0x4, "2 << UVD_STATUS__VCPU_REPORT__SHIFT")

// Sizes and identities: amdgpu_vcn.h, the 4.0 shared structure, psp_gfx_if.h, and this GPU's IP discovery bases.
#define PHX_VCN40_LAYOUT(X) \
    X(kSeg0, 0x7800, "ip_discovery.txt: VCN inst 0 v4.0.2 base[0]") \
    X(kSeg1, 0x7e00, "ip_discovery.txt: VCN inst 0 v4.0.2 base[1]") \
    X(kPspFwTypeVcn, 13, "psp_gfx_if.h GFX_FW_TYPE_VCN") \
    X(kStackBytes, 128 * 1024, "amdgpu_vcn.h AMDGPU_VCN_STACK_SIZE") \
    X(kContextBytes, 512 * 1024, "amdgpu_vcn.h AMDGPU_VCN_CONTEXT_SIZE") \
    X(kFwSharedBytes, 4096, "AMDGPU_GPU_PAGE_ALIGN(sizeof(amdgpu_vcn4_fw_shared))") \
    X(kPageSize, 4096, "AMDGPU_GPU_PAGE_SIZE") \
    X(kMaxFwBytes, 16 << 20, "PhxNativeABI.h PHX_VRAM_FWBUF_SIZE: the largest payload staged for LOAD_IP_FW")

// The shifts vcn_v4_0_3_start() relies on when it composes the mux, replacement-mode and status values.
#define PHX_VCN40_SHIFTS(X) \
    X(muxVar1, 6, "UVD_MPC_SET_MUXA0__VARA_1__SHIFT") \
    X(muxVar2, 12, "UVD_MPC_SET_MUXA0__VARA_2__SHIFT") \
    X(muxVar3, 18, "UVD_MPC_SET_MUXA0__VARA_3__SHIFT") \
    X(muxVar4, 24, "UVD_MPC_SET_MUXA0__VARA_4__SHIFT") \
    X(muxVarB1, 6, "UVD_MPC_SET_MUXB0__VARB_1__SHIFT") \
    X(muxVarB2, 12, "UVD_MPC_SET_MUXB0__VARB_2__SHIFT") \
    X(muxVarB3, 18, "UVD_MPC_SET_MUXB0__VARB_3__SHIFT") \
    X(muxVarB4, 24, "UVD_MPC_SET_MUXB0__VARB_4__SHIFT") \
    X(muxSet1, 3, "UVD_MPC_SET_MUX__SET_1__SHIFT") \
    X(muxSet2, 6, "UVD_MPC_SET_MUX__SET_2__SHIFT") \
    X(replShift, 3, "UVD_MPC_CNTL__REPLACEMENT_MODE__SHIFT") \
    X(vcpuReportShift, 1, "UVD_STATUS__VCPU_REPORT__SHIFT")

