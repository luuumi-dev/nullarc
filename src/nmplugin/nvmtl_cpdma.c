// nvmtl_cpdma.c — the frame copy without RADV: PM4 DMA_DATA packets in an indirect buffer, submitted through the
// PhxBringup 'N48N' client into the GFX ring it already adopted.
//
// Why not Vulkan: vkCmdCopyImageToBuffer worked but a RADV submission eventually stopped signalling its fence
// ("fence still pending after 40008 ms"), the GPU stalled and the watchdog killed WindowServer. This path never
// enters RADV: the source is the IOSurface's own pages, the destination is the carve-out buffer the scan-out client
// handed out, and the kext's RELEASE_MEM (GL2 writeback + invalidate) makes the result visible to DCN.
//
// GFX11 packet limit: Mesa's cp_dma_max_byte_count() clamps every CP DMA packet to 32767 bytes rounded down to the
// 32-byte alignment (32736) unless radv_gfx11_full_size_cp_dma is set — a documented hardware workaround. Sending
// ~2 MB packets wedged the queue after ~1100 copies ("gfx queue stuck 3000 ms at seq ..."); 32736 never did in a
// 20 000-copy soak next to a live WindowServer.
//
// Source BO lifetime: every new IOSurface needs its pages imported, and each import costs BO slots and page-table
// entries in the kext. The cache below keeps eight and frees the least recently used one through BOFREE (which also
// drops its GPU mappings), so a long session does not leak them.
#include <IOKit/IOKitLib.h>
#include <sys/sysctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define kCdType        0x4E34384Eu
#define kCdHello       0
#define kCdBoCreate    3
#define kCdBoFree      4
#define kCdGemVa       5
#define kCdCtx         6
#define kCdSubmit      7
#define kCdWaitSeq     8
#define kCdImportHost  21
#define kCdImportPhys  23

#define kCdDomGtt      0x2u
#define kCdCpuAccess   (1u << 0)
#define kCdVaMap       1u
#define kCdVaExec      (1u << 3)
#define kCdCtxAlloc    1u
#define kCdHasFence    (1u << 0)
#define kCdIpGfx       1u   // PHX_AMDGPU_HW_IP_COMPUTE: keeps the copy off RADV's ring. The GFX ring is NOT an
                            // option: an INDIRECT_BUFFER there wedged the CP (RADV then reported "device is lost"
                            // after 50 s) both with and without ACQUIRE_MEM in front of the copy.

#define kCdSrcSlots    8u
#define kCdChunk       2027520u     // 176 rows (176 * 11520): 11 DMA packets per frame, below the 21-bit count.
                                    // The old 2-row chunk made 900 packets and cost ~4.8 ms per copy; the PM4
                                    // benchmark with 2 MiB packets measured 569 us for the same 20.7 MB.
#define kCdIbBytes     32768u        // 634 packets * 7 dwords = 17 752 bytes

typedef struct { uint64_t bo_size, alignment, domains, domain_flags; } CdGemCreate;
typedef struct { uint32_t handle, _pad, operation, flags; uint64_t va_address, offset_in_bo, map_size, tl_point;
                 uint32_t tl_out, num_syncobj; uint64_t fences; } CdGemVa;
typedef struct { uint32_t op, flags, ctx_id; int32_t priority; } CdCtx;
typedef struct { uint32_t _pad, flags; uint64_t va_start; uint32_t ib_bytes, ip_type, ip_instance, ring; } CdIb;
typedef struct { uint32_t abi, ctx_id, num_ibs, flags; uint32_t fence_handle, fence_offset; uint64_t reserved; } CdCs;

typedef struct {
    io_connect_t conn;
    uint32_t ctx;
    uint64_t ib_bo[2], fence_bo;
    mach_vm_address_t ib_cpu[2], fe_cpu;
    uint64_t va_ib[2], va_fence, va_base;
    int state;                       // 0 untried, 1 ready, -1 dead for this process
    int barrier;                     // NVMTL_CPDMA_BARRIER=1: emit ACQUIRE_MEM (L2 write-back) before the chain
    int vsync;                       // NVMTL_CPDMA_VSYNC=1: wait for the next VBL before flipping
    uint64_t dst_bo[2];
    uint64_t va_dst[2];
    uint64_t dst_phys[2];            // the physical addresses our BOs were imported from: a carve-out rebuild moves them
    uint32_t dst_pitch, dst_height;
    struct { void *base; size_t span; uint64_t bo, va; unsigned long long used; uint32_t sid; } src[kCdSrcSlots];
    unsigned nsrc;
    uint64_t va_free[kCdSrcSlots];   // VAs released by eviction; the slot index in `src` no longer names an address
    unsigned nfree;
    uint64_t va_next;                // next never-used VA slot, independent of the compacted array index
    unsigned long long use_tick, evictions, evict_busy;
    unsigned long long copies, fails, us_sum, us_max, flips_err;
    unsigned long long calls, gated, size_skip, surf_skip, busy_drop, ok, last_rc;
    unsigned long long rc9, rc10, rc11, rc12, rc13, rc14, rc15, rc16, rc17, rc18, rc100, rc200, rc251;
    unsigned long long reopens;
    uint64_t retry_at_us;            // a failed open is retried after this point, not remembered forever
    int quarantined;                 // a wait timed out: the IB/dst may still be read by the DMA engine
    uint64_t qseq;                   // fence of the submission that timed out
    unsigned qbuf;                   // destination buffer that submission was writing
    _Atomic int busy;
} CdState;

static CdState g_cd;

static double cd_now_us(void) { return (double)clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1e3; }

// Called on the serial scanout queue after a successful flip. GetInfo
// observes the actual latch, without reserving either buffer. Revalidate
// the destination in the copy path even after a successful observation.
void nvmtl_cpdma_wait_latch(void)
{
    const double deadline = cd_now_us() + 9000.0;
    do {
        uint64_t info[6];
        uint32_t count = 6;
        kern_return_t kr = IOConnectCallScalarMethod(g_sc.conn, 0x100, NULL, 0, info, &count);
        if (kr != kIOReturnNotReady) return;
        usleep(250);
    } while (cd_now_us() < deadline);
}

