// phx_dcn_timing.h: the OTG timing registers for a display mode, computed as Linux optc1_program_timing does
// (drivers/gpu/drm/amd/display/dc/optc/dcn10/dcn10_optc.c; DCN 3.1.4's optc31 uses it). Pure computation: nothing is
// written. Phase 3b's first, read-only check: for the GOP's 1080p60 mode it must give exactly the registers GOP left on
// the 8500G (tests/test_phx_dcn_timing.cpp), so the 144/165/180 Hz values come from the same, proven formula.
//
// Registers: dcn_3_1_4_offset.h (OTG0, BASE_IDX 2, DMU segment 2 = 0x34c0; OTG n at +0x80 * n), fields from
// dcn_3_1_4_sh_mask.h.
#pragma once
#include <stdint.h>

namespace phxtiming {

// One mode as the EDID detailed timing descriptor gives it (and as DC's dc_crtc_timing holds it).
struct Mode {
    uint32_t pixelKhz;
    uint32_t hActive, hFrontPorch, hSync, hTotal;
    uint32_t vActive, vFrontPorch, vSync, vTotal;
    bool hSyncPositive, vSyncPositive;
    uint32_t refreshMilliHz() const {
        return hTotal && vTotal ? (uint32_t)((uint64_t)pixelKhz * 1000000ull / ((uint64_t)hTotal * vTotal)) : 0;
    }
};

// OTG0 dword offsets in DMU segment 2 (dcn_3_1_4_offset.h)
static constexpr uint32_t kOtgHTotal = 0x1b2a, kOtgHBlankStartEnd = 0x1b2b, kOtgHSyncA = 0x1b2c, kOtgHSyncACntl = 0x1b2d,
                          kOtgVTotal = 0x1b2f, kOtgVBlankStartEnd = 0x1b36, kOtgVSyncA = 0x1b37, kOtgVSyncACntl = 0x1b38;

struct OtgRegs {
    uint32_t hTotal, hBlankStartEnd, hSyncA, hSyncPol, vTotal, vBlankStartEnd, vSyncA, vSyncPol;
};

// optc1_program_timing, for a progressive mode without borders (none of the EDID modes here has either):
//   OTG_H_TOTAL = h_total - 1;  OTG_H_SYNC_A: START 0, END h_sync_width
//   OTG_H_BLANK_START = h_total - h_front_porch;  OTG_H_BLANK_END = blank_start - h_addressable
//   OTG_H_SYNC_A_POL = HSYNC_POSITIVE ? 0 : 1   (and the same for V, after apply_front_porch_workaround: vfp >= 1)
// Fields: START/BLANK_START bits 14:0, END bits 30:16, TOTAL bits 14:0, POL bit 0.
inline OtgRegs otgRegs(const Mode &m) {
    const uint32_t vfp = m.vFrontPorch < 1 ? 1 : m.vFrontPorch;   // apply_front_porch_workaround (progressive)
    OtgRegs r{};
    r.hTotal = (m.hTotal - 1) & 0x7fff;
    r.hSyncA = (m.hSync & 0x7fff) << 16;
    const uint32_t hbs = m.hTotal - m.hFrontPorch, hbe = hbs - m.hActive;
    r.hBlankStartEnd = (hbs & 0x7fff) | ((hbe & 0x7fff) << 16);
    r.hSyncPol = m.hSyncPositive ? 0 : 1;
    r.vTotal = (m.vTotal - 1) & 0x7fff;
    r.vSyncA = (m.vSync & 0x7fff) << 16;
    const uint32_t vbs = m.vTotal - vfp, vbe = vbs - m.vActive;
    r.vBlankStartEnd = (vbs & 0x7fff) | ((vbe & 0x7fff) << 16);
    r.vSyncPol = m.vSyncPositive ? 0 : 1;
    return r;
}
}
// DCN 3.1.4 register offsets (absolute dword offsets in BAR5 MMIO)
enum {
    REG_DENTIST_DISPCLK_CNTL = 0x00124,
    REG_OTG0_PIXRATE_CNTL    = 0x00140,
    REG_DPDTO0_PHASE         = 0x00141,
    REG_DPDTO0_MODULO        = 0x00142,
    REG_DPPCLK0_DTO_PARAM    = 0x00159,
    REG_DPPCLK_DTO_CTRL      = 0x00176,

