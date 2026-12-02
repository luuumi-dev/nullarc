//
//  phx_vcn40.h — VCN 4.0.x (Phoenix VCN 4.0.2) unified-queue register constants and memory-window validation
//  for the Radeon 780M. Pure C++17 freestanding data + helpers; nothing here touches hardware.
//
//  Register offsets and bit masks follow Linux include/asic_reg/vcn/vcn_4_0_0_offset.h and
//  vcn_4_0_0_sh_mask.h. IP 4.0.2 binds to vcn_v4_0_ip_block, implemented by
//  drivers/gpu/drm/amd/amdgpu/vcn_v4_0_3.c, which includes the vcn_4_0_3 headers; the 4.0.0 and 4.0.3 headers
//  were compared on 2026-11-28 and agree on every register and mask named below. (They are not identical in
//  general: VCN_RRMT_CNTL exists only in the 4.0.3 header, so it is deliberately absent here.)
//
//  Sizes follow drivers/gpu/drm/amd/amdgpu/amdgpu_vcn.h.
//
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace phx_vcn40 {

// IP discovery (hardware/dumps/firebat_u6c/ip_discovery.txt): VCN inst 0 v4.0.2, bases 0x7800 0x7e00.
// Every register below has BASE_IDX 1, so its absolute MMIO dword is kSeg1 + offset.
constexpr uint32_t kSeg0 = 0x7800;
constexpr uint32_t kSeg1 = 0x7e00;

constexpr uint32_t kUvdStatus              = 0x0143;
constexpr uint32_t kUvdVcpuCntl            = 0x0196;
constexpr uint32_t kUvdMastintEn           = 0x00e1;
constexpr uint32_t kUvdLmiCtrl2            = 0x02ae;
constexpr uint32_t kUvdSoftReset           = 0x0147;
constexpr uint32_t kUvdLmiCtrl             = 0x02b0;
constexpr uint32_t kUvdLmiStatus           = 0x02b1;
constexpr uint32_t kUvdMpcCntl             = 0x01d4;
constexpr uint32_t kUvdMpcSetMuxa0         = 0x01d6;
constexpr uint32_t kUvdMpcSetMuxb0         = 0x01d8;
constexpr uint32_t kUvdMpcSetMux           = 0x01da;
constexpr uint32_t kUvdLmiVcpuCacheBarLo   = 0x0244;
constexpr uint32_t kUvdLmiVcpuCacheBarHi   = 0x0245;
constexpr uint32_t kUvdVcpuCacheOffset0    = 0x0180;
constexpr uint32_t kUvdVcpuCacheSize0      = 0x0181;
constexpr uint32_t kUvdLmiVcpuCache1BarLo  = 0x0270;
constexpr uint32_t kUvdLmiVcpuCache1BarHi  = 0x0271;
constexpr uint32_t kUvdVcpuCacheOffset1    = 0x0182;
constexpr uint32_t kUvdVcpuCacheSize1      = 0x0183;
constexpr uint32_t kUvdLmiVcpuCache2BarLo  = 0x0274;
constexpr uint32_t kUvdLmiVcpuCache2BarHi  = 0x0275;
constexpr uint32_t kUvdVcpuCacheOffset2    = 0x0184;
constexpr uint32_t kUvdVcpuCacheSize2      = 0x0185;
constexpr uint32_t kUvdLmiVcpuNc0BarLo     = 0x0240;
constexpr uint32_t kUvdLmiVcpuNc0BarHi     = 0x0241;
constexpr uint32_t kUvdVcpuNoncacheOffset0 = 0x0192;
constexpr uint32_t kUvdVcpuNoncacheSize0   = 0x0193;
constexpr uint32_t kUvdGfx8AddrConfig      = 0x0041;
constexpr uint32_t kUvdGfx10AddrConfig     = 0x0042;
constexpr uint32_t kUvdRbArbCtrl           = 0x0106;
constexpr uint32_t kUvdRbBaseLo            = 0x00ea;
constexpr uint32_t kUvdRbBaseHi            = 0x00eb;
constexpr uint32_t kUvdRbSize              = 0x00ec;
constexpr uint32_t kUvdRbRptr              = 0x00ac;
constexpr uint32_t kUvdRbWptr              = 0x00ad;
constexpr uint32_t kVcnRbEnable            = 0x0085;
constexpr uint32_t kVcnRb1DbCtrl           = 0x0072;
constexpr uint32_t kUvdCgcCtrl             = 0x00c2;
constexpr uint32_t kUvdCgcGate             = 0x00c1;
constexpr uint32_t kUvdSuvdCgcGate         = 0x00c4;
constexpr uint32_t kUvdSuvdCgcCtrl         = 0x00c6;

constexpr uint32_t kStatusVcpuReport       = 0x000000FE;
constexpr uint32_t kStatusVcpuBooted       = 0x00000002;   // status & 2: the VCPU is up (VCPU_REPORT == 1)
constexpr uint32_t kStatusVcpuBusyReport  = 0x00000004;   // 2 << VCPU_REPORT_SHIFT: cleared after boot
constexpr uint32_t kVcpuCntlClkEn          = 0x00000200;
constexpr uint32_t kVcpuCntlBlkRst         = 0x10000000;
constexpr uint32_t kMastintEnVcpuEn        = 0x00000002;
constexpr uint32_t kLmiCtrl2StallArbUmc    = 0x00000100;
constexpr uint32_t kSoftResetLmi           = 0x00000004;
constexpr uint32_t kSoftResetLmiUmc        = 0x00002000;
constexpr uint32_t kLmiCtrlWriteCleanTimerEn    = 0x00000100;
constexpr uint32_t kLmiCtrlMaskMcUrgent         = 0x00001000;
constexpr uint32_t kLmiCtrlDataCoherencyEn      = 0x00002000;
constexpr uint32_t kLmiCtrlVcpuDataCoherencyEn  = 0x00200000;
constexpr uint32_t kMpcCntlReplacementMode  = 0x00000038;
constexpr uint32_t kRbArbCtrlVcpuDis       = 0x00000008;
constexpr uint32_t kRbEnableRbEn           = 0x00000001;
constexpr uint32_t kRb1DbCtrlEn            = 0x40000000;
constexpr uint32_t kRb1DbCtrlOffsetMask    = 0x0FFFFFFC;
constexpr uint32_t kCgcCtrlDynClockMode    = 0x00000001;
constexpr uint32_t kCgcCtrlClkGateDlyShift = 2;
constexpr uint32_t kCgcCtrlClkOffDelayShift = 6;

// UVD_CGC_GATE: SYS MPEG2 REGS RBC LMI_MC LMI_UMC MPC LBSI LRBBM WCB VCPU MMSCH
constexpr uint32_t kCgcGateAll = 0x00000001u | 0x00000004u | 0x00000008u | 0x00000010u | 0x00000020u |
                                 0x00000040u | 0x00000200u | 0x00000400u | 0x00000800u | 0x00020000u |
                                 0x00040000u | 0x00100000u;
// UVD_CGC_CTRL mode bits: SYS MPEG2 REGS RBC LMI_MC LMI_UMC MPC LBSI LRBBM WCB VCPU MMSCH
constexpr uint32_t kCgcCtrlModes = 0x00010000u | 0x00040000u | 0x00080000u | 0x00100000u | 0x00200000u |
                                   0x00400000u | 0x02000000u | 0x04000000u | 0x08000000u | 0x10000000u |
                                   0x20000000u | 0x80000000u;
// UVD_SUVD_CGC_GATE: SRE SIT SMP SCM SDB SRE_H264 SRE_HEVC SIT_H264 SIT_HEVC SCM_H264 SCM_HEVC SDB_H264 SDB_HEVC
//                    ENT SIT_HEVC_DEC SITE SRE_VP9 SCM_VP9 SIT_VP9_DEC SDB_VP9 IME_HEVC
constexpr uint32_t kSuvdCgcGateAll = 0x00000001u | 0x00000002u | 0x00000004u | 0x00000008u | 0x00000010u |
                                     0x00000020u | 0x00000040u | 0x00000080u | 0x00000100u | 0x00000200u |
                                     0x00000400u | 0x00000800u | 0x00001000u | 0x00008000u | 0x00020000u |
                                     0x00080000u | 0x00100000u | 0x00200000u | 0x00400000u | 0x00800000u |
                                     0x01000000u;
constexpr uint32_t kSuvdCgcCtrlModes = 0x00000001u | 0x00000002u | 0x00000004u | 0x00000008u | 0x00000010u |
                                       0x00000080u | 0x00000100u | 0x00000200u;
// UVD_LMI_STATUS: VCPU_LMI_WRITE_CLEAN READ_CLEAN WRITE_CLEAN WRITE_CLEAN_RAW
constexpr uint32_t kLmiStatusCleanAll = 0x00000008u | 0x00000001u | 0x00000002u | 0x00000004u;
// UVD_LMI_STATUS: UMC_READ_CLEAN_RAW UMC_WRITE_CLEAN_RAW
constexpr uint32_t kLmiStatusUmcClean = 0x00000200u | 0x00000040u;

constexpr uint32_t kPspFwTypeVcn  = 13;            // psp_gfx_if.h GFX_FW_TYPE_VCN
constexpr uint32_t kStackBytes    = 128 * 1024;    // AMDGPU_VCN_STACK_SIZE
constexpr uint32_t kContextBytes  = 512 * 1024;    // AMDGPU_VCN_CONTEXT_SIZE
constexpr uint32_t kFwSharedBytes = 4096;          // AMDGPU_GPU_PAGE_ALIGN(sizeof(amdgpu_vcn4_fw_shared))
constexpr uint32_t kPageSize      = 4096;
constexpr uint32_t kMaxFwBytes    = 16u << 20;   // one IP firmware payload; the staging buffer is this size

constexpr uint32_t reg1(uint32_t offset) { return kSeg1 + offset; }

// AMDGPU_GPU_PAGE_ALIGN(ucode_size_bytes + 8), as vcn_v4_0_3_mc_resume computes UVD_VCPU_CACHE_SIZE0.
// 0 for an empty or implausibly large payload (larger than anything the PSP is handed for one block).
inline uint32_t fwCacheBytes(uint32_t payloadBytes) {
    if (!payloadBytes || payloadBytes > kMaxFwBytes)
        return 0;
    return (payloadBytes + 8 + kPageSize - 1) & ~(kPageSize - 1);
}

// A window [mc, mc + bytes) inside [base, base + size), 4 KiB aligned.
inline bool windowValid(uint64_t base, uint64_t size, uint64_t mc, uint64_t bytes) {
    return size != 0 && bytes != 0 && (mc & (kPageSize - 1)) == 0 && mc >= base && mc - base <= size &&
           mc - base <= size - bytes;
}

// True when [a, a + ab) and [b, b + bb) share a byte.
inline bool windowsOverlap(uint64_t a, uint64_t ab, uint64_t b, uint64_t bb) {
    return a < b + bb && b < a + ab;
}

// ---- Complete list of the constants above (each one is checked against Linux by test_phx_vcn40.cpp) ----
#define PHX_VCN40_CONSTANTS(X) X(kSeg0) X(kSeg1) X(kUvdStatus) X(kUvdVcpuCntl) X(kUvdMastintEn) X(kUvdLmiCtrl2) X(kUvdSoftReset) X(kUvdLmiCtrl) X(kUvdLmiStatus) X(kUvdMpcCntl) X(kUvdMpcSetMuxa0) X(kUvdMpcSetMuxb0) X(kUvdMpcSetMux) X(kUvdLmiVcpuCacheBarLo) X(kUvdLmiVcpuCacheBarHi) X(kUvdVcpuCacheOffset0) X(kUvdVcpuCacheSize0) X(kUvdLmiVcpuCache1BarLo) X(kUvdLmiVcpuCache1BarHi) X(kUvdVcpuCacheOffset1) X(kUvdVcpuCacheSize1) X(kUvdLmiVcpuCache2BarLo) X(kUvdLmiVcpuCache2BarHi) X(kUvdVcpuCacheOffset2) X(kUvdVcpuCacheSize2) X(kUvdLmiVcpuNc0BarLo) X(kUvdLmiVcpuNc0BarHi) X(kUvdVcpuNoncacheOffset0) X(kUvdVcpuNoncacheSize0) X(kUvdGfx8AddrConfig) X(kUvdGfx10AddrConfig) X(kUvdRbArbCtrl) X(kUvdRbBaseLo) X(kUvdRbBaseHi) X(kUvdRbSize) X(kUvdRbRptr) X(kUvdRbWptr) X(kVcnRbEnable) X(kVcnRb1DbCtrl) X(kUvdCgcCtrl) X(kUvdCgcGate) X(kUvdSuvdCgcGate) X(kUvdSuvdCgcCtrl) X(kStatusVcpuReport) X(kStatusVcpuBooted) X(kStatusVcpuBusyReport) X(kVcpuCntlClkEn) X(kVcpuCntlBlkRst) X(kMastintEnVcpuEn) X(kLmiCtrl2StallArbUmc) X(kSoftResetLmi) X(kSoftResetLmiUmc) X(kLmiCtrlWriteCleanTimerEn) X(kLmiCtrlMaskMcUrgent) X(kLmiCtrlDataCoherencyEn) X(kLmiCtrlVcpuDataCoherencyEn) X(kMpcCntlReplacementMode) X(kRbArbCtrlVcpuDis) X(kRbEnableRbEn) X(kRb1DbCtrlEn) X(kRb1DbCtrlOffsetMask) X(kCgcCtrlDynClockMode) X(kCgcCtrlClkGateDlyShift) X(kCgcCtrlClkOffDelayShift) X(kCgcGateAll) X(kCgcCtrlModes) X(kSuvdCgcGateAll) X(kSuvdCgcCtrlModes) X(kLmiStatusCleanAll) X(kLmiStatusUmcClean) X(kPspFwTypeVcn) X(kStackBytes) X(kContextBytes) X(kFwSharedBytes) X(kPageSize) X(kMaxFwBytes)

// ---- Plan steps ---------------------------------------------------------------------------
// A plan is data. The caller executes it in order and must refuse it unless the builder returned true.
//   Write:     reg = a
//   Rmw:       reg = (reg & ~a) | b                    (Linux WREG32_P / RMW of a read value)
//   Poll:      wait until (reg & a) == b, at most timeoutUs; give up otherwise
//   Stall:     wait until (reg & a) == 0, at most timeoutUs (Linux SOC15_WAIT_ON_RREG ... 0, 0xFFFFFFFF)
//   WaitAll:   wait until (reg & a) == a, at most timeoutUs (Linux SOC15_WAIT_ON_RREG ... mask, mask)
//   Clear:     reg = 0
enum class Op : uint8_t { Write, Rmw, Poll, Stall, WaitAll, Clear };

struct Step {
    Op op;
    uint32_t reg;          // absolute MMIO dword index
    uint32_t a, b;
    uint32_t timeoutUs;
};

// Runtime addresses of one VCN instance (MC space). All windows must lie inside VRAM and not overlap.
struct BootInput {
    uint64_t vramBase, vramSize;
    uint64_t fwTmrMc;      // the address LOAD_IP_FW answered with
    uint64_t stackMc;      // kStackBytes
    uint64_t contextMc;    // kContextBytes
    uint64_t fwSharedMc;   // kFwSharedBytes
    uint64_t ringMc;       // ringDw dwords
    uint32_t ringDw;       // power of two, 64..65536 dwords
    uint32_t fwBytes;      // payload size given to the PSP
    uint32_t gbAddrConfig;
};

struct BootPlan {
    Step steps[48];
    uint32_t count;
    uint32_t fwCacheBytes;    // value written to UVD_VCPU_CACHE_SIZE0
    uint32_t vcpuPoll;        // step index of the VCPU boot poll
};
constexpr uint32_t kBootPlanSteps = sizeof(BootPlan::steps) / sizeof(Step);

// Validates the input alone; false leaves nothing to execute.
inline bool bootInputValid(const BootInput &in, uint32_t &fwCache) {
    fwCache = fwCacheBytes(in.fwBytes);
    if (!fwCache || in.vramSize == 0)
        return false;
    const uint64_t ringBytes = static_cast<uint64_t>(in.ringDw) * 4;
    if (in.ringDw < 64 || in.ringDw > 65536 || (in.ringDw & (in.ringDw - 1)))
        return false;
    const uint64_t base = in.vramBase, size = in.vramSize;
    if (!windowValid(base, size, in.fwTmrMc, fwCache) || !windowValid(base, size, in.stackMc, kStackBytes) ||
        !windowValid(base, size, in.contextMc, kContextBytes) || !windowValid(base, size, in.fwSharedMc, kFwSharedBytes) ||
        !windowValid(base, size, in.ringMc, ringBytes))
        return false;
    // The firmware window sits in the PSP's TMR, which the driver never writes; the four driver-owned windows
    // must not overlap each other (the TMR may not overlap them either, as far as the caller told us).
    if (windowsOverlap(in.stackMc, kStackBytes, in.contextMc, kContextBytes) ||
        windowsOverlap(in.stackMc, kStackBytes, in.fwSharedMc, kFwSharedBytes) ||
        windowsOverlap(in.stackMc, kStackBytes, in.ringMc, ringBytes) ||
        windowsOverlap(in.contextMc, kContextBytes, in.fwSharedMc, kFwSharedBytes) ||
        windowsOverlap(in.contextMc, kContextBytes, in.ringMc, ringBytes) ||
        windowsOverlap(in.fwSharedMc, kFwSharedBytes, in.ringMc, ringBytes))
        return false;
    return true;
}

// Linux vcn_v4_0_3_start(), the branch without DPG (AMD_PG_SUPPORT_VCN_DPG off), in its order.
//   UVD_STATUS |= UVD_STATUS__UVD_BUSY is a no-op on this generation: the 4.0 headers define no UVD_BUSY bit
//   (UVD_STATUS__RBC_BUSY is bit 0 and Linux does not set it), so the plan does not write STATUS there.
// The plan stops at "ring enabled": it writes no ring contents and rings no doorbell.
inline bool buildBootPlan(const BootInput &in, BootPlan &plan) {
    plan = {};
    uint32_t fwCache = 0;
    if (!bootInputValid(in, fwCache))
        return false;
    plan.fwCacheBytes = fwCache;
    Step *s = plan.steps;
    uint32_t n = 0;
    bool overflow = false;
    // Every step is range-checked before it is stored; an overflow empties the plan.
    const auto put = [&](Op op, uint32_t offset, uint32_t a, uint32_t b, uint32_t timeoutUs) {
        if (n >= kBootPlanSteps) {
            overflow = true;
            return;
        }
        s[n++] = {op, reg1(offset), a, b, timeoutUs};
    };
    const auto write = [&](uint32_t offset, uint32_t value) { put(Op::Write, offset, value, 0, 0); };
    const auto rmw = [&](uint32_t offset, uint32_t clear, uint32_t set) {
        put(Op::Rmw, offset, clear, set, 0);
    };
    const auto bar = [&](uint32_t lo, uint32_t hi, uint64_t mc) {
        write(lo, static_cast<uint32_t>(mc));
        write(hi, static_cast<uint32_t>(mc >> 32));
    };

    // vcn_v4_0_3_disable_clock_gating(): CGC off in software mode, every gate opened
    rmw(kUvdCgcCtrl, kCgcCtrlDynClockMode, (1u << kCgcCtrlClkGateDlyShift) | (4u << kCgcCtrlClkOffDelayShift));
    rmw(kUvdCgcGate, kCgcGateAll, 0);
    put(Op::Stall, kUvdCgcGate, 0, 0, 100000);   // SOC15_WAIT_ON_RREG(CGC_GATE, 0, 0xFFFFFFFF): all bits zero
    rmw(kUvdCgcCtrl, kCgcCtrlModes, 0);
    rmw(kUvdSuvdCgcGate, 0, kSuvdCgcGateAll);
    rmw(kUvdSuvdCgcCtrl, kSuvdCgcCtrlModes, 0);

    // enable VCPU clock
    rmw(kUvdVcpuCntl, 0, kVcpuCntlClkEn);
    // disable master interrupt
    rmw(kUvdMastintEn, kMastintEnVcpuEn, 0);
    // enable LMI MC and UMC channels
    rmw(kUvdLmiCtrl2, kLmiCtrl2StallArbUmc, 0);
    rmw(kUvdSoftReset, kSoftResetLmi | kSoftResetLmiUmc, 0);
    // setup UVD_LMI_CTRL
    rmw(kUvdLmiCtrl, 0, kLmiCtrlWriteCleanTimerEn | kLmiCtrlMaskMcUrgent | kLmiCtrlDataCoherencyEn |
                           kLmiCtrlVcpuDataCoherencyEn);
    // setup UVD_MPC_CNTL and the muxes
    rmw(kUvdMpcCntl, kMpcCntlReplacementMode, 2u << 3);
    write(kUvdMpcSetMuxa0, (1u << 6) | (2u << 12) | (3u << 18) | (4u << 24));
    write(kUvdMpcSetMuxb0, (1u << 6) | (2u << 12) | (3u << 18) | (4u << 24));
    write(kUvdMpcSetMux, (0u << 0) | (1u << 3) | (2u << 6));

    // vcn_v4_0_3_mc_resume(): cache window 0 is the firmware the PSP put in the TMR
    bar(kUvdLmiVcpuCacheBarLo, kUvdLmiVcpuCacheBarHi, in.fwTmrMc);
    write(kUvdVcpuCacheOffset0, 0);
    write(kUvdVcpuCacheSize0, fwCache);
    // cache window 1: stack
    bar(kUvdLmiVcpuCache1BarLo, kUvdLmiVcpuCache1BarHi, in.stackMc);
    write(kUvdVcpuCacheOffset1, 0);
    write(kUvdVcpuCacheSize1, kStackBytes);
    // cache window 2: context
    bar(kUvdLmiVcpuCache2BarLo, kUvdLmiVcpuCache2BarHi, in.contextMc);
    write(kUvdVcpuCacheOffset2, 0);
    write(kUvdVcpuCacheSize2, kContextBytes);
    // non-cache window 0: the shared structure
    bar(kUvdLmiVcpuNc0BarLo, kUvdLmiVcpuNc0BarHi, in.fwSharedMc);
    write(kUvdVcpuNoncacheOffset0, 0);
    write(kUvdVcpuNoncacheSize0, kFwSharedBytes);
    // VCN global tiling registers
    write(kUvdGfx8AddrConfig, in.gbAddrConfig);
    write(kUvdGfx10AddrConfig, in.gbAddrConfig);

    // unblock VCPU register access, release VCPU reset to boot
    rmw(kUvdRbArbCtrl, kRbArbCtrlVcpuDis, 0);
    rmw(kUvdVcpuCntl, kVcpuCntlBlkRst, 0);
    // wait for the boot status: Linux polls (status & 2) for 1 s, ten times, toggling BLK_RST in between.
    // The plan holds one poll of the same 1 s; the caller may retry it after a VCPU reset (see vcpuResetSteps).
    plan.vcpuPoll = n;
    put(Op::Poll, kUvdStatus, kStatusVcpuBooted, kStatusVcpuBooted, 1000000);

    // enable master interrupt
    rmw(kUvdMastintEn, 0, kMastintEnVcpuEn);
    // clear the busy bit of VCN_STATUS: Linux does STATUS &= ~(2 << UVD_STATUS__VCPU_REPORT__SHIFT)
    rmw(kUvdStatus, kStatusVcpuBusyReport, 0);

    // program the RB_BASE for ring buffer (ring_enc[0], no doorbell on this path)
    bar(kUvdRbBaseLo, kUvdRbBaseHi, in.ringMc);
    write(kUvdRbSize, in.ringDw);
    // resetting ring, fw should not check RB ring
    rmw(kVcnRbEnable, kRbEnableRbEn, 0);
    // initialize the ring buffer's read and write pointers
    write(kUvdRbRptr, 0);
    write(kUvdRbWptr, 0);
    rmw(kVcnRbEnable, 0, kRbEnableRbEn);

    plan.count = n;
    if (overflow) {
        plan = {};
        return false;
    }
    return true;
}

// Linux vcn_v4_0_3_stop(), the branch without DPG, in its order. The caller first sets FW_QUEUE_DPG_HOLD_OFF in the
// shared structure (VRAM, not a register) and keeps the queue idle, as Linux does.
//   UVD_STATUS is waited on for UVD_STATUS__IDLE, a bit the 4.0 headers do not define (the wait is a no-op there).
inline bool buildStopPlan(BootPlan &plan) {
        plan = {};
        Step *s = plan.steps;
        uint32_t n = 0;
        bool overflow = false;
        const auto put = [&](Op op, uint32_t offset, uint32_t a, uint32_t b, uint32_t timeoutUs) {
            if (n >= kBootPlanSteps) {
                overflow = true;
                return;
            }
            s[n++] = {op, reg1(offset), a, b, timeoutUs};
        };
        const auto rmw = [&](uint32_t offset, uint32_t clear, uint32_t set) { put(Op::Rmw, offset, clear, set, 0); };
    
        // wait for the LMI write path to be clean
        put(Op::WaitAll, kUvdLmiStatus, kLmiStatusCleanAll, 0, 1000000);
        // stall UMC channel, then wait for it to be clean
        rmw(kUvdLmiCtrl2, 0, kLmiCtrl2StallArbUmc);
        put(Op::WaitAll, kUvdLmiStatus, kLmiStatusUmcClean, 0, 1000000);
        // block VCPU register access, hold it in reset, stop its clock
        rmw(kUvdRbArbCtrl, 0, kRbArbCtrlVcpuDis);
        rmw(kUvdVcpuCntl, 0, kVcpuCntlBlkRst);
        rmw(kUvdVcpuCntl, kVcpuCntlClkEn, 0);
        // reset LMI UMC, then LMI
        rmw(kUvdSoftReset, 0, kSoftResetLmiUmc);
        rmw(kUvdSoftReset, 0, kSoftResetLmi);
        // clear VCN status
        put(Op::Clear, kUvdStatus, 0, 0, 0);
    
        // vcn_v4_0_3_enable_clock_gating(): software clock gating with every gate in mode
        rmw(kUvdCgcCtrl, 0, (1u << kCgcCtrlClkGateDlyShift) | (4u << kCgcCtrlClkOffDelayShift));
        rmw(kUvdCgcCtrl, 0, kCgcCtrlModes);
        rmw(kUvdSuvdCgcCtrl, 0, kSuvdCgcCtrlModes);
    
        plan.count = n;
        if (overflow) {
            plan = {};
            return false;
        }
        return true;
    }

// Linux retries the boot poll up to ten times, asserting BLK_RST for 10 ms and releasing it in between.
inline void vcpuResetSteps(Step out[2]) {
    out[0] = {Op::Rmw, reg1(kUvdVcpuCntl), 0, kVcpuCntlBlkRst, 0};
    out[1] = {Op::Rmw, reg1(kUvdVcpuCntl), kVcpuCntlBlkRst, 0, 0};
}

} // namespace phx_vcn40