static kern_return_t cd_getinfo(uint64_t *inf, uint32_t *infc)
{
    const uint32_t capacity = *infc;
    for (int i = 0; i < 8; i++) {
        // IOKit treats the count as in/out, including on an unsuccessful call.
        *infc = capacity;
        kern_return_t kr = IOConnectCallScalarMethod(g_sc.conn, 0x100, NULL, 0, inf, infc);
        if (kr == KERN_SUCCESS && *infc != capacity) return kIOReturnBadArgument;
        if (kr != kIOReturnNotReady) return kr;
        if (i < 7) usleep(500);
    }
    return kIOReturnNotReady;
}

// The kext flag is the single switch; a sysctl read is cheap enough to do per frame and needs no WS restart.
static int cd_want(void)
{
    static int forced = -1;
    if (forced < 0) {
        const char *e = getenv("NVMTL_SCANOUT_CPDMA");
        forced = (e && *e && *e != '0') ? 1 : 0;
        if (forced) nvlog("cpdma: forced on by NVMTL_SCANOUT_CPDMA");
    }
    if (forced) return 1;
    int v = 0; size_t len = sizeof v;
    if (sysctlbyname("debug.phxfb_gpucopy", &v, &len, NULL, 0) != 0) return 0;
    return v ? 1 : 0;
}