    REG_VTG0_CONTROL         = 0x039ed,
    REG_OTG0_H_TOTAL         = 0x04fea,
    REG_OTG0_H_BLANK         = 0x04feb,
    REG_OTG0_H_SYNC_A        = 0x04fec,
    REG_OTG0_H_SYNC_A_CNTL   = 0x04fed,
    REG_OTG0_V_TOTAL         = 0x04fef,
    REG_OTG0_V_TOTAL_MIN     = 0x04ff0,
    REG_OTG0_V_TOTAL_MAX     = 0x04ff1,
    REG_OTG0_V_TOTAL_CNTL    = 0x04ff3,
    REG_OTG0_V_BLANK         = 0x04ff6,
    REG_OTG0_V_SYNC_A        = 0x04ff7,
    REG_OTG0_V_SYNC_A_CNTL   = 0x04ff8,
    REG_OTG0_CONTROL         = 0x05001,
    REG_OTG0_FRAME_COUNT     = 0x0500c,
    REG_OTG0_CLOCK_CONTROL   = 0x05045,
    REG_OTG0_UPDATE_LOCK     = 0x0504a,

    // DIG0 base registers (DIG n = base + n * 0x100)
    DIG0_FIFO_CTRL0          = 0x05551,
    DIG0_BE_CNTL             = 0x05571,
    DIG0_BE_EN_CNTL          = 0x05572,
    DP0_LINK_CNTL            = 0x055c8,
    DP0_PIXEL_FORMAT         = 0x055c9,
    DP0_CONFIG               = 0x055cb,
    DP0_VID_STREAM_CNTL      = 0x055cc,
    DP0_STEER_FIFO           = 0x055cd,
    DP0_VID_TIMING           = 0x055d0,
    DP0_VID_N                = 0x055d1,
    DP0_VID_M                = 0x055d2,
    DP0_MSA_TIMING_PARAM1    = 0x0560c,
    DP0_MSA_TIMING_PARAM2    = 0x0560d,
    DP0_MSA_TIMING_PARAM3    = 0x0560e,
    DP0_MSA_TIMING_PARAM4    = 0x0560f,

};
namespace LocalDP {
constexpr phxtiming::Mode timings[]={
 {562640,2560,8,32,2640,1440,6,8,1480,true,false},
 {241500,2560,48,32,2720,1440,3,5,1481,true,false},
 {497750,2560,48,32,2720,1440,3,5,1525,true,false}};
struct Pipe {
 volatile uint32_t *regs;
 uint32_t rd(unsigned i){return regs[i];}
 void wr(unsigned i,uint32_t v){
#ifdef SIMULATE_DP
    if(i==DP0_VID_STREAM_CNTL+256)v=(v&~0x10000u)|((v&1u)<<16);
#endif
    regs[i]=v;
 }
 bool matches(int index){
   const auto &m=timings[index];
   uint32_t n=rd(DP0_VID_N+256)&0xffffff, v=rd(DP0_VID_M+256)&0xffffff;
   // Hardware adjusts the live M value after enabling the stream.
   // Permit 0.1% drift, with N, pixel clock and geometry still exact.
   const uint32_t expected=(uint32_t)((32768ull*m.pixelKhz+270000)/540000);
   const uint32_t delta=v>expected?v-expected:expected-v;
   return n==32768 && delta<=expected/1000 &&
     (rd(DP0_CONFIG+256)&7)==3 && (rd(DP0_VID_STREAM_CNTL+256)&0x10001)==0x10001 &&
     rd(REG_DPDTO0_MODULO)==600000000 && rd(REG_DPDTO0_PHASE)==m.pixelKhz*1000 &&
     rd(REG_OTG0_H_TOTAL)+1==m.hTotal && rd(REG_OTG0_V_TOTAL)+1==m.vTotal &&
     rd(DP0_MSA_TIMING_PARAM4+256)==((2560u<<16)|1440);
 }
void otg0_stop(void) {
    wr(REG_OTG0_CONTROL, rd(REG_OTG0_CONTROL) & ~1u);
    wr(REG_VTG0_CONTROL, rd(REG_VTG0_CONTROL) & ~0x80000000u);
    for (int i = 0; i < 2000; i++) {
        if (((rd(REG_OTG0_CLOCK_CONTROL) >> 16) & 1u) == 0) break;
        IODelay(50);
    }
}

void otg0_start(void) {
    wr(REG_VTG0_CONTROL, rd(REG_VTG0_CONTROL) | 0x80000000u);
    wr(REG_OTG0_CONTROL, (rd(REG_OTG0_CONTROL) & ~(3u << 8)) | (2u << 8) | 1u);
}

void dp_stream_blank(int dig) {
    uint32_t off = (uint32_t)dig * 0x100u;
    uint32_t sc = rd(DP0_VID_STREAM_CNTL + off);
    if (sc & 1u) {
        // Defer disable to start of next VBLANK (DP_VID_STREAM_DIS_DEFER = 2) per Linux enc1_stream_encoder_dp_blank
        sc = (sc & ~(3u << 1)) | (2u << 1);
        wr(DP0_VID_STREAM_CNTL + off, sc);
        wr(DP0_VID_STREAM_CNTL + off, sc & ~1u);
        for (int i = 0; i < 500; i++) {
            if (((rd(DP0_VID_STREAM_CNTL + off) >> 16) & 1u) == 0) break; // DP_VID_STREAM_STATUS == 0
            IODelay(100);
        }
    }
    wr(DP0_STEER_FIFO + off, 0x3f000001u); // DP_STEER_FIFO_RESET = 1
    wr(DIG0_FIFO_CTRL0 + off, rd(DIG0_FIFO_CTRL0 + off) & ~1u); // disable DIG resync FIFO while blanked
}

void dp_stream_unblank(int dig) {
    uint32_t off = (uint32_t)dig * 0x100u;
    // Per Linux enc314_stream_encoder_dp_unblank:
    // 1. Pulse DP_STEER_FIFO_RESET while stream is still disabled, then wait 100us to prime video lines
    wr(DP0_STEER_FIFO + off, 0x3f000001u);
    IODelay(10);
    wr(DP0_STEER_FIFO + off, 0x3f000000u);
    IODelay(100);
    // 2. Enable DP video stream
    wr(DP0_VID_STREAM_CNTL + off, rd(DP0_VID_STREAM_CNTL + off) | 1u);
    // 3. Explicitly enable & reset DIG resync FIFO AFTER DP_VID_STREAM_ENABLE (DCN 3.1.4 HW requirement)
    wr(DIG0_FIFO_CTRL0 + off, 0x1du);
    wr(DIG0_FIFO_CTRL0 + off, 0x1fu);
    wr(DIG0_FIFO_CTRL0 + off, 0x10001du);
    wr(DIG0_FIFO_CTRL0 + off, 0x1du);
    // 4. DCCG DIO FIFO resync: write DENTIST_DISPCLK_WDIVIDER = RDIVIDER
    uint32_t d = rd(REG_DENTIST_DISPCLK_CNTL);
    uint32_t rdiv = (d >> 8) & 0x7fu;
    wr(REG_DENTIST_DISPCLK_CNTL, (d & ~0x7fu) | rdiv);
}


