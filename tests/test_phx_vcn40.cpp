//
//  test_phx_vcn40.cpp — the VCN 4.0 unified-queue register plan against the Linux definitions.
//
//  CPU only: no register is read or written, no firmware is loaded. The constants in src/amd/phx_vcn40.h must equal
//  the values parsed from the Linux 4.0.0 headers (phx_vcn40_expected.h); the boot plan must follow
//  vcn_v4_0_3_start() without DPG step for step; and every malformed input must be refused without leaving a plan.
//
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "phx_vcn40_expected.h"

using namespace phx_vcn40;

static BootInput goodInput() {
    BootInput in{};
    in.vramBase = 0x8000000000ull;
    in.vramSize = 4ull << 30;
    in.fwTmrMc = in.vramBase + 0x8000000;        // bringup5.sh's TMR
    in.stackMc = in.vramBase + 0x1b00000;
    in.contextMc = in.stackMc + kStackBytes;
    in.fwSharedMc = in.contextMc + kContextBytes;
    in.ringMc = in.fwSharedMc + kFwSharedBytes;
    in.ringDw = 1024;
    in.fwBytes = 403600;                          // vcn_4_0_2.bin: ucode_size_bytes (0x62890)
    in.gbAddrConfig = 0x242;                      // Phoenix GB_ADDR_CONFIG
    return in;
}

static const Step &at(const BootPlan &p, uint32_t i) {
    assert(i < p.count);
    return p.steps[i];
}

static void expectWrite(const BootPlan &p, uint32_t i, uint32_t offset, uint32_t value) {
    const Step &s = at(p, i);
    assert(s.op == Op::Write);
    assert(s.reg == kSeg1 + offset);
    assert(s.a == value);
    assert(s.b == 0 && s.timeoutUs == 0);
}

static void expectRmw(const BootPlan &p, uint32_t i, uint32_t offset, uint32_t clear, uint32_t set) {
    const Step &s = at(p, i);
    if (s.op != Op::Rmw || s.reg != kSeg1 + offset || s.a != clear || s.b != set || s.timeoutUs != 0) {
        printf("step %u: op %d reg 0x%x a 0x%x b 0x%x t %u; expected Rmw reg 0x%x clear 0x%x set 0x%x\n", i,
               static_cast<int>(s.op), s.reg, s.a, s.b, s.timeoutUs, kSeg1 + offset, clear, set);
        assert(false);
    }
    assert(s.timeoutUs == 0);
    // (reg & ~clear) | set: either bits are only cleared, or only set, or a field is replaced wholesale
    // (set lies entirely inside the cleared field, as REPLACEMENT_MODE = 2).
    assert((clear & set) == 0 || (set & ~clear) == 0);
}

// How many rows of the three Linux tables carry this constant's name.
static uint32_t countRows(const char *name) {
    uint32_t hits = 0;
#define HIT(n, value, source) hits += !strcmp(#n, name) ? 1u : 0u;
    PHX_VCN40_REGISTER_OFFSETS(HIT)
    PHX_VCN40_MASKS(HIT)
    PHX_VCN40_LAYOUT(HIT)
#undef HIT
    return hits;
}