static void cd_seqs(uint64_t seq, unsigned buf, unsigned npkt, uint64_t rw, kern_return_t fkr)
{
    static uint64_t ring[32];
    static unsigned n;
    ring[n++ & 31u] = seq;
    char b[700];
    int len = snprintf(b, sizeof b, "last %llu buf %u packets %u total %u rw 0x%llx flip 0x%x\n",
                       (unsigned long long)seq, buf, npkt, n, (unsigned long long)rw, fkr);
    for (unsigned i = 0; i < 32 && i < n; i++) {
        const unsigned k = (n - 1 - i) & 31u;
        len += snprintf(b + len, sizeof b - (size_t)len, "%llu\n", (unsigned long long)ring[k]);
    }
    int fd = open("/tmp/nvmtl.cpdma.seq", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    ssize_t w = write(fd, b, (size_t)len); (void)w;
    close(fd);
}

// The snapshot is for a human reading /tmp/nvmtl.cpdma, not for the frame path: writing it on every call costs three
// syscalls per frame (open+write+close) even while the copy is gated off, and WindowServer calls in here hundreds of
// times a second. 250 ms is far below any polling interval a reader uses and takes the cost off the frame budget.
static void cd_stat(void)
{
    static unsigned long long next_us;
    const unsigned long long now = (unsigned long long)cd_now_us();
    if (now < next_us) return;
    next_us = now + 250000ull;
    char b[700];
    int n = snprintf(b, sizeof b,
        "want %d state %d ctx %u pitch %u h %u barrier %d\n"
        "calls %llu ok %llu fails %llu last_rc %llu reopens %llu\n"
        "gated %llu size %llu surf %llu busy %llu\n"
        "copies %llu us avg %llu max %llu flips_err %llu srcs %u evict %llu busyevict %llu\n"
        "byrc 9:%llu 10:%llu 11:%llu 12:%llu 13:%llu 14:%llu 15:%llu 16:%llu 17:%llu 18:%llu 100:%llu 200:%llu 251:%llu\n",
        cd_want(), g_cd.state, g_cd.ctx, g_cd.dst_pitch, g_cd.dst_height, g_cd.barrier,
        g_cd.calls, g_cd.ok, g_cd.fails, g_cd.last_rc, g_cd.reopens,
        g_cd.gated, g_cd.size_skip, g_cd.surf_skip, g_cd.busy_drop,
        g_cd.copies, g_cd.copies ? g_cd.us_sum / g_cd.copies : 0, g_cd.us_max, g_cd.flips_err,
        g_cd.nsrc, g_cd.evictions, g_cd.evict_busy,
        g_cd.rc9, g_cd.rc10, g_cd.rc11, g_cd.rc12, g_cd.rc13, g_cd.rc14, g_cd.rc15,
        g_cd.rc16, g_cd.rc17, g_cd.rc18, g_cd.rc100, g_cd.rc200, g_cd.rc251);
    if (n <= 0) return;
    int fd = open("/tmp/nvmtl.cpdma", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    ssize_t w = write(fd, b, (size_t)n); (void)w;
    close(fd);
}

static uint64_t cd_bo(io_connect_t c, uint64_t size)
{
    CdGemCreate in = { size, 4096, kCdDomGtt, kCdCpuAccess };
    uint64_t out[4] = { 0 }; uint32_t oc = 4;
    if (IOConnectCallMethod(c, kCdBoCreate, NULL, 0, &in, sizeof in, out, &oc, NULL, NULL)) return 0;
    return out[0];
}

// The kext frees the BO's GPU mappings itself; a busy GPU refuses, and then the slot stays for the next frame.
static int cd_bo_free(io_connect_t c, uint64_t handle)
{
    uint64_t in[1] = { handle };
    kern_return_t kr = IOConnectCallMethod(c, kCdBoFree, in, 1, NULL, 0, NULL, NULL, NULL, NULL);
    if (kr == kIOReturnBusy) { g_cd.evict_busy++; return -1; }
    return kr == 0 ? 0 : -1;
}

static int cd_va(io_connect_t c, uint64_t handle, uint64_t va, uint64_t size, uint32_t flags)
{
    CdGemVa v; bzero(&v, sizeof v);
    v.handle = (uint32_t)handle; v.operation = kCdVaMap; v.flags = flags; v.va_address = va; v.map_size = size;
    kern_return_t kr = IOConnectCallMethod(c, kCdGemVa, NULL, 0, &v, sizeof v, NULL, NULL, NULL, NULL);
    if (kr) nvlog("cpdma: gemva handle %llu va 0x%llx size %llu flags 0x%x -> 0x%x",
                  (unsigned long long)handle, (unsigned long long)va, (unsigned long long)size, flags, kr);
    return kr == 0;
}

static uint64_t cd_import(io_connect_t c, void *base, size_t span, kern_return_t *krout)
{
    uint64_t in[4] = { (uint64_t)(uintptr_t)base, span, 0, 0 }, out[4] = { 0 }; uint32_t oc = 4;
    kern_return_t kr = IOConnectCallMethod(c, kCdImportHost, in, 4, NULL, 0, out, &oc, NULL, NULL);
    if (krout) *krout = kr;
    if (kr) return 0;
    return out[0];
}

// BO over the carve-out's own physical pages. The client mapping of the same memory is a BAR window, and importing it
// as host memory made the kext build GPU page tables from the BAR address instead of the RAM DCN scans, so every copy
// landed outside the buffer (a CPU marker written through the mapping survived minutes of copies).
static uint64_t cd_import_phys(io_connect_t c, uint64_t phys, size_t span, kern_return_t *krout)
{
    uint64_t in[4] = { phys, span, 0, 0 }, out[4] = { 0 }; uint32_t oc = 4;
    kern_return_t kr = IOConnectCallMethod(c, kCdImportPhys, in, 4, NULL, 0, out, &oc, NULL, NULL);
    if (krout) *krout = kr;
    if (kr) return 0;
    return out[0];
}

// Free the least recently used source; everything else stays hot, which is the common case (two surfaces).
static int cd_evict_one(void)
{
    if (!g_cd.nsrc) return -1;
    unsigned pick = 0;
    for (unsigned i = 1; i < g_cd.nsrc; i++)
        if (g_cd.src[i].used < g_cd.src[pick].used) pick = i;
    if (cd_bo_free(g_cd.conn, g_cd.src[pick].bo)) return -1;
    g_cd.evictions++;
    nvlog("cpdma: evicted src base %p (%u left)", g_cd.src[pick].base, g_cd.nsrc - 1);
    if (g_cd.nfree < kCdSrcSlots) g_cd.va_free[g_cd.nfree++] = g_cd.src[pick].va;
    g_cd.src[pick] = g_cd.src[g_cd.nsrc - 1];
    g_cd.nsrc--;
    return 0;
}

// Drop our kext client and every BO/VA created on it; the scan-out client stays as it is.
static void cd_close_conn(void)
{
    if (g_cd.conn) {
        for (int i = 0; i < 2; ++i)
            if (g_cd.ib_cpu[i]) IOConnectUnmapMemory64(g_cd.conn, (uint32_t)g_cd.ib_bo[i],
                                                       mach_task_self(), g_cd.ib_cpu[i]);
        if (g_cd.fe_cpu) IOConnectUnmapMemory64(g_cd.conn, (uint32_t)g_cd.fence_bo,
                                                mach_task_self(), g_cd.fe_cpu);
        IOServiceClose(g_cd.conn);
        g_cd.conn = 0;
    }
    g_cd.ctx = 0;
    g_cd.dst_bo[0] = g_cd.dst_bo[1] = 0;
    g_cd.ib_bo[0] = g_cd.ib_bo[1] = g_cd.fence_bo = 0;
    g_cd.ib_cpu[0] = g_cd.ib_cpu[1] = g_cd.fe_cpu = 0;
    g_cd.dst_pitch = g_cd.dst_height = 0;
    g_cd.nsrc = 0;
    g_cd.nfree = 0;      // SC-10: free-list and VA counter belong to the connection that owned them
    g_cd.va_next = 0;
    memset(g_cd.src, 0, sizeof g_cd.src);
    g_cd.state = 0;
}

// Drop both: the frame copy cannot run without either connection, and a fresh open rebuilds them together.
static void cd_drop(void)
{
    cd_close_conn();
    nvmtl_scanout_close();
}

static int cd_open(void *dst[2], uint32_t pitch, uint32_t height)
{
    (void)dst;   // CP DMA imports by physical address; no CPU mapping of the carve-out is needed
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
    if (!svc) return -1;
    io_connect_t c = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), kCdType, &c);
    IOObjectRelease(svc);
    if (kr) { nvlog("cpdma: IOServiceOpen 0x%x", kr); return -1; }
    g_cd.conn = c;

    uint64_t hi[4] = { 0 }; uint32_t hic = 4; uint64_t hin[2] = { 1, 1u << 8 };
    kr = IOConnectCallScalarMethod(c, kCdHello, hin, 2, hi, &hic);
    if (kr) { nvlog("cpdma: hello 0x%x", kr); cd_close_conn(); return -1; }

    CdCtx ctxin; bzero(&ctxin, sizeof ctxin); ctxin.op = kCdCtxAlloc;
    CdCtx ctxout; bzero(&ctxout, sizeof ctxout); size_t cosz = sizeof ctxout;
    kr = IOConnectCallStructMethod(c, kCdCtx, &ctxin, sizeof ctxin, &ctxout, &cosz);
    if (kr || !ctxout.op) { nvlog("cpdma: ctx 0x%x", kr); cd_close_conn(); return -1; }
    g_cd.ctx = ctxout.op;

    const size_t bytes = (size_t)pitch * height, span = (bytes + 4095) & ~(size_t)4095;
    g_cd.va_base = 0x3000000000ull;
    g_cd.va_ib[0] = g_cd.va_base;
    g_cd.va_ib[1] = g_cd.va_base + 0x8000;       // one IB per destination: the other may still be read by CP
    g_cd.va_fence = g_cd.va_base + 0x10000;
    for (int i = 0; i < 2; i++) g_cd.ib_bo[i] = cd_bo(c, kCdIbBytes);
    g_cd.fence_bo = cd_bo(c, 4096);
    if (!g_cd.ib_bo[0] || !g_cd.ib_bo[1] || !g_cd.fence_bo) { nvlog("cpdma: ib/fence bo"); cd_close_conn(); return -1; }
    for (int i = 0; i < 2; i++)
        if (!cd_va(c, g_cd.ib_bo[i], g_cd.va_ib[i], kCdIbBytes, kCdVaExec)) { nvlog("cpdma: ib va %d", i); cd_close_conn(); return -1; }
    if (!cd_va(c, g_cd.fence_bo, g_cd.va_fence, 4096, 0)) { nvlog("cpdma: fence va"); cd_close_conn(); return -1; }

    mach_vm_size_t sz = 0;
    for (int i = 0; i < 2; i++) {
        kr = IOConnectMapMemory64(c, (uint32_t)g_cd.ib_bo[i], mach_task_self(), &g_cd.ib_cpu[i], &sz, kIOMapAnywhere);
        if (kr || !g_cd.ib_cpu[i] || sz < kCdIbBytes) { nvlog("cpdma: ib map %d 0x%x", i, kr); cd_close_conn(); return -1; }
    }
    kr = IOConnectMapMemory64(c, (uint32_t)g_cd.fence_bo, mach_task_self(), &g_cd.fe_cpu, &sz, kIOMapAnywhere);
    if (kr || !g_cd.fe_cpu || sz < 4096) { nvlog("cpdma: fence map 0x%x", kr); cd_close_conn(); return -1; }

    // dst[i] = carve-out buffer i, imported by PHYSICAL address. The client mapping of the same memory is a BAR window
    // (phys 0x782000000 is reached at BAR 0x8b2000000), so a host import made the kext build the GPU page tables from
    // the BAR address and every copy landed outside the buffer — a CPU marker written through the mapping survived
    // minutes of copies. BOIMPORTPHYS (ABI 1.13) names the real pages; vmMap() then gets the same physical address
    // DCN scans, and 0x8004000000 is not an option because that is DCN's address, not a GPU VM address.
    for (int i = 0; i < 2; i++) {
        kern_return_t pkr = 0;
        g_cd.dst_bo[i] = g_sc.info.phys[i] ? cd_import_phys(c, g_sc.info.phys[i], span, &pkr) : 0;
        if (!g_cd.dst_bo[i]) {
            // SC-08: never fall back to a host import here. For the carve-out the host mapping is a BAR window, so a
            // host BO points outside the memory DCN scans; the copy would "succeed" and land nowhere. Refuse the
            // backend instead and let the kext keep the CPU path.
            nvlog("cpdma: phys import %d failed 0x%x, refusing (a host import would point outside the carve-out)",
                  i, pkr);
            cd_close_conn(); return -1;
        }
        const char *how = "phys";
        if (!g_cd.dst_bo[i]) { nvlog("cpdma: dst import %d", i); cd_close_conn(); return -1; }
        g_cd.va_dst[i] = 0x2000000000ull + (uint64_t)i * ((span + 0xFFFFull) & ~0xFFFFull);
        if (!cd_va(c, g_cd.dst_bo[i], g_cd.va_dst[i], span, 0)) { nvlog("cpdma: dst va %d", i); cd_close_conn(); return -1; }
        g_cd.dst_phys[i] = g_sc.info.phys[i];
        nvlog("cpdma: dst %d %s phys 0x%llx bo %llu va 0x%llx span %zu", i, how,
              (unsigned long long)g_sc.info.phys[i],
              (unsigned long long)g_cd.dst_bo[i], (unsigned long long)g_cd.va_dst[i], span);
    }
    g_cd.dst_pitch = pitch;
    g_cd.dst_height = height;
    {
        const char *b = getenv("NVMTL_CPDMA_BARRIER");
        g_cd.barrier = (b && *b && *b != '0') ? 1 : 0;
        if (g_cd.barrier) nvlog("cpdma: ACQUIRE_MEM L2 write-back enabled by NVMTL_CPDMA_BARRIER");
        const char *v = getenv("NVMTL_CPDMA_VSYNC");
        g_cd.vsync = (v && *v && *v != '0') ? 1 : 0;
        if (g_cd.vsync) nvlog("cpdma: flip is aligned to the VBL tick by NVMTL_CPDMA_VSYNC");
    }
    nvlog("cpdma: ready ctx %u, %ux%u pitch %u, src slots %u", g_cd.ctx, pitch / 4, height, pitch, kCdSrcSlots);
    return 0;
}