 bool program(int index){
    const auto &m=timings[index];
    const unsigned dig=1, off=256;
    uint32_t prior=rd(REG_VTG0_CONTROL);
    dp_stream_blank(dig);
    if(rd(DP0_VID_STREAM_CNTL+off)&0x10000){dp_stream_unblank(dig);return false;}
    otg0_stop();
    if(rd(REG_OTG0_CLOCK_CONTROL)&0x10000){otg0_start();dp_stream_unblank(dig);return false;}
    // Step 3: Program DPDTO0 pixel clock & OTG0 timing
    const phxtiming::OtgRegs otg = phxtiming::otgRegs(m);
    wr(REG_DPDTO0_PHASE, m.pixelKhz * 1000u);
    wr(REG_OTG0_H_TOTAL, otg.hTotal);
    wr(REG_OTG0_H_BLANK, otg.hBlankStartEnd);
    wr(REG_OTG0_H_SYNC_A, otg.hSyncA);
    wr(REG_OTG0_H_SYNC_A_CNTL, (rd(REG_OTG0_H_SYNC_A_CNTL) & ~1u) | otg.hSyncPol);
    wr(REG_OTG0_V_TOTAL, otg.vTotal);
    wr(REG_OTG0_V_TOTAL_MIN, otg.vTotal);
    wr(REG_OTG0_V_TOTAL_MAX, otg.vTotal);
    wr(REG_OTG0_V_TOTAL_CNTL, 0);
    wr(REG_OTG0_V_BLANK, otg.vBlankStartEnd);
    wr(REG_OTG0_V_SYNC_A, otg.vSyncA);
    wr(REG_OTG0_V_SYNC_A_CNTL, (rd(REG_OTG0_V_SYNC_A_CNTL) & ~1u) | otg.vSyncPol);

    // Update VTG0_VCOUNT_INIT = vTotal - vfp (keep existing FP2/enable cleared until otg0_start)
    uint32_t vfp = m.vFrontPorch < 1 ? 1 : m.vFrontPorch;
    uint32_t vinit = m.vTotal - vfp;
    uint32_t vtg = (prior & ~0xffff0000u) | ((vinit & 0x7fffu) << 16);
    wr(REG_VTG0_CONTROL, vtg);

    // Step 4: Program DIG1 DP MSA timing & M/N
    uint32_t hbe = (otg.hBlankStartEnd >> 16) & 0x7fffu;
    uint32_t vbe = (otg.vBlankStartEnd >> 16) & 0x7fffu;
    uint32_t msa1 = (m.hTotal << 16) | m.vTotal;
    uint32_t msa2 = (hbe << 16) | vbe;
    uint32_t msa3 = ((m.hSyncPositive ? 0u : 1u) << 31) | ((m.hSync & 0x7fffu) << 16) |
                    ((m.vSyncPositive ? 0u : 1u) << 15) | (m.vSync & 0x7fffu);
    uint32_t msa4 = (m.hActive << 16) | m.vActive;

    uint32_t vid_n=32768, vid_m=(32768ull*m.pixelKhz+270000)/540000;
    wr(DP0_MSA_TIMING_PARAM1 + off, msa1);
    wr(DP0_MSA_TIMING_PARAM2 + off, msa2);
    wr(DP0_MSA_TIMING_PARAM3 + off, msa3);
    wr(DP0_MSA_TIMING_PARAM4 + off, msa4);
    wr(DP0_VID_TIMING + off, 0);
    wr(DP0_VID_N + off, vid_n);
    wr(DP0_VID_M + off, vid_m);
    wr(DP0_VID_TIMING + off, 0x100u);

    // Step 5: Restart OTG0 & DP video stream using strict DCN 3.1.4 unblank order
    otg0_start();
    IOSleep(5);
    dp_stream_unblank(dig);


    const auto start=mach_absolute_time();
    uint32_t a=rd(REG_OTG0_FRAME_COUNT);
    IOSleep(180);
    uint32_t delta=(rd(REG_OTG0_FRAME_COUNT)-a)&0xffffff;
    uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time()-start,&ns);
    if(!ns || ns>1000000000ull || !matches(index))return false;
    uint64_t expect=ns*m.refreshMilliHz()/1000000000ull;
    return delta*1000ull+1500>=expect && delta*1000ull<=expect+1500;
 }
};
}