int main() {
    // ---- 1. constants against the Linux headers: every row, and a row for every constant ----
    {
        uint32_t rows = 0;
#define X(name, value, source) \
        assert((name) == (value)); \
        rows++;
        PHX_VCN40_REGISTER_OFFSETS(X)
        PHX_VCN40_MASKS(X)
        PHX_VCN40_LAYOUT(X)
#undef X
        // Each constant of src/amd/phx_vcn40.h (PHX_VCN40_CONSTANTS) has exactly one row above: the counts agree
        // and no name repeats, so a constant added without a Linux row fails here.
        uint32_t constants = 0;
#define COUNT(name) constants++;
        PHX_VCN40_CONSTANTS(COUNT)
#undef COUNT
        assert(constants == rows);
#define PHX_STR_(x) #x
#define PHX_STR(x) PHX_STR_(x)
#define VISIT(n) assert(countRows(PHX_STR(n)) == 1);
        PHX_VCN40_CONSTANTS(VISIT)
#undef VISIT
        // Register offsets are segment-1 offsets: small, and the absolute register stays inside the aperture.
#define SMALL(name, value, source) \
        assert((value) < 0x1000 && kSeg1 + (value) < 0x10000);
        PHX_VCN40_REGISTER_OFFSETS(SMALL)
#undef SMALL
    }

    // ---- 2. the boot plan, step by step ----
    const BootInput in = goodInput();
    BootPlan p;
    assert(buildBootPlan(in, p));
    assert(p.count == 45);
    assert(p.fwCacheBytes == 0x63000);           // page_align(403600 + 8) = 405504 -> 405504
    assert(p.fwCacheBytes > in.fwBytes && p.fwCacheBytes - in.fwBytes <= kPageSize);
    assert(p.vcpuPoll == 35);

    // The composed values, from the Linux shifts: MUXA0/MUXB0 carry VARx_n = n for n = 1..4, MUX = 0, 1, 2,
    // the replacement mode is 2.
    uint32_t muxA = 0, muxB = 0, mux = 0, repl = 0, reportBit = 0;
#define X(name, value, source)     if (!strcmp(#name, "muxVar1")) muxA |= 1u << (value);     if (!strcmp(#name, "muxVar2")) muxA |= 2u << (value);     if (!strcmp(#name, "muxVar3")) muxA |= 3u << (value);     if (!strcmp(#name, "muxVar4")) muxA |= 4u << (value);     if (!strcmp(#name, "muxVarB1")) muxB |= 1u << (value);     if (!strcmp(#name, "muxVarB2")) muxB |= 2u << (value);     if (!strcmp(#name, "muxVarB3")) muxB |= 3u << (value);     if (!strcmp(#name, "muxVarB4")) muxB |= 4u << (value);     if (!strcmp(#name, "muxSet1")) mux |= 1u << (value);     if (!strcmp(#name, "muxSet2")) mux |= 2u << (value);     if (!strcmp(#name, "replShift")) repl = 2u << (value);     if (!strcmp(#name, "vcpuReportShift")) reportBit = 1u << (value);
    PHX_VCN40_SHIFTS(X)
#undef X
    assert(muxA == 0x040c2040 && muxB == 0x040c2040 && mux == 0x88 && repl == 0x10 && reportBit == 2);

    uint32_t i = 0;
    // vcn_v4_0_3_disable_clock_gating
    expectRmw(p, i++, kUvdCgcCtrl, kCgcCtrlDynClockMode, (1u << kCgcCtrlClkGateDlyShift) | (4u << kCgcCtrlClkOffDelayShift));
    expectRmw(p, i++, kUvdCgcGate, kCgcGateAll, 0);
    {
        const Step &s = at(p, i++);
        assert(s.op == Op::Stall && s.reg == kSeg1 + kUvdCgcGate);
        assert(s.a == 0 && s.b == 0 && s.timeoutUs == 100000);
    }
    expectRmw(p, i++, kUvdCgcCtrl, kCgcCtrlModes, 0);
    expectRmw(p, i++, kUvdSuvdCgcGate, 0, kSuvdCgcGateAll);
    expectRmw(p, i++, kUvdSuvdCgcCtrl, kSuvdCgcCtrlModes, 0);
    // VCPU clock, master interrupt, LMI MC/UMC channels, soft reset, LMI_CTRL, MPC
    expectRmw(p, i++, kUvdVcpuCntl, 0, kVcpuCntlClkEn);
    expectRmw(p, i++, kUvdMastintEn, kMastintEnVcpuEn, 0);
    expectRmw(p, i++, kUvdLmiCtrl2, kLmiCtrl2StallArbUmc, 0);
    expectRmw(p, i++, kUvdSoftReset, kSoftResetLmi | kSoftResetLmiUmc, 0);
    expectRmw(p, i++, kUvdLmiCtrl, 0, kLmiCtrlWriteCleanTimerEn | kLmiCtrlMaskMcUrgent | kLmiCtrlDataCoherencyEn |
                                        kLmiCtrlVcpuDataCoherencyEn);
    expectRmw(p, i++, kUvdMpcCntl, kMpcCntlReplacementMode, repl);
    expectWrite(p, i++, kUvdMpcSetMuxa0, muxA);
    expectWrite(p, i++, kUvdMpcSetMuxb0, muxB);
    expectWrite(p, i++, kUvdMpcSetMux, mux);
    // vcn_v4_0_3_mc_resume: cache window 0 = firmware in the TMR
    expectWrite(p, i++, kUvdLmiVcpuCacheBarLo, static_cast<uint32_t>(in.fwTmrMc));
    expectWrite(p, i++, kUvdLmiVcpuCacheBarHi, static_cast<uint32_t>(in.fwTmrMc >> 32));
    expectWrite(p, i++, kUvdVcpuCacheOffset0, 0);
    expectWrite(p, i++, kUvdVcpuCacheSize0, 0x63000);
    // window 1 = stack
    expectWrite(p, i++, kUvdLmiVcpuCache1BarLo, static_cast<uint32_t>(in.stackMc));
    expectWrite(p, i++, kUvdLmiVcpuCache1BarHi, static_cast<uint32_t>(in.stackMc >> 32));
    expectWrite(p, i++, kUvdVcpuCacheOffset1, 0);
    expectWrite(p, i++, kUvdVcpuCacheSize1, kStackBytes);
    // window 2 = context
    expectWrite(p, i++, kUvdLmiVcpuCache2BarLo, static_cast<uint32_t>(in.contextMc));
    expectWrite(p, i++, kUvdLmiVcpuCache2BarHi, static_cast<uint32_t>(in.contextMc >> 32));
    expectWrite(p, i++, kUvdVcpuCacheOffset2, 0);
    expectWrite(p, i++, kUvdVcpuCacheSize2, kContextBytes);
    // non-cache window = the shared structure
    expectWrite(p, i++, kUvdLmiVcpuNc0BarLo, static_cast<uint32_t>(in.fwSharedMc));
    expectWrite(p, i++, kUvdLmiVcpuNc0BarHi, static_cast<uint32_t>(in.fwSharedMc >> 32));
    expectWrite(p, i++, kUvdVcpuNoncacheOffset0, 0);
    expectWrite(p, i++, kUvdVcpuNoncacheSize0, kFwSharedBytes);
    expectWrite(p, i++, kUvdGfx8AddrConfig, in.gbAddrConfig);
    expectWrite(p, i++, kUvdGfx10AddrConfig, in.gbAddrConfig);
    // unblock VCPU registers, release reset, wait for boot
    expectRmw(p, i++, kUvdRbArbCtrl, kRbArbCtrlVcpuDis, 0);
    expectRmw(p, i++, kUvdVcpuCntl, kVcpuCntlBlkRst, 0);
    assert(i == p.vcpuPoll);
    {
        const Step &s = at(p, i++);
        assert(s.op == Op::Poll && s.reg == kSeg1 + kUvdStatus);
        assert(s.a == kStatusVcpuBooted && s.b == kStatusVcpuBooted && s.timeoutUs == 1000000);
        assert(kStatusVcpuBooted == reportBit);   // 1 << VCPU_REPORT_SHIFT

    }
    expectRmw(p, i++, kUvdMastintEn, 0, kMastintEnVcpuEn);
    // Linux polls (status & 2) but clears (2 << VCPU_REPORT_SHIFT): two different bits.
    assert(kStatusVcpuBusyReport == 2 * reportBit);
    expectRmw(p, i++, kUvdStatus, kStatusVcpuBusyReport, 0);
    // ring
    expectWrite(p, i++, kUvdRbBaseLo, static_cast<uint32_t>(in.ringMc));
    expectWrite(p, i++, kUvdRbBaseHi, static_cast<uint32_t>(in.ringMc >> 32));
    expectWrite(p, i++, kUvdRbSize, in.ringDw);
    expectRmw(p, i++, kVcnRbEnable, kRbEnableRbEn, 0);
    expectWrite(p, i++, kUvdRbRptr, 0);
    expectWrite(p, i++, kUvdRbWptr, 0);
    expectRmw(p, i++, kVcnRbEnable, 0, kRbEnableRbEn);
    assert(i == p.count);

    // Every register the plan touches is a segment-1 VCN register, and nothing outside the plan is written.
    for (uint32_t k = 0; k < p.count; k++) {
        const Step &s = p.steps[k];
        assert(s.reg >= kSeg1 && s.reg < kSeg1 + 0x1000);
        bool known = false;
#define KNOWN(name, value, source)         if (s.reg == kSeg1 + (name)) known = true;
        PHX_VCN40_REGISTER_OFFSETS(KNOWN)
#undef KNOWN
        assert(known);
        if (s.op == Op::Write)
            assert(s.timeoutUs == 0);
        if (s.op == Op::Poll || s.op == Op::Stall)
            assert(s.timeoutUs != 0);
    }

    // ---- 3. the ring never gets a doorbell: WPTR is the only way work is started ----
    for (uint32_t k = 0; k < p.count; k++)
        assert(p.steps[k].reg != kSeg1 + kVcnRb1DbCtrl);

    // ---- 4. refused inputs: each must leave nothing to execute ----
    {
        BootInput b;
        const BootInput g = in;
        BootPlan bad;
#define REFUSES(what, mutation) \
        b = g; mutation; \
        memset(&bad, 0xA5, sizeof(bad)); \
        if (buildBootPlan(b, bad)) { \
            printf("accepted: %s\n", what); \
            assert(false); \
        } \
        assert(bad.count == 0 && bad.fwCacheBytes == 0 && bad.vcpuPoll == 0); \
        for (const Step &st : bad.steps) \
            assert(st.reg == 0 && st.a == 0 && st.b == 0 && st.timeoutUs == 0);
        REFUSES("fwBytes 0", b.fwBytes = 0)
        REFUSES("fwBytes above the staging buffer", b.fwBytes = kMaxFwBytes + 1)
        REFUSES("fwBytes 0xFFFFFFFF", b.fwBytes = 0xFFFFFFFFu)
        REFUSES("firmware window not page aligned", b.fwTmrMc += 4)
        REFUSES("stack not page aligned", b.stackMc += 0x800)
        REFUSES("stack overlaps context", b.stackMc += 0x1000)
        REFUSES("context overlaps the shared page", b.contextMc = b.fwSharedMc - 0x1000)
        REFUSES("ring overlaps the shared page", b.ringMc = b.fwSharedMc)
        REFUSES("ring runs past VRAM", b.ringMc = b.vramBase + b.vramSize - 0x1000; b.ringDw = 2048)
        REFUSES("ring starts at the end of VRAM", b.ringMc = b.vramBase + b.vramSize)
        REFUSES("firmware window below VRAM", b.fwTmrMc = b.vramBase - 0x1000)
        REFUSES("firmware window runs past VRAM", b.fwTmrMc = b.vramBase + b.vramSize - 0x1000)
        REFUSES("stack at the end of VRAM", b.stackMc = b.vramBase + b.vramSize - 0x1000)
        REFUSES("ringDw 0", b.ringDw = 0)
        REFUSES("ringDw below 64", b.ringDw = 48)
        REFUSES("ringDw not a power of two", b.ringDw = 1000)
        REFUSES("ringDw above 65536", b.ringDw = 131072)
        REFUSES("vramSize 0", b.vramSize = 0)
        REFUSES("vramSize too small for anything", b.vramSize = 0x1000)
        REFUSES("vramSize ends inside the ring", b.vramSize = static_cast<uint64_t>(b.ringMc - b.vramBase) + 0x800)
        REFUSES("fwBytes far above the staging buffer", b.fwBytes = 0x7FFFFFFFu)
#undef REFUSES
    }
    // adjacent windows are fine, and the last page of VRAM is a legal window
    {
        BootInput b = in;
        b.stackMc = b.fwTmrMc + 0x63000;       // exactly after the firmware window
        BootPlan q;
        assert(buildBootPlan(b, q) && q.count == p.count);
    }
    {
        // The ring exactly filling the last page of VRAM is legal; one dword more is not.
        BootInput b = in;
        b.ringMc = b.vramBase + b.vramSize - 0x1000;
        BootPlan q;
        assert(buildBootPlan(b, q) && q.count == p.count);
        b.ringDw = 2048;
        assert(!buildBootPlan(b, q) && q.count == 0);
        // p itself is untouched by every check above
        assert(p.count == 45 && p.vcpuPoll == 35);
    }

    // ---- 4b. the stop plan, step by step (vcn_v4_0_3_stop without DPG) ----
    {
        BootPlan q;
        memset(&q, 0xA5, sizeof(q));
        assert(buildStopPlan(q));
        assert(q.count == 12 && q.vcpuPoll == 0 && q.fwCacheBytes == 0);
        uint32_t k = 0;
        const auto waitAll = [&](uint32_t offset, uint32_t mask) {
            const Step &w = at(q, k++);
            assert(w.op == Op::WaitAll && w.reg == kSeg1 + offset && w.a == mask && w.b == 0);
            assert(w.timeoutUs == 1000000);
        };
        waitAll(kUvdLmiStatus, kLmiStatusCleanAll);
        expectRmw(q, k++, kUvdLmiCtrl2, 0, kLmiCtrl2StallArbUmc);
        waitAll(kUvdLmiStatus, kLmiStatusUmcClean);
        expectRmw(q, k++, kUvdRbArbCtrl, 0, kRbArbCtrlVcpuDis);
        expectRmw(q, k++, kUvdVcpuCntl, 0, kVcpuCntlBlkRst);
        expectRmw(q, k++, kUvdVcpuCntl, kVcpuCntlClkEn, 0);
        expectRmw(q, k++, kUvdSoftReset, 0, kSoftResetLmiUmc);
        expectRmw(q, k++, kUvdSoftReset, 0, kSoftResetLmi);
        {
            const Step &c = at(q, k++);
            assert(c.op == Op::Clear && c.reg == kSeg1 + kUvdStatus);
        }
        expectRmw(q, k++, kUvdCgcCtrl, 0, (1u << kCgcCtrlClkGateDlyShift) | (4u << kCgcCtrlClkOffDelayShift));
        expectRmw(q, k++, kUvdCgcCtrl, 0, kCgcCtrlModes);
        expectRmw(q, k++, kUvdSuvdCgcCtrl, 0, kSuvdCgcCtrlModes);
        assert(k == q.count);
        // the stop plan touches only VCN registers the boot plan also knows
        for (uint32_t i = 0; i < q.count; i++)
            assert(q.steps[i].reg >= kSeg1 && q.steps[i].reg < kSeg1 + 0x1000);
    }

    // ---- 5. helpers ----
    assert(fwCacheBytes(1) == 0x1000);
    assert(fwCacheBytes(4088) == 0x1000);
    assert(fwCacheBytes(4089) == 0x2000);
    assert(fwCacheBytes(0) == 0);
    assert(fwCacheBytes(kMaxFwBytes) == kMaxFwBytes + kPageSize);   // the + 8 rounds into a new page
    assert(fwCacheBytes(kMaxFwBytes - 8) == kMaxFwBytes);
    assert(fwCacheBytes(kMaxFwBytes + 1) == 0);
    assert(fwCacheBytes(0xFFFFFFFFu) == 0);
    assert(windowValid(0x1000, 0x1000, 0x1000, 0x1000));
    assert(!windowValid(0x1000, 0x1000, 0x2000, 0x1000));     // starts at the end
    assert(!windowValid(0x1000, 0x1000, 0x1800, 0x1000));     // unaligned
    assert(!windowValid(0x1000, 0x1000, 0x1000, 0));          // empty
    assert(windowsOverlap(0, 16, 16, 16) == false);
    assert(windowsOverlap(0, 17, 16, 16));
    Step reset[2];
    vcpuResetSteps(reset);
    assert(reset[0].op == Op::Rmw && reset[0].reg == kSeg1 + kUvdVcpuCntl && reset[0].a == 0 && reset[0].b == kVcpuCntlBlkRst);
    assert(reset[1].op == Op::Rmw && reset[1].reg == kSeg1 + kUvdVcpuCntl && reset[1].a == kVcpuCntlBlkRst && reset[1].b == 0);
    return 0;
}