// Copies go straight to memory (SRC_SEL/DST_SEL = 0). Setting SRC_SEL=3 was tried and does NOT mean "read through
// L2" on this chip: the DMA returned a rainbow-striped pattern instead of the frame (verified by dumping the
// destination with phxdump), so the L2-coherent path Mesa uses is unavailable here.
//
// An ACQUIRE_MEM (GL2_INV|GL2_WB) in front of the chain was implemented and tested as Mesa's fallback for
// !cp_dma_use_L2: on the compute ring the IB was retired without the copies landing, and on the GFX ring the same
// packet wedged the CP (RADV: "fence still pending after 50013 ms ... the device is lost", reboot required). The
// encoding matches ac_cmdbuf_cp.c (GFX10+: engine_sel|coher_cntl, size, size_hi, base, base_hi, poll_interval,
// gcr_cntl — the GCR word last), so the ring/IB combination is the problem, not the barrier bits. It is emitted only
// when NVMTL_CPDMA_BARRIER=1 is set in WindowServer's environment: with the destination finally reachable through
// BOIMPORTPHYS the earlier failures have to be re-measured, not assumed.
#define kCdDmaControl 0u

// ACQUIRE_MEM write-back + invalidate of L2 before the chain (GL2_INV|GL2_WB, bits 14 and 15 of GCR_CNTL, the last
// dword on GFX10+). RADV renders through L2, so without it the DMA can read a row that is still dirty in L2 — that is
// exactly the single stale line we saw before.
static uint32_t *cd_emit_barrier(uint32_t *w)
{
    *w++ = (3u << 30) | (0x58u << 8) | (6u << 16);
    *w++ = 0;             // engine_sel 0 (compute ring), coher_cntl 0
    *w++ = 0xffffffffu;   // coher_size
    *w++ = 0xffu;         // coher_size_hi (compute; the GFX queue uses 0xffffff on GFX11)
    *w++ = 0;             // coher_base_lo
    *w++ = 0;             // coher_base_hi
    *w++ = 0x0Au;         // poll_interval
    *w++ = 0xC000u;       // GL2_INV | GL2_WB
    return w;
}

// one PM4 DMA_DATA packet: header, CONTROL, SRC_LO, SRC_HI, DST_LO, DST_HI, COMMAND|BYTE_COUNT[20:0]
static uint32_t *cd_emit(uint32_t *w, uint64_t src, uint64_t dst, uint32_t bytes, int last)
{
    *w++ = (3u << 30) | (0x50u << 8) | (5u << 16);
    // Only the last packet drains the DMA chain before the submission fence.
    *w++ = kCdDmaControl | (last ? (1u << 31) : 0u);
    *w++ = (uint32_t)src;
    *w++ = (uint32_t)(src >> 32);
    *w++ = (uint32_t)dst;
    *w++ = (uint32_t)(dst >> 32);
    *w++ = bytes & 0x1FFFFFu;
    return w;
}

// A timed-out DMA still owns its destination. Retire it even while gpucopy is off: the CPU path is blocked by
// fCarveDmaBusy, so stopping submissions must not stop the release.
static void cd_service_quarantine(void)
{
    if (!g_cd.quarantined || !g_cd.conn) return;
    uint64_t w[3] = { g_cd.qseq, 0, 0 }; uint32_t wc = 3;
    kern_return_t kr = IOConnectCallScalarMethod(g_cd.conn, kCdWaitSeq, w, 3, w, &wc);
    if (kr || w[0]) return;
    uint64_t in[2] = { g_cd.qbuf, 0 };   // the fence retired: the kext may hand the buffer to the CPU path again
    if (IOConnectCallScalarMethod(g_sc.conn, 0x104, in, 2, NULL, NULL)) return;
    g_cd.quarantined = 0;
    nvlog("cpdma: quarantine cleared, fence %llu retired", (unsigned long long)g_cd.qseq);
}

// Which surface the display pipe shows now and showed before, for the caller that picks the frame out of a part.
int nvmtl_cpdma_pipe(uint32_t *now, uint32_t *prev)
{
    if (!now || !prev) return -1;
    if (!atomic_exchange(&g_cd.busy, 1)) {
        cd_service_quarantine();
        atomic_store(&g_cd.busy, 0);
    }
    if (g_sc.state != 1 && nvmtl_scanout_ensure()) return -1;
    uint64_t ids[2] = { 0, 0 }; uint32_t cnt = 2;
    if (IOConnectCallScalarMethod(g_sc.conn, 0x103, NULL, 0, ids, &cnt)) {
        // the connection may have died with the old WindowServer: drop it and let the next call re-open
        nvmtl_scanout_close();
        return -1;
    }
    *now = (uint32_t)ids[0];
    *prev = (uint32_t)ids[1];
    return 0;
}

// VBL tick as the kext counts it (debug.phxfb_vbl_n). Flipping right after the copy can land in the middle of a scan,
// which shows up as tearing or as an uneven frame rhythm; waiting for the next tick makes the swap land on a boundary.
static uint64_t cd_vbl(void)
{
    uint64_t v = 0; size_t n = sizeof v;
    if (sysctlbyname("debug.phxfb_vbl_n", &v, &n, NULL, 0) != 0) return 0;
    return v;
}

static void cd_wait_vbl(void)
{
    const uint64_t v0 = cd_vbl();
    if (!v0) return;
    for (int i = 0; i < 100; i++) {   // at most ~20 ms, then flip anyway rather than stall the queue
        if (cd_vbl() != v0) return;
        usleep(200);
    }
}

int nvmtl_cpdma_copy(void *srcbase, size_t srcpitch, uint32_t surfID, uint32_t pixelFormat)
{
    static _Atomic int entered;
    if (atomic_fetch_add(&entered, 1) < 4)
        nvlog("cpdma: enter base %p pitch %zu surf 0x%x", srcbase, srcpitch, surfID);
    g_cd.calls++;
    if (!cd_want()) { g_cd.gated++; cd_stat(); return -1; }
    if (!srcbase) { g_cd.size_skip++; cd_stat(); return -1; }
    if (atomic_exchange(&g_cd.busy, 1)) { g_cd.busy_drop++; cd_stat(); return -1; }
    cd_service_quarantine();
    if (g_cd.quarantined) {
        atomic_store(&g_cd.busy, 0); g_cd.fails++; g_cd.last_rc = 251; g_cd.rc251++; cd_stat(); return -1;
    }
    if (g_cd.state != 1) {
        // A failed open used to be final for the life of the process. WindowServer can start while the carve-out is
        // still off, and after a WindowServer restart the old connection is gone with the old process; retry instead
        // of answering "dead" until the plugin is unloaded.
        if (g_cd.retry_at_us && (uint64_t)cd_now_us() < g_cd.retry_at_us) {
            atomic_store(&g_cd.busy, 0); g_cd.fails++; g_cd.last_rc = 14; g_cd.rc14++; cd_stat(); return -1;
        }
        cd_close_conn();
        if (nvmtl_scanout_ensure()) {
            g_cd.retry_at_us = (uint64_t)(cd_now_us() + 1000000.0);
            atomic_store(&g_cd.busy, 0); g_cd.fails++; g_cd.last_rc = 13; g_cd.rc13++; cd_stat(); return -1;
        }
        if (cd_open(NULL, g_sc.info.pitch, g_sc.info.height)) {
            g_cd.retry_at_us = (uint64_t)(cd_now_us() + 1000000.0);
            atomic_store(&g_cd.busy, 0); g_cd.fails++; g_cd.rc13++; cd_stat(); return -1;
        }
        g_cd.retry_at_us = 0;
        g_cd.reopens++;
        nvlog("cpdma: opened (reopen #%llu)", g_cd.reopens);
        g_cd.state = 1;
    }
    if (srcpitch != g_cd.dst_pitch) {       // a row mismatch would shear the picture
        g_cd.size_skip++; atomic_store(&g_cd.busy, 0); cd_stat(); return -1;
    }
    {
        // the display pipe tells us which IOSurface it is about to show: a 2880x1800 texture that merely lands in this
        // command buffer (wallpaper, backdrop, a full-screen window) is not the frame
        uint64_t ids[2] = { 0, 0 }; uint32_t ic = 2;
        if (IOConnectCallScalarMethod(g_sc.conn, 0x103, NULL, 0, ids, &ic) == KERN_SUCCESS) {
            const uint32_t now = (uint32_t)ids[0], prev = (uint32_t)ids[1];
            if (!surfID || surfID != now) {
                g_cd.surf_skip++;
                if (g_cd.surf_skip <= 4 || g_cd.surf_skip % 5000 == 0)
                    nvlog("cpdma: skip surface 0x%x (pipe has 0x%x/0x%x), %llu skipped", surfID, now, prev, g_cd.surf_skip);
                atomic_store(&g_cd.busy, 0); cd_stat(); return -1;
            }
        }
    }
    // Info is six u64: phys[2], size, then pitch|height<<32, readIndex|writeIndex<<32, active|reserved<<32.
    // inf[5] & 1 is *active*, not the write index: taking it made every copy land in buffer 1.
    uint64_t inf[6] = { 0 }; uint32_t infc = 6;
    kern_return_t gkr = cd_getinfo(inf, &infc);
    if (gkr != KERN_SUCCESS) {
        // kIOReturnNotReady means the previous flip has not latched: with double buffering there is no free buffer.
        // That is a skipped frame, not a dead client — do not tear the connection down.
        if (gkr == kIOReturnNotReady) {
            g_cd.fails++; g_cd.last_rc = 16; g_cd.rc16++; atomic_store(&g_cd.busy, 0); cd_stat(); return -1;
        }
        // After a WindowServer restart the kext can answer "not ready" until the carve-out is re-armed, and a
        // connection opened in that state stays useless. Drop the whole client so the next frame re-opens both the
        // scan-out connection and our BOs; the kext re-arms the carve-out when the new client opens.
        g_cd.fails++; g_cd.last_rc = 12; g_cd.rc12++;
        if (g_cd.fails < 4 || g_cd.fails % 1000 == 0)
            nvlog("cpdma: GetInfo failed, reopening the scan-out client (reopens %llu)", g_cd.reopens);
        cd_drop();
        g_cd.retry_at_us = (uint64_t)(cd_now_us() + 1000000.0);
        atomic_store(&g_cd.busy, 0); cd_stat(); return -1;
    }
    const unsigned bufidx = (unsigned)((inf[4] >> 32) & 1u);
    if (inf[0] != g_cd.dst_phys[0] || inf[1] != g_cd.dst_phys[1] ||
        (uint32_t)inf[3] != g_cd.dst_pitch || (uint32_t)(inf[3] >> 32) != g_cd.dst_height ||
        inf[2] < (uint64_t)g_cd.dst_pitch * g_cd.dst_height || (inf[4] >> 32) > 1) {
        // The carve-out was rebuilt (switched off/on, a mode change): our BOs name the old pages, and the whitelist in
        // PhxBringup names the new ones. Drop everything and import again on the next frame.
        nvlog("cpdma: carve-out moved 0x%llx/0x%llx -> 0x%llx/0x%llx, reopening",
              (unsigned long long)g_cd.dst_phys[0], (unsigned long long)g_cd.dst_phys[1],
              (unsigned long long)inf[0], (unsigned long long)inf[1]);
        cd_drop();
        g_cd.retry_at_us = (uint64_t)(cd_now_us() + 1000000.0);
        g_cd.fails++; g_cd.last_rc = 15; g_cd.rc15++; atomic_store(&g_cd.busy, 0); cd_stat(); return -1;
    }
    {
        static _Atomic unsigned long long bn;
        const unsigned long long n = atomic_fetch_add(&bn, 1);
        if (n < 8 || n % 500 == 0)
            nvlog("cpdma: buf %u read %u write %u surf 0x%x", bufidx, (unsigned)(inf[4] & 1u), bufidx, surfID);
    }

    const size_t bytes = (size_t)g_cd.dst_pitch * g_cd.dst_height;
    const size_t span = (bytes + 4095) & ~(size_t)4095;
    // SC-06: one DMA_DATA packet per kCdChunk; 7 dwords each. A larger mode must be refused before the first write,
    // not allowed to run past the 32 KiB IB (3840x2160 needs 1440 packets = 40 320 bytes).
    const size_t packets = (bytes + kCdChunk - 1) / kCdChunk;
    if (packets * 28 + 64 > kCdIbBytes) {
        g_cd.fails++; g_cd.last_rc = 18; g_cd.rc18++;
        if (g_cd.fails < 4) nvlog("cpdma: %zux%zu needs %zu packets (%zu bytes), IB is %u: refused",
                                  (size_t)g_cd.dst_pitch / 4, (size_t)g_cd.dst_height, packets, packets * 28, kCdIbBytes);
        atomic_store(&g_cd.busy, 0); cd_stat(); return -1;
    }

    // source pages: imported once per surface allocation, evicted (BOFREE) when the cache is full
    uint64_t va_src = 0;
    for (unsigned i = 0; i < g_cd.nsrc; i++) {
        if (g_cd.src[i].base == srcbase && g_cd.src[i].span == span && g_cd.src[i].sid == surfID) {
            va_src = g_cd.src[i].va;
            g_cd.src[i].used = ++g_cd.use_tick;
            break;
        }
    }
    if (!va_src) {
        if (g_cd.nsrc == kCdSrcSlots && cd_evict_one()) {
            g_cd.fails++; g_cd.last_rc = 9; g_cd.rc9++; atomic_store(&g_cd.busy, 0); cd_stat(); return -1;
        }
        kern_return_t ikr = 0;
        uint64_t bo = cd_import(g_cd.conn, srcbase, span, &ikr);
        if (!bo) {
            g_cd.fails++; g_cd.last_rc = 10; g_cd.rc10++; atomic_store(&g_cd.busy, 0);
            if (g_cd.fails < 4 || g_cd.fails % 1000 == 0)
                nvlog("cpdma: src import fail base %p mod %llu span %zu kr 0x%x (srcs %u)",
                      srcbase, (unsigned long long)((uintptr_t)srcbase & 4095), span, ikr, g_cd.nsrc);
            cd_stat(); return -1;
        }
        // A VA freed by eviction is reused first; otherwise take a slot that has never been used. The array index is
        // NOT an address: `src[pick] = src[nsrc-1]` moves a live entry and leaves its old index free, so `nsrc * span`
        // named an address that the moved BO already owns (the kext then refuses GEMVA).
        if (g_cd.nfree) va_src = g_cd.va_free[--g_cd.nfree];
        else va_src = g_cd.va_base + 0x100000000ull + (uint64_t)g_cd.va_next++ * span;
        if (!cd_va(g_cd.conn, bo, va_src, span, 0)) {
            cd_bo_free(g_cd.conn, bo);
            g_cd.fails++; g_cd.last_rc = 11; g_cd.rc11++; atomic_store(&g_cd.busy, 0); cd_stat(); return -1;
        }
        g_cd.src[g_cd.nsrc].base = srcbase;
        g_cd.src[g_cd.nsrc].span = span;
        g_cd.src[g_cd.nsrc].bo = bo;
        g_cd.src[g_cd.nsrc].va = va_src;
        g_cd.src[g_cd.nsrc].sid = surfID;
        g_cd.src[g_cd.nsrc].used = ++g_cd.use_tick;
        g_cd.nsrc++;
    }

    // Acquire the destination before the IB names it: the kext must know the buffer is GPU-owned from submission,
    // not only after a timeout, or its CPU copy can write the same pages while the DMA is in flight.
    uint64_t own[3] = { bufidx, 1, surfID };
    kern_return_t okr = IOConnectCallScalarMethod(g_sc.conn, 0x104, own, 3, NULL, NULL);
    if (okr) {
        g_cd.fails++; g_cd.last_rc = 17; g_cd.rc17++; atomic_store(&g_cd.busy, 0); cd_stat(); return -1;
    }
    g_sc.hb_ok = 0;   // a new copy is in flight: do not refresh the idle heartbeat until its flip lands

    const unsigned ibidx = bufidx & 1u;
    uint32_t *w = (uint32_t *)g_cd.ib_cpu[ibidx];
    if (g_cd.barrier) w = cd_emit_barrier(w);
    for (size_t off = 0; off < bytes; off += kCdChunk) {
        const uint32_t n = (bytes - off) < kCdChunk ? (uint32_t)(bytes - off) : kCdChunk;
        w = cd_emit(w, va_src + off, g_cd.va_dst[bufidx & 1u] + off, n, n == bytes - off);
    }
    const uint32_t ib_bytes = (uint32_t)((uintptr_t)w - (uintptr_t)g_cd.ib_cpu[ibidx]);
    // The kext's flushBos() skips host imports and, when enabled, flushes every BO it owns (77 MB a frame, 4 fps).
    // The IB is the only structure the CPU writes, and CP reads it from DRAM: write it back here, per cache line.
    for (uint32_t o = 0; o < ib_bytes; o += 64)
        __asm__ __volatile__("clflush (%0)" ::"r"((const char *)g_cd.ib_cpu[ibidx] + o) : "memory");
    __asm__ __volatile__("mfence" ::: "memory");

    CdCs cin; bzero(&cin, sizeof cin);
    cin.abi = 1; cin.ctx_id = g_cd.ctx; cin.num_ibs = 1; cin.flags = kCdHasFence;
    cin.fence_handle = (uint32_t)g_cd.fence_bo; cin.fence_offset = 0;
    CdIb ib; bzero(&ib, sizeof ib);
    ib.va_start = g_cd.va_ib[ibidx]; ib.ib_bytes = ib_bytes; ib.ip_type = kCdIpGfx;
    unsigned char struc[sizeof(CdCs) + sizeof(CdIb)];
    memcpy(struc, &cin, sizeof cin); memcpy(struc + sizeof cin, &ib, sizeof ib);

    // One-shot dump of the source pages, for comparing the frame we read against the frame that lands in the carve-out:
    // touch /tmp/nvmtl.dumpsrc and the next copy writes exactly the bytes it is about to send.
    {
        static _Atomic int dumped;
        if (bufidx == 0 && !atomic_load(&dumped) && access("/tmp/nvmtl.dumpsrc", F_OK) == 0) {
            atomic_store(&dumped, 1);
            int fd = open("/tmp/nvmtl.src.raw", O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (fd >= 0) {
                const char *p = (const char *)srcbase;
                size_t left = bytes;
                while (left) {
                    ssize_t n = write(fd, p, left);
                    if (n <= 0) break;
                    p += n; left -= (size_t)n;
                }
                close(fd);
                nvlog("cpdma: source dumped, surf 0x%x %zu bytes", surfID, bytes);
            }
        }
    }
    const double t0 = cd_now_us();
    uint64_t so[1] = { 0 }; uint32_t soc = 1;
    kern_return_t kr = IOConnectCallMethod(g_cd.conn, kCdSubmit, NULL, 0, struc, sizeof struc, so, &soc, NULL, NULL);
    if (kr) {
        own[1] = 0;   // nothing was submitted: hand the buffer back
        IOConnectCallScalarMethod(g_sc.conn, 0x104, own, 2, NULL, NULL);
        g_cd.fails++; g_cd.last_rc = 100 + kr; g_cd.rc100++; atomic_store(&g_cd.busy, 0);
        if (g_cd.fails < 4) nvlog("cpdma: submit 0x%x", kr);
        cd_stat(); return -1;
    }
    uint64_t win[3] = { so[0], 50000000ull, 0 }; uint32_t woc = 3;   // 50 ms is plenty for 20 MB
    kr = IOConnectCallScalarMethod(g_cd.conn, kCdWaitSeq, win, 3, win, &woc);
    // doWaitSeq returns kIOReturnSuccess whether or not the fence moved; out[0] is the busy flag (PhxBringup.cpp:
    // a->scalarOutput[0] = retired < target). A timed-out copy may still be running: quarantine the queue and keep
    // the destination owned by the GPU (0x104 was set before submit) until its fence retires.
    if (kr || win[0]) {
        g_cd.quarantined = 1; g_cd.qseq = so[0]; g_cd.qbuf = bufidx;
        atomic_store(&g_cd.busy, 0);
        {
            uint64_t rdy[1] = { 0 };   // the GPU backend is not producing frames: let the kext take the CPU path
            IOConnectCallScalarMethod(g_sc.conn, 0x105, rdy, 1, NULL, NULL);
        }
        g_cd.fails++; g_cd.last_rc = kr ? 200 + kr : 250; g_cd.rc200++;
        if (g_cd.fails < 4) nvlog("cpdma: wait 0x%x (%llu), quarantined seq %llu",
                                  kr, (unsigned long long)so[0], (unsigned long long)g_cd.qseq);
        cd_stat(); return -1;
    }

    // Self-check, once per buffer: did the DMA really write the carve-out? The thin line sits at row 495 (~5.44 MiB),
    // so the sample windows are start, row 495, middle and end. A copy into nowhere matches almost none of them.
    {
        static _Atomic int checked[2];
        const unsigned cbi = bufidx & 1u;
        if (!atomic_load(&checked[cbi]) && g_sc.map[cbi] && srcbase) {
            atomic_store(&checked[cbi], 1);
            const uint8_t *s = (const uint8_t *)srcbase;
            const uint8_t *d = (const uint8_t *)g_sc.map[cbi];
            const char *full = getenv("NVMTL_CPDMA_VERIFY_FULL");
            if (full && *full && *full != '0') {
                // Controlled test only: the source must not change while the DMA runs. Anything short of a full match
                // means the copy is wrong, including 99.9 % (that is ~20 KB, nearly two OLED rows). A confirmed copy
                // still flips: the frame is good, there is no reason to hide it.
                size_t same = 0;
                for (size_t i = 0; i < bytes; i++) same += s[i] == d[i];
                nvlog("cpdma: FULL VERIFY dst %u: %zu of %zu bytes (%s)", bufidx, same, bytes,
                      same == bytes ? "100% match" : "MISMATCH");
                if (same != bytes) {
                    // The DMA retired, so the buffer is safe to hand back even though the data is wrong; leaving it
                    // owned would stop the CPU path forever (fCarveDmaBusy gates every frame).
                    own[1] = 0;
                    IOConnectCallScalarMethod(g_sc.conn, 0x104, own, 2, NULL, NULL);
                    atomic_store(&g_cd.busy, 0);
                    cd_stat(); return -1;
                }
            } else {
                const size_t win = 64u << 10;
                const size_t offs[4] = {
                    0,
                    (size_t)g_cd.dst_pitch * 495,
                    (bytes / 2) & ~(size_t)63,
                    bytes > win ? bytes - win : 0
                };
                int landed = 1;
                size_t sn[4], ss[4];
                for (int w = 0; w < 4; w++) {
                    const size_t off = offs[w] < bytes ? offs[w] : 0;
                    const size_t n = (bytes - off) < win ? (bytes - off) : win;
                    size_t same = 0;
                    for (size_t i = 0; i < n; i++) same += s[off + i] == d[off + i];
                    if (same < n * 95 / 100) landed = 0;
                    sn[w] = n; ss[w] = same;
                }
                nvlog("cpdma: verify dst %u: start %zu/%zu, row495 %zu/%zu, mid %zu/%zu, end %zu/%zu (%s)",
                      bufidx, ss[0], sn[0], ss[1], sn[1], ss[2], sn[2], ss[3], sn[3],
                      landed ? "all windows landed" : "COPY DID NOT LAND");
            }
        }
    }
    // show it: the kext skips both the copy and the flip while gpucopy is set, so this is the only place the pipe
    // advances, and it can never show a buffer the copy has not finished writing. The surface can be a frame or two
    // behind the pipe when the compositor runs ahead (HiDPI made that visible); a late frame is still better than a
    // frozen panel, so the flip is unconditional - the picker already limits the age.
    if (g_cd.vsync) cd_wait_vbl();
    kern_return_t fkr = nvmtl_scanout_flip(pixelFormat);
    if (fkr) {
        g_cd.flips_err++;
        if (g_cd.flips_err < 4) nvlog("cpdma: flip 0x%x", fkr);
    }
    g_sc.hb_ok = fkr ? 0 : 1;   // the idle timer keeps confirming only after a completed copy+flip
    {
        // Handshake with the kext: only a completed copy+flip keeps the CPU path off.
        uint64_t rdy[1] = { fkr ? 0 : 1 };
        IOConnectCallScalarMethod(g_sc.conn, 0x105, rdy, 1, NULL, NULL);
    }
    own[1] = 0;   // the DMA has retired: the kext may hand this buffer to the CPU path again
    IOConnectCallScalarMethod(g_sc.conn, 0x104, own, 2, NULL, NULL);
    const double dt = cd_now_us() - t0;
    cd_seqs(so[0], bufidx, ib_bytes / 28, inf[4], fkr);
    g_cd.copies++;   // a landed DMA copy, whether or not the flip was accepted
    if (!fkr) g_cd.ok++;
    g_cd.us_sum += (unsigned long long)dt;
    if (dt > g_cd.us_max) g_cd.us_max = (unsigned long long)dt;
    g_cd.last_rc = fkr ? 19 : 0;
    if (g_cd.copies <= 4 || g_cd.copies % 120 == 0)
        nvlog("cpdma: copy %llu surf 0x%x buf %u %.0f us (avg %llu, max %llu), fails %llu, srcs %u",
              g_cd.copies, surfID, bufidx, dt, g_cd.us_sum / g_cd.copies, g_cd.us_max, g_cd.fails, g_cd.nsrc);
    cd_stat();
    atomic_store(&g_cd.busy, 0);
    return fkr ? -1 : 0;
}
