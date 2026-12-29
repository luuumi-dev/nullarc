// PhxFB: the 780M's display as an IOFramebuffer that PhxAccel (NMXAccel) composites for WindowServer.
// Like NullMoth's NMIntelFB (phase 1), it takes over the mode the firmware (GOP) already lit, at boot in place of the
// firmware framebuffer (IONDRV), and writes nothing to the display engine: the scan-out surface is the boot console's
// (IOPlatformExpert::getConsoleInfo), the accelerator's display pipe copies each finished frame into a write-combined CPU
// mapping of it, and a timer at the panel's refresh (measured on the display engine, measureRefresh) stands in for the VBL
// interrupt WindowServer paces an accelerated display on.
#include <IOKit/IOLib.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/graphics/IODisplay.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <pexpert/pexpert.h>
#include <kern/thread_call.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IORangeAllocator.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <libkern/OSAtomic.h>
#include <sys/sysctl.h>
#include "phxbl.h"
#include "phx_panel_timing.h"
#include "nvrm_vram_abi.h"
#include "nvrm_gpuva_abi.h"

extern "C" int phxAccelSurfaceReadAcquire(uint32_t id);
extern "C" void phxAccelSurfaceReadRelease(uint32_t id);

void phxAgdcInstall();   // phxagdc.cpp: the AppleGraphicsDeviceControl that reports this panel (debug.phxagdc)
void phxAgdcRemove();
void phxHoldInit(IOService *fb, unsigned bootHoldSec);   // phxagdc.cpp: debug.phxfb_hold keeps this framebuffer (and so the GPU) busy

#define PFBLOG(fmt, ...) IOLog("PhxFB: " fmt "\n", ##__VA_ARGS__)
// experiment switches without a rebuild: `sudo nvram phxfb-x=<n>` (read at start, kept). bit 0: panel reported as external.
static uint32_t gPhxX = 0;
static volatile SInt32 gTrace = 0;
// the per-call trace is a debugging aid: off unless NVRAM phxfb-x has bit 1 set (nvram phxfb-x=2), it costs kernel log
// traffic on every WindowServer poll
#define PTR(fmt, ...) do { if ((gPhxX & 2) && OSIncrementAtomic(&gTrace) < 600) IOLog("PhxFB: [t] " fmt "\n", ##__VA_ARGS__); } while (0)

static int gAlias = 1;
static int gWbScanout = 0;   // debug.phxfb_wb: map the scan-out write-back and let the accelerator flush it
// debug.phxfb_cache: try a write-back CPU view of the carve-out pages instead of the write-combining BAR window.
// A frame copy into cached contiguous RAM measured 1414 us against ~28 ms through the BAR, so the attribute is the
// whole cost; 0 keeps the old mapping and works as the fallback.
static int gCarveCache;
// debug.phxfb_cursor: 1 = take the cursor over as a HUBP0 plane (WindowServer then stops baking it into the frame),
// 0 = answer kIOReturnUnsupported and let IOFramebuffer draw the software cursor, exactly as before.
static int gCursor;
static void phxfbSetPoolScan(int on);
static bool phxfbSetCarveOut(int on);
extern "C" void phxIopShadowInvalidate(void);   // nvrm-accel.cpp: the dirty path keeps one shadow per buffer
static int gPoolScan;
static int gCarveOut;
// 1 = the userspace copy test owns both carve-out buffers: the accelerator's flip no longer swaps them (a manual
// userspace flip still does), so a GPU fill can be checked without WindowServer overwriting the target
static int gUcFreeze;
// 1 = the userspace accelerator (nvmtl) copies each frame into the carve-out with the GPU; the accelerator's display
// pipe then skips its own CPU copy and only shows the buffer. Set together with NVMTL_SCANOUT_GPU=1 in the plugin.
static int gGpuCopy;
// Explicit display arena ownership, not a search: PhxBringup reserves the range and publishes it; setCarveOut refuses
// without it and still checks the reserved map. The 63 MiB arena below the slow VRAM boundary holds buffer 0 at +0,
// buffer 1 at +20 MiB and the cursor at +56 MiB.
static int gArenaMiB;
#define kDisplayArenaMiB 63ull
static constexpr uint64_t kCarveStride = 0x1400000ull;   // 20 MiB: just past one 20,736,000-byte frame, keeps both slots low
static constexpr uint64_t kCursorOff  = 0x3800000ull;    // +56 MiB: after buffer 1, before PSP TMR at 0x8000000
static constexpr bool phxFrameFitsSlot(uint64_t bytes) {
    return bytes && bytes <= kCarveStride && bytes <= kCursorOff - kCarveStride;
}
static_assert(kCarveStride % PAGE_SIZE == 0 && kCursorOff >= 2 * kCarveStride, "invalid scanout layout");
// DCN 3.1.4 HUBP SURFACE_PIXEL_FORMAT codes (hubp2_program_pixel_format); the field is the low 5 bits of
// HUBPREQ0_DCSURF_SURFACE_CONFIG. The display surface's IOSurface format decides which one HUBP must scan.
static constexpr uint32_t kHubpSurfFormatMask = 0x1fu;
static uint32_t phxHubpFormatForPixelFormat(uint32_t pixelFormat) {
    if (pixelFormat == 0x6c313072u) return 0x0au;   // 'l10r' packed ARGB2101010
    if (pixelFormat == 0x42475241u) return 0x08u;   // 'BGRA' ARGB8888
    return 0;
}
// BackendController handshake: gpucopy=1 is a REQUEST, not an order. The userspace plugin must confirm that its first
// copy+flip actually reached the panel; until then the kext keeps a 500 ms window, and if no confirmation arrives it
// restores the CPU copy by itself. Without this any plugin failure (missing BO, no surface, stuck worker) froze the
// display for good.
// A single absolute deadline covers startup and completed flips. A reader
// must never subtract a concurrent, newer heartbeat from its older timestamp.
static uint64_t gGpuDeadlineNs;
static bool phxRenewGpu(uint64_t now) {
    uint64_t old = __atomic_load_n(&gGpuDeadlineNs, __ATOMIC_ACQUIRE);
    const uint64_t next = now + 1000000000ull;
    while (old) {
        if (__atomic_compare_exchange_n(&gGpuDeadlineNs, &old, next, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
        if (old >= next) return true;
    }
    return false;
}
static bool phxExpireGpu(uint64_t deadline, uint64_t now) {
    return deadline && now > deadline &&
        __atomic_compare_exchange_n(&gGpuDeadlineNs, &deadline, 0, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static uint64_t phxNowNs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}
// GPU-06: PhxBringup publishes every VRAM range the GPU server owns (framebuffer, GART, rings, WB/CSB, fences, PSP
// TOC/TMR) as phx-vram-reserved: uint64 pairs {offset, length}. A carve-out is refused if either buffer would overlap
// one of them. No map at all also means refusal: guessing an address is how buffer 0 ended up on GFX_RING.
static bool phxVramOverlapsExcept(uint64_t off, uint64_t len, uint64_t skipOff, uint64_t skipLen) {
    OSDictionary *m = IOService::serviceMatching("PhxBringup");
    if (!m) return true;
    OSIterator *it = IOService::getMatchingServices(m);
    m->release();
    if (!it) return true;
    bool overlaps = true;
    if (IOService *svc = OSDynamicCast(IOService, it->getNextObject())) {
        OSObject *snapshot = svc->copyProperty("phx-vram-reserved");
        if (OSData *d = OSDynamicCast(OSData, snapshot)) {
            const uint64_t *p = (const uint64_t *)d->getBytesNoCopy();
            const size_t n = d->getLength() / 16;
            bool owned = false;
            overlaps = !p || !n || d->getLength() % 16 || !len || off > ~0ull - len;
            for (size_t i = 0; i < n && !overlaps; ++i) {
                const uint64_t r = p[i * 2], rl = p[i * 2 + 1];
                if (!rl || r > ~0ull - rl) { overlaps = true; break; }
                if (!owned && r == skipOff && rl == skipLen) { owned = true; continue; }
                if (off < r + rl && r < off + len) overlaps = true;
            }
            if (!owned) overlaps = true;
        }
        if (snapshot) snapshot->release();
    }
    it->release();
    return overlaps;
}
// Owner reservation: PhxBringup publishes the display arena it reserved in its VRAM plan. A hand-set
// debug.phxfb_arena is diagnostic only and can never turn an unowned range into an arena.
static bool phxDisplayArena(uint64_t *off, uint64_t *size) {
    OSDictionary *m = IOService::serviceMatching("PhxBringup");
    if (!m) return false;
    OSIterator *it = IOService::getMatchingServices(m);
    m->release();
    if (!it) return false;
    bool ok = false;
    if (IOService *svc = OSDynamicCast(IOService, it->getNextObject())) {
        OSNumber *o = OSDynamicCast(OSNumber, svc->getProperty("phx-display-arena-off"));
        OSNumber *s = OSDynamicCast(OSNumber, svc->getProperty("phx-display-arena-size"));
        OSNumber *st = OSDynamicCast(OSNumber, svc->getProperty("phx-display-arena-state"));
        if (o && s && st && st->unsigned32BitValue() == 4 && s->unsigned64BitValue() >= (kDisplayArenaMiB << 20)) {
            *off = o->unsigned64BitValue();
            *size = s->unsigned64BitValue();
            ok = true;
        }
    }
    it->release();
    return ok;
}
// The CPU window into VRAM is BAR0 (phx-fb-aper-len). A buffer past it would map an undecoded MMIO range: the stores
// vanish and HUBP scans whatever was in VRAM (2026-12-07: arena at 0x10000000 with a 256 MiB window did exactly that).
static bool phxFbApertureLen(uint64_t *len) {
    OSDictionary *m = IOService::serviceMatching("PhxBringup");
    if (!m) return false;
    OSIterator *it = IOService::getMatchingServices(m);
    m->release();
    if (!it) return false;
    bool ok = false;
    if (IOService *svc = OSDynamicCast(IOService, it->getNextObject())) {
        if (OSNumber *n = OSDynamicCast(OSNumber, svc->getProperty("phx-fb-aper-len"))) {
            *len = n->unsigned64BitValue();
            ok = *len != 0;
        }
    }
    it->release();
    return ok;
}
// FB physical base: the cursor and carve-out addresses are DCN addresses (fbBase<<24 + phys - fbOff<<24), so they need
// the physical address, not the BAR aperture address the CPU maps.
static bool phxFbPhys(uint64_t *phys) {
    OSDictionary *m = IOService::serviceMatching("PhxBringup");
    if (!m) return false;
    OSIterator *it = IOService::getMatchingServices(m);
    m->release();
    if (!it) return false;
    bool ok = false;
    if (IOService *svc = OSDynamicCast(IOService, it->getNextObject())) {
        if (OSNumber *n = OSDynamicCast(OSNumber, svc->getProperty("phx-fb-phys"))) {
            *phys = n->unsigned64BitValue();
            ok = *phys != 0;
        }
    }
    it->release();
    return ok;
}
// The IOSurface the display pipe is showing, recorded on every transaction: the userspace copy must pick this surface
// and not any other 2880x1800 texture that happens to land in the same command buffer (wallpaper, backdrop, icons).
static volatile uint32_t gScanSurface;
static volatile uint32_t gPrevScanSurface;   // the one before it: the userspace copy runs one transaction late
// Protected by phxScanLock. A previous transaction may be delivered once
// only if no DMA claimed it before the next transaction was published.
extern "C" bool phxScanWriterPending(uint32_t id);
static bool gScanClaimed = true, gPrevEligible = false;
static SInt64 gPipeDeferred;
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_deferred, CTLFLAG_RD | CTLFLAG_LOCKED, &gPipeDeferred, "Completed previous transaction selected for DMA");
static uint32_t phxReadyScanLocked() {
    if (gPrevEligible && gScanSurface && gPrevScanSurface &&
        phxScanWriterPending(gScanSurface) && !phxScanWriterPending(gPrevScanSurface))
        return gPrevScanSurface;
    return gScanSurface;
}
static void phxAdvanceScanLocked(uint32_t id) {
    if (id == gScanSurface) return;
    gPrevEligible = id && gScanSurface && !gScanClaimed;
    gPrevScanSurface = gScanSurface;
    gScanSurface = id;
    gScanClaimed = false;
}
static IOLock *gScanSurfaceLock;
static IOLock *phxScanLock(void) {
    if (!gScanSurfaceLock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gScanSurfaceLock)) IOLockFree(l);
    }
    return gScanSurfaceLock;
}
static int phxfb_carveout_sysctl SYSCTL_HANDLER_ARGS {
    int v = gCarveOut;
    int e = sysctl_handle_int(oidp, &v, 0, req);
    if (e || !req->newptr) return e;
    if (!phxfbSetCarveOut(v)) return ENOSPC;   // no verified free range: keep the CPU path, write nothing
    // The flag is the user's request, not the engine state: it stays 1 through a sleep/DPMS cycle (setCarveOut(false)
    // there) so newUserClient re-arms the carve-out when WindowServer restarts. Without this assignment the sysctl
    // read back 0 forever, and the re-arm condition could never be true.
    gCarveOut = v ? 1 : 0;
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, phxfb_carveout, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &gCarveOut, 0, phxfb_carveout_sysctl, "I",
            "1 = copy the frame to the UMA carve-out right after the framebuffer and point HUBP there (FB_OFFSET untouched), 0 = restore");
SYSCTL_INT(_debug, OID_AUTO, phxfb_ucfreeze, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gUcFreeze, 0,
           "1 = keep HUBP where it scans and stop the accelerator's flip: the userspace GPU-copy test owns both buffers");
static int phxfb_gpucopy_sysctl SYSCTL_HANDLER_ARGS {
    int v = gGpuCopy;
    int e = sysctl_handle_int(oidp, &v, 0, req);
    if (e || !req->newptr) return e;
    // Switching producer (CPU <-> userspace DMA) changes who wrote these pages; the dirty shadow no longer describes
    // the buffer, so the next CPU frame must copy in full.
    if ((v != 0) != (gGpuCopy != 0)) phxIopShadowInvalidate();
    __atomic_store_n(&gGpuDeadlineNs, v ? phxNowNs() + 500000000ull : 0, __ATOMIC_RELEASE);
    gGpuCopy = v ? 1 : 0;
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, phxfb_gpucopy, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gGpuCopy, 0,
            phxfb_gpucopy_sysctl, "I",
            "1 = nvmtl copied this frame into the carve-out with the GPU: the display pipe skips its CPU copy and only flips");

static int phxfb_arena_sysctl SYSCTL_HANDLER_ARGS {
    int v = gArenaMiB;
    int e = sysctl_handle_int(oidp, &v, 0, req);
    if (e || !req->newptr) return e;
    if (v < 0 || (uint64_t)v * 0x100000ull + (kDisplayArenaMiB << 20) > 0x100000000ull) return EINVAL;
    // 0 = no arena, carve-out refused. A non-zero value is the operator's explicit claim; setCarveOut still checks
    // it against every range PhxBringup knows about.
    gArenaMiB = v;
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, phxfb_arena, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gArenaMiB, 0,
            phxfb_arena_sysctl, "I",
            "MiB offset of the explicitly claimed 128 MiB display arena (0 = none; carve-out is refused)");

static int phxfb_poolscan_sysctl SYSCTL_HANDLER_ARGS {
    int v = 0;
    int e = sysctl_handle_int(oidp, &v, 0, req);
    if (e || !req->newptr) return e;
    phxfbSetPoolScan(v);
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, phxfb_poolscan, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &gPoolScan, 0, phxfb_poolscan_sysctl, "I",
            "1 = scan out of a contiguous cacheable buffer (FB_OFFSET + HUBP are reprogrammed, old values kept), 0 = back to the boot framebuffer");
static bool gAliasSysctl;
SYSCTL_INT(_debug, OID_AUTO, phxfb_wb, CTLFLAG_RW | CTLFLAG_LOCKED, &gWbScanout, 0,
           "1 = the scan-out's CPU view is mapped write-back and every copied frame is flushed with clflush (fast copies; reads as write-combined is uncached on this machine)");
SYSCTL_INT(_debug, OID_AUTO, phxfb_alias, CTLFLAG_RW | CTLFLAG_LOCKED, &gAlias, 0,
           "1 = frames are copied into the scan-out through its system-RAM address (the carve-out), 0 = through the GPU's BAR");
SYSCTL_INT(_debug, OID_AUTO, phxfb_cache, CTLFLAG_RW | CTLFLAG_LOCKED, &gCarveCache, 0,
           "1 = map the carve-out pages write-back (copy ~1.4 ms instead of ~28 ms through the BAR); 0 = BAR write-combining as before");
SYSCTL_INT(_debug, OID_AUTO, phxfb_cursor, CTLFLAG_RW | CTLFLAG_LOCKED, &gCursor, 0,
           "1 = drive HUBP0 as the hardware cursor (WindowServer stops compositing the pointer into the frame); 0 = software cursor");

// The VBL tick. XNU's timer coalescing moves a kernel deadline by up to an eighth of its delay, at most 1 ms, so a
// 120 Hz tick could land anywhere in the first millisecond after the vblank it stands for. The system-critical urgency
// that is never moved is not exported to kexts (thread_call_enter_delayed_with_leeway), so the tick is armed 1.5 ms
// early and re-armed for its deadline from there, each stage with an eighth of the previous slop, until less than
// 50 us remain (debug.phxfb_vbl_staged, 0 = one plain deadline). The lateness of each tick is summed for the
// measurements, and nvrm-accel.cpp times its presents against the last tick (gPhxVblLastAbs, gPhxFrameAbs).
static int gVblStaged = 1;
// 83D3 phase sweep: notify the compositor about 1.35 ms before
// the next latch. The hardware period is approximately 8.35 ms.
static int gPhaseUs = 7000;
static uint64_t gLatchAbs;
SYSCTL_INT(_debug, OID_AUTO, phxfb_phase_us, CTLFLAG_RW | CTLFLAG_LOCKED, &gPhaseUs, 0,
           "VBL offset after observed latch in microseconds (negative disables)");
static SInt64 gPipePublished, gPipeLatched;
static SInt64 gVblN, gVblLateUsSum, gVblLateUsMax;
uint64_t gPhxVblLastAbs, gPhxFrameAbs;
volatile uint64_t gPhxVblSeq;   // ticks so far, counted before the handlers run: the display pipe completes on the next one
SYSCTL_INT(_debug, OID_AUTO, phxfb_vbl_staged, CTLFLAG_RW | CTLFLAG_LOCKED, &gVblStaged, 0,
           "1 = the VBL tick is armed early and re-armed until its deadline (little coalescing slop), 0 = one plain deadline");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_published, CTLFLAG_RD | CTLFLAG_LOCKED, &gPipePublished, "GPU display transactions");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_latched, CTLFLAG_RD | CTLFLAG_LOCKED, &gPipeLatched, "Observed completed carve-out flips");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_vbl_n, CTLFLAG_RD | CTLFLAG_LOCKED, &gVblN, "VBL ticks fired");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_vbl_late_us_sum, CTLFLAG_RW | CTLFLAG_LOCKED, &gVblLateUsSum, "microseconds the VBL ticks fired past their deadlines, summed");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_vbl_late_us_max, CTLFLAG_RW | CTLFLAG_LOCKED, &gVblLateUsMax, "the latest VBL tick, microseconds past its deadline (writable: 0 restarts it)");
class PhxAMDFB;
static PhxAMDFB *gHubpFb = nullptr;
// The scan-out buffers as the userspace accelerator sees them (RADV imports these two pages and copies a frame with
// the GPU). Only the two carve-out buffers can be mapped this way: the client has no way to ask for another address.
#define kPhxUcType 'PhxS'
#define kPhxUcBufferCount 2
#define kPhxUcGetInfoSelector 0
#define kPhxUcChecksumSelector 1
#define kPhxUcFlipSelector 2
typedef struct {
    uint64_t phys[kPhxUcBufferCount];
    uint64_t size;
    uint32_t pitch;
    uint32_t height;
    uint32_t readIndex;
    uint32_t writeIndex;
    uint32_t active;
    uint32_t reserved;
} PhxUcScanoutInfo;
static void phxfbDumpHubp();   // defined after PhxAMDFB: prints HUBP0's scan-out registers, read-only
static int phxfb_hubp_sysctl SYSCTL_HANDLER_ARGS {
    int v = 0;
    int e = sysctl_handle_int(oidp, &v, 0, req);
    if (e || !req->newptr) return e;
    if (v) phxfbDumpHubp();
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, phxfb_hubp, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, NULL, 0, phxfb_hubp_sysctl, "I",
            "1 = print HUBP0's scan-out address, pitch, format and flip control to the kernel log (read-only)");
static void phxfbTestScanout(int which);
static int gScanTest;
static int phxfb_scanout_sysctl SYSCTL_HANDLER_ARGS {
    int v = 0;
    int e = sysctl_handle_int(oidp, &v, 0, req);
    if (e || !req->newptr) return e;
    if (v) phxfbTestScanout(v);
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, phxfb_scanout, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &gScanTest, 0, phxfb_scanout_sysctl, "I",
            "1 = point HUBP0 at the framebuffer's system-RAM phys for 2 s (tests the address space), 2 = at 0x8000000000");
static struct sysctl_oid *const kFbOids[] = { &sysctl__debug_phxfb_alias, &sysctl__debug_phxfb_vbl_staged, &sysctl__debug_phxfb_vbl_n,
                                              &sysctl__debug_phxfb_deferred, &sysctl__debug_phxfb_phase_us, &sysctl__debug_phxfb_published, &sysctl__debug_phxfb_latched,
                                              &sysctl__debug_phxfb_vbl_late_us_sum, &sysctl__debug_phxfb_vbl_late_us_max,
                                              &sysctl__debug_phxfb_hubp, &sysctl__debug_phxfb_scanout, &sysctl__debug_phxfb_wb, &sysctl__debug_phxfb_poolscan, &sysctl__debug_phxfb_carveout,
                                              &sysctl__debug_phxfb_cache, &sysctl__debug_phxfb_cursor,
                                              &sysctl__debug_phxfb_ucfreeze, &sysctl__debug_phxfb_gpucopy, &sysctl__debug_phxfb_arena };

// The panel's backlight is the display block's PWM (DCN 3.1.4 PWRSEQ0, segment 2 base 0x34c0): ACPI's _BCM only asks the
// GPU driver through ATIF (AFN7), and the firmware leaves the PWM on at full duty (period 4000, 12 bits). It is set as
// Linux's panel_cntl does without DMUB: lock the group, write the active count, unlock, wait for the pending update.
// tools/phxctl/phxbl does the same from user space. -phxbloff leaves the panel without a brightness control.
enum : uint32_t { kBlCntl = 0x34c0 + 0x2f19, kBlPeriod = 0x34c0 + 0x2f1b, kBlLock = 0x34c0 + 0x2f1c };
// The firmware runs both PWM generators, PWRSEQ0 and PWRSEQ1 (+0x6c), at full duty, and PWRSEQ0 alone left the panel's
// brightness as it was (2026-10-25: eDP DPCD 0x721 says the panel follows its PWM pin): both get the level.
static constexpr uint32_t kBlSeqs[] = { 0, 0x2f85 - 0x2f19 };
static constexpr uint32_t kBlMax = 1024;   // the brightness parameter's range
// Real panel EDID: Samsung ATNA40YK20-0, 2880x1800, DTD0 120 Hz / DTD1 60 Hz (captured in Linux on this laptop).
// The previous synthetic CVT block did not describe the timing the firmware drives, so CoreDisplay refused the display.
static const uint8_t kRealEdidData[256] = {
    0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x4C, 0x83, 0x9F, 0x41, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x21, 0x01, 0x04, 0xB5, 0x1E, 0x13, 0x78, 0x02, 0x0C, 0xF1, 0xAE, 0x52, 0x3C, 0xB9, 0x23,
    0x0C, 0x50, 0x54, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0xCA, 0xFE, 0x40, 0x64, 0xB0, 0x08, 0x18, 0x70, 0x20, 0x08,
    0x88, 0x00, 0x2E, 0xBD, 0x10, 0x00, 0x00, 0x1B, 0xCA, 0xFE, 0x40, 0x64, 0xB0, 0x08, 0x38, 0x77,
    0x08, 0x20, 0x88, 0x00, 0x2E, 0xBD, 0x10, 0x00, 0x00, 0x1B, 0x00, 0x00, 0x00, 0xFE, 0x00, 0x53,
    0x44, 0x43, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xFE,
    0x00, 0x41, 0x54, 0x4E, 0x41, 0x34, 0x30, 0x59, 0x4B, 0x32, 0x30, 0x2D, 0x30, 0x20, 0x01, 0xCF,
    0x02, 0x03, 0x0F, 0x00, 0xE3, 0x05, 0x80, 0x00, 0xE6, 0x06, 0x05, 0x01, 0x74, 0x60, 0x07, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xB7,
};

class PhxAMDFB;
static IOService *phxBacklightCreate(PhxAMDFB *fb);

// The class name carries "AMD": CoreDisplay tells the GPU vendor from the framebuffer's class name (Intel, AMD, NVDA,
// AppleParavirt), and for any other name it turns IOPresentment off, which left the panel on the software compositor
// with the Metal compositor up for the accelerator (GetGPUVendorForFramebufferService -> 1, 2026-10-20).
static bool takeOneShot(const char *name);   // below: NVRAM one-shot switches
static bool nvramHas(const char *name);

static void seenAttr(const char *kind, uint32_t idx, uint32_t attr, uintptr_t value);
class PhxAMDFB : public IOFramebuffer {
    OSDeclareDefaultStructors(PhxAMDFB)
    IOPCIDevice *fPCI = nullptr;
    IOMemoryMap *fSurfMap = nullptr;   // write-combined CPU view of the scan-out surface through the BAR
    // The same surface through its system-RAM address: the 780M's VRAM is a carve-out of system memory, and amdgpu maps
    // it there on APUs rather than through the BAR. Through the BAR a 2560x1600 frame took ~110 ms to copy (~7 fps, the
    // whole desktop lagged, 2026-10-20). This view comes out write-back although it asks for write-combined (frames
    // copied with plain stores stayed in the CPU cache: stripes), so the display pipe writes it with non-temporal stores.
    IOMemoryMap *fAliasMap = nullptr;
    IOMemoryMap *fMmio = nullptr;      // BAR5, for the backlight PWM
    IOService *fBacklight = nullptr;   // the brightness parameter handler, named "backlight"
    unsigned fAliasTries = 0;
    volatile UInt32 fAliasBusy = 0;
    struct Irq { IOFBInterruptProc proc = nullptr; OSObject *target = nullptr; void *ref = nullptr; };
    Irq fVbl[4], fConnect;   // IOFramebuffer itself and, when it asks, IOAccelDisplayPipe each register a VBL handler
    thread_call_t fVblTimer = nullptr;
    thread_call_t fConnCall = nullptr;   // tells IOFramebuffer the connection changed, so it probes it (EDID, display connect)
    volatile int fConnShots = 0;
    uint64_t fVblNext = 0;
    volatile bool fStopping = false;
    unsigned fTimerSubmitters = 0;
    bool fBeside = false;   // another framebuffer (the firmware's IONDRV one) already drives this GPU: not the console
    IOPhysicalAddress fBase = 0;
    uint32_t fWidth = 0, fHeight = 0, fRowBytes = 0;
    static constexpr uint64_t kFrameNs = 16666667ull;   // 60 Hz, when the refresh cannot be measured
    uint64_t fFrameNs = kFrameNs;
    uint32_t fRefreshMilliHz = 60000, fHTotal = 0, fVTotal = 0;
    phx::PanelTiming fPanelTiming = {};
    bool fPanelTimingValid = false;
    static constexpr unsigned kBootHoldSec = 120;   // the boot daemon releases it sooner (debug.phxfb_hold=0)
    // The accelerator is NullMoth's, written against an NVIDIA RM: it backs each IOAccel surface with "VRAM" from the
    // framebuffer (nvAllocVram) and a GPU address from the RM (nvGpuVaAlloc/Map). On the 780M nothing on the GPU reads
    // those surfaces -- the display pipe copies finished frames by CPU, and RADV keeps its own GPU addresses in
    // PhxBringup -- so VRAM here is physically contiguous system memory (the 780M has no other kind) and a GPU address
    // is a number from a private range that never enters a page table. Without them every surface_flush WindowServer
    // makes failed ("failed to alloc GART space"), 30 times a second, and no frame reached the panel (2026-10-20).
    static constexpr uint64_t kVaBase = 0x100000000000ull, kVaSize = 1ull << 40, kVramCap = 1024ull << 20;
    IORangeAllocator *fVa = nullptr;
    // scan-out out of our own buffer: FB_OFFSET and HUBP0 are reprogrammed to it, the boot framebuffer is left untouched
    IOBufferMemoryDescriptor *fScanBuf = nullptr;
    IOMemoryMap *fScanMap = nullptr;
    uint64_t fScanPhys = 0;
    uint32_t fScanOff = 0, fOldFbOff = 0, fOldHubpLo = 0, fOldHubpHi = 0;
    bool fPoolScanOn = false;
    // Two carve-out buffers, double buffered: the accelerator writes the one the panel is not scanning, and after the
    // copy the engine is flipped to it. A single buffer tore (one visible band, 2026-12-07).
    IOMemoryMap *fCarveMap[2] = { nullptr, nullptr };
    uint64_t fCarvePhys[2] = { 0, 0 };
    int fCarveCacheUsed[2] = { -1, -1 };   // PM4: which debug.phxfb_cache mode built each slot's mapping (-1 = none yet)
    unsigned fCarveWrite = 1, fCarveRead = 0;
    bool fCarveDmaBusy[2] = { false, false };   // a userspace DMA may still be writing this buffer; the CPU path must not
    bool dmaActive() const {
        return __atomic_load_n(&fCarveDmaBusy[0], __ATOMIC_ACQUIRE) ||
               __atomic_load_n(&fCarveDmaBusy[1], __ATOMIC_ACQUIRE);
    }
    bool fFlipArmed = false;            // the address is programmed; the buffers swap only after the hardware latches it
    uint64_t fFlipArmedNs = 0;          // absolute time of the first unlatched arm (D1: heartbeat debt)
    unsigned fFlipPendingWrite = 0;
    uint64_t fFlipPendingVa = 0;
    uint64_t fFlipVbl = 0;
    bool fFlipHwLogged = false;
    bool fCarveOn = false;
    bool fGpuOnly = false;   // buffers are owned by the userspace GPU copy: no CPU priming, HUBP stays until its flip
    volatile bool fCarveWanted = false;   // set by the sysctl and kept across sleep: the engine is retaken on wake
    bool fAwake = true;                   // PM3: a wake re-arm refused while DMA owns a buffer is retried on release
    uint32_t fCarveOldLo = 0, fCarveOldHi = 0, fCarveOldSurfCfg = 0;
    volatile uint32_t fScanFormat = 0x08u;   // DCN pixel format of the frame the producer is about to flip to
    // Hardware cursor (debug.phxfb_cursor): the image IOFramebuffer hands over in setCursorImage() is converted to
    // ARGB8888 by convertCursorImage() and stored in this UMA buffer; HUBP0 scans it as a cursor plane. Until the
    // switch is on we answer kIOReturnUnsupported, and IOFramebuffer keeps drawing the cursor into the frame itself.
    // SC-12: the cursor image lives in the display arena's CURSOR_RESERVED slot (arena +96 MiB), not in an arbitrary
    // page-backed descriptor: DCN reads it through the FB aperture, so the backing must be physically contiguous and
    // inside that aperture. The BAR mapping is writable by the CPU and gives the same bytes the pipe reads.
    IOMemoryMap *fCurMap = nullptr;
    void *fCurKva = nullptr;
    uint64_t fCurPhys = 0;
    uint32_t fCurW = 0, fCurH = 0;
    int32_t fCurHotX = 0, fCurHotY = 0;
    int32_t fCurX = 0, fCurY = 0;
    bool fCurVisible = false, fCurLoaded = false;
    volatile SInt64 fVramBytes = 0;
    volatile SInt32 fHandles = 0;
    unsigned fRmLogged = 0;
    // VRAM comes from one physically contiguous pool taken at start, while memory is still unfragmented: allocated one
    // by one, a 16 MB surface found no contiguous run hours into a session, and when WindowServer re-allocated its frame
    // on display wake the panel kept the frame from before the display slept (2026-10-21). An allocation is a
    // sub-descriptor of the pool (its handle); past the pool each one is contiguous memory of its own, as before.
    static constexpr uint64_t kPoolTry[3] = { 512ull << 20, 256ull << 20, 128ull << 20 };
    IOBufferMemoryDescriptor *fPool = nullptr;
    IORangeAllocator *fPoolRange = nullptr;
    uint8_t *fPoolKva = nullptr;
    uint64_t fPoolPhys = 0, fPoolBytes = 0;

    void poolInit() {
        for (uint64_t bytes : kPoolTry) {
            IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, 0x0000FFFFFFFFF000ull);
            if (b && b->prepare() != kIOReturnSuccess) OSSafeReleaseNULL(b);
            if (!b) continue;
            IOByteCount span = 0;
            const auto phys = b->getPhysicalSegment(0, &span, kIOMemoryMapperNone);
            if (!phys || span < bytes || !b->getBytesNoCopy()) {
                b->complete(); b->release(); continue;
            }
            fPoolRange = IORangeAllocator::withRange(bytes, PAGE_SIZE, 0, IORangeAllocator::kLocking);
            if (!fPoolRange) { b->complete(); b->release(); return; }
            fPool = b; fPoolKva = (uint8_t *)b->getBytesNoCopy(); fPoolBytes = bytes;
            fPoolPhys = phys;
            PFBLOG("VRAM pool: %llu MB at phys 0x%llx", bytes >> 20, fPoolPhys);
            return;
        }
        PFBLOG("VRAM pool: no contiguous run of %llu MB or less, every allocation on its own", kPoolTry[2] >> 20);
    }
    void poolFree() {
        OSSafeReleaseNULL(fPoolRange);
        if (fPool) { fPool->complete(); OSSafeReleaseNULL(fPool); }
        fPoolKva = nullptr; fPoolPhys = fPoolBytes = 0;
    }
    bool poolAlloc(NVRMVramRequest *r, uint64_t bytes) {
        IORangeScalar off = 0;
        if (!fPoolRange || !fPoolRange->allocate(bytes, &off, PAGE_SIZE)) return false;
        IOSubMemoryDescriptor *s = IOSubMemoryDescriptor::withSubRange(fPool, off, bytes, kIODirectionInOut);
        if (!s) { fPoolRange->deallocate(off, bytes); return false; }
        bzero(fPoolKva + off, bytes);
        r->handle = s; r->kva = fPoolKva + off; r->actualSize = bytes; r->allocationCookie = 0;
        r->phys = fPoolPhys + off;
        return true;
    }

    IOReturn vramAlloc(NVRMVramRequest *r) {
        if (!r || r->version != NVRM_VRAM_ABI_VERSION || !r->size || r->size > kVramCap) return kIOReturnBadArgument;
        const uint64_t bytes = round_page_64(r->size);
        if ((uint64_t)OSAddAtomic64((SInt64)bytes, &fVramBytes) + bytes > kVramCap) {
            OSAddAtomic64(-(SInt64)bytes, &fVramBytes);
            if (fRmLogged++ < 16) PFBLOG("VRAM: %llu bytes refused, %lld already out (cap %llu)", bytes, fVramBytes, kVramCap);
            return kIOReturnNoMemory;
        }
        if (poolAlloc(r, bytes)) {
            r->mappedTotal = (uint64_t)fVramBytes;
            if (fRmLogged++ < 16) PFBLOG("VRAM: %llu bytes at phys 0x%llx from the pool (%lld out)", bytes, r->phys, fVramBytes);
            return kIOReturnSuccess;
        }
        IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, 0x0000FFFFFFFFF000ull);
        if (b && b->prepare() != kIOReturnSuccess) OSSafeReleaseNULL(b);
        if (!b) {
            OSAddAtomic64(-(SInt64)bytes, &fVramBytes);
            if (fRmLogged++ < 16) PFBLOG("VRAM: no contiguous %llu bytes", bytes);
            return kIOReturnNoMemory;
        }
        IOByteCount span = 0;
        const auto phys = b->getPhysicalSegment(0, &span, kIOMemoryMapperNone);
        if (!phys || span < bytes || !b->getBytesNoCopy()) {
            b->complete(); b->release();
            OSAddAtomic64(-(SInt64)bytes, &fVramBytes);
            return kIOReturnNoMemory;
        }
        bzero(b->getBytesNoCopy(), bytes);
        r->handle = b; r->kva = b->getBytesNoCopy(); r->actualSize = bytes; r->allocationCookie = 0;
        r->phys = phys;
        r->mappedTotal = (uint64_t)fVramBytes;
        if (fRmLogged++ < 16) PFBLOG("VRAM: %llu bytes at phys 0x%llx (%lld out)", bytes, r->phys, fVramBytes);
        return kIOReturnSuccess;
    }
    IOReturn vramFree(NVRMVramRequest *r) {
        if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
        if (IOSubMemoryDescriptor *s = OSDynamicCast(IOSubMemoryDescriptor, (OSObject *)r->handle)) {
            const uintptr_t base = (uintptr_t)fPoolKva, addr = (uintptr_t)r->kva;
            const uint64_t len = s->getLength();
            if (!fPoolRange || !base || addr < base || !len || len > fPoolBytes ||
                addr - base > fPoolBytes - len) return kIOReturnBadArgument;
            const uint64_t off = addr - base;
            OSAddAtomic64(-(SInt64)len, &fVramBytes);
            fPoolRange->deallocate(off, len);
            s->release();
            return kIOReturnSuccess;
        }
        IOBufferMemoryDescriptor *b = OSDynamicCast(IOBufferMemoryDescriptor, (OSObject *)r->handle);
        if (!b) return kIOReturnBadArgument;
        OSAddAtomic64(-(SInt64)b->getLength(), &fVramBytes);
        b->complete(); b->release();
        return kIOReturnSuccess;
    }
    IOReturn rmCall(const OSSymbol *fn, void *p1) {
        if (fn->isEqualTo(NVRM_GPUVA_FN_HANDLES)) {
            NVRMRmHandles *h = (NVRMRmHandles *)p1;
            if (!h || h->version != NVRM_GPUVA_ABI_VERSION) return kIOReturnBadArgument;
            h->kapiDevice = this; h->hClient = 0x50480001; h->hDevice = 0x50480002; h->hSubDevice = 0x50480003;
            return kIOReturnSuccess;
        }
        NVRMGpuVaRequest *g = (NVRMGpuVaRequest *)p1;
        if (!g || g->version != NVRM_GPUVA_ABI_VERSION) return kIOReturnBadArgument;
        if (fn->isEqualTo(NVRM_GPUVA_FN_ALLOC)) {
            if (!g->size || g->size > kVaSize) return kIOReturnBadArgument;
            const uint64_t len = round_page_64(g->size);
            uint64_t align = g->align > PAGE_SIZE ? g->align : PAGE_SIZE;
            if (align & (align - 1)) align = PAGE_SIZE;
            IORangeScalar off = 0;
            if (!fVa || !len || !fVa->allocate(len, &off, align)) { g->status = 1; return kIOReturnNoSpace; }
            g->gpuva = kVaBase + off; g->hVirt = (unsigned)OSIncrementAtomic(&fHandles) + 1; g->status = 0;
            return kIOReturnSuccess;
        }
        if (fn->isEqualTo(NVRM_GPUVA_FN_MAP)) {   // nothing to map: no GPU work reaches these surfaces
            g->hMemory = (unsigned)OSIncrementAtomic(&fHandles) + 1; g->status = 0;
            return kIOReturnSuccess;
        }
        if (fn->isEqualTo(NVRM_GPUVA_FN_FREE)) {
            if (!(g->flags & NVRM_GPUVA_FLAG_UNMAP_ONLY)) {
                if (!fVa || !g->size || g->size > kVaSize || g->gpuva < kVaBase ||
                    (g->gpuva & PAGE_MASK) || g->gpuva - kVaBase > kVaSize - round_page_64(g->size))
                    return kIOReturnBadArgument;
                fVa->deallocate(g->gpuva - kVaBase, round_page_64(g->size));
            }
            g->status = 0;
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }

    void drainTimers() {
        while (__atomic_load_n(&fTimerSubmitters, __ATOMIC_SEQ_CST)) IOSleep(1);
        // Drain callbacks before dropping the MMIO view. One running callback
        // may already have passed the stop check and scheduled its successor.
        auto drain = [](thread_call_t &call) {
            if (!call) return;
            do {
                thread_call_cancel(call);
                thread_call_cancel(call);
            } while (!thread_call_free(call));
            call = nullptr;
        };
        drain(fConnCall);
        drain(fVblTimer);
    }
    static void connFire(thread_call_param_t p0, thread_call_param_t) {
        PhxAMDFB *me = (PhxAMDFB *)p0;
        if (__atomic_load_n(&me->fStopping, __ATOMIC_ACQUIRE)) return;
        const IOFBInterruptProc proc = me->fConnect.proc;
        if (proc) { PFBLOG("connect interrupt -> %s", me->fConnect.target ? me->fConnect.target->getMetaClass()->getClassName() : "?"); proc(me->fConnect.target, me->fConnect.ref); }
        if (--me->fConnShots > 0 && me->fConnCall && !(gPhxX & 64)) { uint64_t dl; clock_interval_to_deadline(4000, kMillisecondScale, &dl); thread_call_enter_delayed(me->fConnCall, dl); }
    }
    static uint64_t phaseDeadline(uint64_t due, uint64_t edge, uint64_t offset, uint64_t period) {
        // due > edge. Fold the phase difference into [-period/2, period/2).
        const uint64_t elapsed = (due - edge) % period;
        const int64_t error = (int64_t)((offset + period + period / 2 - elapsed) % period) - (int64_t)(period / 2);
        const int64_t bound = (int64_t)period / 50;
        const int64_t step = error / 8;
        const int64_t adjust = step > bound ? bound : (step < -bound ? -bound : step);
        return adjust < 0 ? due - (uint64_t)(-adjust) : due + (uint64_t)adjust;
    }
    static void vblFire(thread_call_param_t p0, thread_call_param_t) {
        PhxAMDFB *me = (PhxAMDFB *)p0;
        if (__atomic_load_n(&me->fStopping, __ATOMIC_ACQUIRE)) return;
        const uint64_t at = mach_absolute_time(), due = me->fVblNext;
        uint64_t near; nanoseconds_to_absolutetime(50000, &near);
        if (gVblStaged && due > at + near) { thread_call_enter_delayed(me->fVblTimer, due); return; }   // an early stage
        if (due && at > due) {
            uint64_t ns; absolutetime_to_nanoseconds(at - due, &ns);
            const SInt64 us = (SInt64)(ns / 1000);
            OSAddAtomic64(us, &gVblLateUsSum);
            if (us > gVblLateUsMax) gVblLateUsMax = us;
        }
        OSAddAtomic64(1, &gVblN);
        gPhxVblLastAbs = due ? due : at;   // the vblank this tick stands for
        __atomic_add_fetch(&gPhxVblSeq, 1, __ATOMIC_RELEASE);
        for (const Irq &q : me->fVbl) {
            const IOFBInterruptProc proc = __atomic_load_n(&q.proc, __ATOMIC_ACQUIRE);
            if (proc) proc(q.target, q.ref);
        }
        uint64_t period; nanoseconds_to_absolutetime(me->fFrameNs, &period);
        const uint64_t now = mach_absolute_time();
        me->fVblNext = (me->fVblNext && me->fVblNext + period > now) ? me->fVblNext + period : now + period;
        // Discipline the synthetic IRQ against a recent hardware transition.
        // Never use this estimate for ownership, and slew slowly to avoid
        // short ticks or following the jitter of a single userspace poll.
        const uint64_t edge = __atomic_load_n(&gLatchAbs, __ATOMIC_ACQUIRE);
        const int phase = gPhaseUs;
        if (phase >= 0 && phase < 8333 && me->fRefreshMilliHz == 120000 &&
            edge && edge <= now && now - edge < period * 3 && me->fVblNext > now + period / 2) {
            uint64_t offset; nanoseconds_to_absolutetime((uint64_t)phase * 1000, &offset);
            me->fVblNext = phaseDeadline(me->fVblNext, edge, offset, period);
        }
        uint64_t lead; nanoseconds_to_absolutetime(1500000, &lead);
        thread_call_enter_delayed(me->fVblTimer, gVblStaged ? me->fVblNext - lead : me->fVblNext);
    }

    // The firmware lit the panel at its native refresh, which the VBL timer and the mode must report: they said 60 Hz while
    // the panel scanned at 120 (OTG frame counter: 392 frames in 3.28 s), and WindowServer composited at 60 fps (2026-10-20).
    // Read-only: OTG0's H/V totals (DCN 3.1.4: segment 2 base 0x34c0 + 0x1b2a / 0x1b2f) and its frame counter (+0x1b4c)
    // over ~200 ms, snapped to a standard rate when within 2 %.
    //
    // 2026-10-25, 83HW (Lenovo 16" 2880x1800 OLED, EDID LEN8BAD): the firmware lights it at 60 Hz with the line rate of
    // its 120 Hz mode (3080 total x 3840 total at ~710 MHz; EDID range limits 30-120 Hz, 230 kHz line rate): the panel
    // stretches the vertical front porch to lower the refresh. 120 Hz is then the same pixel clock and the same lines
    // with V_TOTAL halved (3840 -> 1920). `nvram phxfb-120=1` (one boot per arming) does that, only when the OTG's
    // blanking registers agree with that reading, and keeps it only if the frame counter then shows ~120 Hz.
    static constexpr uint32_t kOtg = 0x34c0;
    uint32_t sampleRefresh(volatile uint32_t *r, uint32_t *frames, uint64_t *ns) {
        const uint32_t c0 = r[kOtg + 0x1b4c] & 0xffffff; const uint64_t t0 = mach_absolute_time();
        IOSleep(2000);
        const uint32_t c1 = r[kOtg + 0x1b4c] & 0xffffff; const uint64_t t1 = mach_absolute_time();
        absolutetime_to_nanoseconds(t1 - t0, ns);
        *frames = (c1 - c0) & 0xffffff;
        return *ns ? (uint32_t)(((uint64_t)*frames * 1000000000000ull) / *ns) : 0;
    }
    void dumpOtg(volatile uint32_t *r, const char *why) {
        (void)r; (void)why;
        for (uint32_t i = 0x1b2a; i < 0x1b92; i += 6)
            PFBLOG("OTG0 %s [%#x..]: %08x %08x %08x %08x %08x %08x", why, i, r[kOtg + i], r[kOtg + i + 1], r[kOtg + i + 2],
                   r[kOtg + i + 3], r[kOtg + i + 4], r[kOtg + i + 5]);
    }
    bool tryHighRefresh(volatile uint32_t *r, uint32_t mhz) {
        const uint32_t ht = r[kOtg + 0x1b2a] + 1, vt = r[kOtg + 0x1b2f] + 1;
        // measured on 83HW: V_BLANK_START_END (0x1b36) = 0x00280730: blank starts at line 1840 (BLANK_START, bits 14:0) and ends
        // at line 40 (bits 30:16), so the active lines are [40, 1840) = 1800, V_SYNC_A (0x1b37) 0..16, V_TOTAL 3840: the
        // front porch (1840..3840) is what the firmware stretched for 60 Hz. Halving V_TOTAL only trims that porch.
        const uint32_t vbse = r[kOtg + 0x1b36], bs = vbse & 0x7fff, be = (vbse >> 16) & 0x7fff;
        if (mhz < 55000 || mhz > 65000) { PFBLOG("120 Hz: panel is at %u mHz, not the 60 Hz this expects: leaving it", mhz); return false; }
        const uint32_t nvt = (vt + 1) / 2;   // 3840 -> 1920 (exactly half: 120.06 Hz at this line rate; from the measured 59.7 it came out 1911, 119.6 Hz)
        if (ht < 2000 || ht > 4500 || vt < 3000 || vt > 4500) { PFBLOG("120 Hz: totals %ux%u are not what this expects: leaving it", ht, vt); return false; }
        if (bs <= be || bs - be != fHeight || bs + 8 > nvt) {
            PFBLOG("120 Hz: blank start/end %u/%u do not fit %u active lines in %u total: leaving it", bs, be, (unsigned)fHeight, nvt); return false;
        }
        const uint32_t oldv = r[kOtg + 0x1b2f];
        // write just after a frame boundary, so the new total lands in the blanking, not in the active lines
        const uint32_t f0 = r[kOtg + 0x1b4c] & 0xffffff;
        for (int k = 0; k < 4000000 && (r[kOtg + 0x1b4c] & 0xffffff) == f0; k++) { }
        r[kOtg + 0x1b2f] = nvt - 1;
        IOSleep(150);
        uint32_t frames; uint64_t ns; const uint32_t m2 = sampleRefresh(r, &frames, &ns);
        PFBLOG("120 Hz: V_TOTAL %u -> %u, now %u.%03u Hz (%u frames in %llu us), V_TOTAL reads back %u", vt, nvt, m2 / 1000, m2 % 1000,
               frames, ns / 1000, r[kOtg + 0x1b2f] + 1);
        int changed = 1;
        if (m2 < 110000 || m2 > 130000) {
            r[kOtg + 0x1b2f] = oldv; IOSleep(100);
            PFBLOG("120 Hz: no effect or out of range: V_TOTAL put back to %u", r[kOtg + 0x1b2f] + 1);
            changed = 0;
        }
        dumpOtg(r, "after");
        return changed != 0;
    }
    void measureRefresh() {
        fPanelTimingValid = false;
        fPanelTiming = {};
        IOMemoryMap *mm = fPCI ? fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5) : nullptr;
        if (!mm || mm->getLength() < 0x5100u * 4) { OSSafeReleaseNULL(mm); PFBLOG("refresh: no MMIO view, 60 Hz assumed"); return; }
        volatile uint32_t *r = (volatile uint32_t *)mm->getVirtualAddress();
        const uint32_t ctl = r[kOtg + 0x1b41];
        if (!(ctl & 1)) { mm->release(); PFBLOG("refresh: OTG0 not enabled (ctl 0x%x), 60 Hz assumed", ctl); return; }
        dumpOtg(r, "boot");
        const auto timingBefore = phx::readOtgTiming(r);
        uint32_t frames; uint64_t ns;
        uint32_t mhz = sampleRefresh(r, &frames, &ns);
        // on by default since 2026-10-25 (83HW: 119.6 Hz measured, looks smoother). Off with the boot-arg -phxfb60 or
        // `sudo nvram phxfb-60=1`; the old one-shot `phxfb-120` is still consumed so a leftover does not linger.
        char a60[8]; takeOneShot("phxfb-120");
        const bool want120 = !PE_parse_boot_argn("-phxfb60", a60, sizeof a60) && !nvramHas("phxfb-60");
        if (!want120) PFBLOG("120 Hz: disabled (-phxfb60 / NVRAM phxfb-60): staying on the firmware's refresh");
        if (want120 && frames >= 4) {
            if (tryHighRefresh(r, mhz)) mhz = sampleRefresh(r, &frames, &ns);
        }
        const auto timingAfter = phx::readOtgTiming(r);
        const uint32_t ht = r[kOtg + 0x1b2a] + 1, vt = r[kOtg + 0x1b2f] + 1;
        mm->release();
        if (!ns || frames < 4 || ht < 100 || vt < 100) { PFBLOG("refresh: OTG0 irregular (ctl 0x%x, %u frames), 60 Hz assumed", ctl, frames); return; }
        static const uint32_t kStd[] = { 48000, 50000, 60000, 75000, 90000, 100000, 120000, 144000, 165000, 240000 };
        for (uint32_t k : kStd) if (mhz > k * 49 / 50 && mhz < k * 51 / 50) { mhz = k; break; }
        if (mhz < 24000 || mhz > 360000) { PFBLOG("refresh: %u mHz measured, out of range - 60 Hz assumed", mhz); return; }
        fRefreshMilliHz = mhz; fHTotal = ht; fVTotal = vt;
        fFrameNs = 1000000000000ull / mhz;
        fPanelTimingValid = phx::decodePanelTiming(timingBefore, timingAfter, fWidth, fHeight, mhz, fPanelTiming);
        PFBLOG("refresh: OTG0 %ux%u totals, %u frames in %llu us -> %u.%03u Hz", ht, vt, frames, ns / 1000, mhz / 1000, mhz % 1000);
    }

    // backlight (phxbl.h): probed at start, driven by PhxBacklight (an IODisplayParameterHandler under this framebuffer)
    IOMemoryMap *fBlMap = nullptr;
    phxbl::Panel fBl;
    void blInit() {
        fBlMap = fPCI ? fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5) : nullptr;
        if (!fBlMap || fBlMap->getLength() < 0x19200u) { BLLOG("no usable MMIO view: no backlight"); OSSafeReleaseNULL(fBlMap); return; }
        fBl.probe((volatile uint32_t *)fBlMap->getVirtualAddress(), (uint32_t)fBlMap->getLength());
    }

public:
    // Test: copy the current frame into the UMA carve-out right after the framebuffer and point HUBP at it, without
    // touching FB_OFFSET. If the picture survives, the engine reads the carve-out and the plain-RAM buffer was the
    // reason the previous attempt went white.
    bool setCarveOut(bool on, bool user = false) {
        if (!fBlMap || !fSurfMap) { PFBLOG("carveout: no MMIO or no framebuffer map"); return false; }
        volatile uint32_t *r = (volatile uint32_t *)fBlMap->getVirtualAddress();
        const uint32_t b = 0x34c0;
        if (on == fCarveOn) { if (user && !on) fCarveWanted = false; return true; }
        if (on) {
            const uint64_t bytes = (uint64_t)fRowBytes * fHeight;
            if (!phxFrameFitsSlot(bytes)) return false;
            const uint32_t fbBase = r[b + 0x0475], fbOff = r[b + 0x0477];
            // fBase is the BAR aperture (0x8b0000000), not the physical address: the scan-out's phys comes from
            // PhxBringup's phx-fb-phys property (0x780000000). Taking fBase here put the copy in the BAR window.
            uint64_t fbPhys = 0;
            if (OSIterator *it = fPCI->getChildIterator(gIOServicePlane)) {
                while (OSObject *o = it->getNextObject()) {
                    IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
                    OSNumber *n = e ? OSDynamicCast(OSNumber, e->getProperty("phx-fb-phys")) : nullptr;
                    if (n) { fbPhys = n->unsigned64BitValue(); break; }
                }
                it->release();
            }
            if (!fbPhys) { PFBLOG("carveout: no phx-fb-phys on the child"); return false; }
            // Exclusive ownership: the 128 MiB arena is the one PhxBringup reserved in its VRAM plan (SCANOUT_RESERVED).
            // A hand-set debug.phxfb_arena is diagnostic only; it cannot make an unowned range usable.
            uint64_t arenaOff = 0, arenaLen = 0;
            if (on) {
                if (!phxDisplayArena(&arenaOff, &arenaLen)) {
                    PFBLOG("carveout: PhxBringup published no display arena (owner reservation missing), refusing");
                    return false;
                }
                if (gArenaMiB && ((uint64_t)gArenaMiB << 20) != arenaOff)
                    PFBLOG("carveout: debug.phxfb_arena=%d is diagnostic, owner arena is 0x%llx MiB",
                           gArenaMiB, (unsigned long long)(arenaOff >> 20));
                if (arenaLen < kCursorOff + (64ull * 64ull * 4ull)) {
                    PFBLOG("carveout: arena 0x%llx/%llu MiB or buffer %llu does not fit",
                           (unsigned long long)arenaOff, (unsigned long long)(arenaLen >> 20),
                           (unsigned long long)bytes);
                    return false;
                }
                if (phxVramOverlapsExcept(arenaOff, arenaLen, arenaOff, arenaLen)) {
                    PFBLOG("carveout: arena VRAM 0x%llx/%llu MiB intersects another reserved range (GPU-06); refusing",
                           (unsigned long long)arenaOff, (unsigned long long)(arenaLen >> 20));
                    return false;
                }
                // The arena is an owner reservation in VRAM space, but the CPU can only write the first BAR0 window.
                // A slot past it would be primed through undecoded MMIO and the pipe would scan unwritten VRAM.
                uint64_t aperLen = 0;
                if (!phxFbApertureLen(&aperLen)) {
                    PFBLOG("carveout: PhxBringup published no phx-fb-aper-len, refusing");
                    return false;
                }
                for (unsigned i = 0; i < 2; i++) {
                    const uint64_t slotRel = (uint64_t)i * kCarveStride;
                    if (slotRel + bytes > arenaLen) {
                        PFBLOG("carveout: buffer %u does not fit arena %llu MiB, refusing",
                               i, (unsigned long long)(arenaLen >> 20));
                        return false;
                    }
                    const uint64_t slotEnd = arenaOff + slotRel + bytes;
                    if (slotEnd > aperLen) {
                        PFBLOG("carveout: buffer %u ends at VRAM 0x%llx past the CPU window 0x%llx, refusing",
                               i, (unsigned long long)slotEnd, (unsigned long long)aperLen);
                        return false;
                    }
                }
            }
            // SC-02: a previous generation's DMA may still own a buffer. Priming now would overwrite pages the
            // engine is writing; wait for the explicit release instead of clearing the flag on disable.
            if (dmaActive()) {
                PFBLOG("carveout: DMA still owns a buffer, refusing to prime");
                return false;
            }
            const uint64_t target = fbPhys + arenaOff;
            const uint64_t stride = kCarveStride;
            for (unsigned i = 0; i < 2; i++) {
                const uint64_t p = target + i * stride;
                if (fCarveMap[i] && (fCarvePhys[i] != p || fCarveCacheUsed[i] != gCarveCache)) {
                    // Rebuild when the pages moved OR when debug.phxfb_cache changed: carve-out can be switched off and
                    // on again, and without this the first mapping of the boot would keep winning forever.
                    fCarveMap[i]->release(); fCarveMap[i] = nullptr;
                }
                if (!fCarveMap[i]) {
                    // Through the BAR the same pages are write-combining (26 ms a frame); through IODeviceMemory they
                    // come out uncached (169 ms, measured 2026-12-07). A frame copy into physically contiguous cached
                    // RAM measured 1414 us (debug.nvaccel_iop_pooltest), so the 20x is the cache attribute, not the
                    // volume: debug.phxfb_cache=1 asks for a write-back view of these very pages first and falls back
                    // to the BAR when XNU refuses to map ordinary memory that way.
                    IOMemoryMap *m = nullptr;
                    int usedMode = 0;   // PM4: the mode actually used for this slot (1 = write-back, 0 = BAR)
                    if (gCarveCache) {
                        if (IOMemoryDescriptor *pmd = IOMemoryDescriptor::withPhysicalAddress(p, bytes, kIODirectionInOut)) {
                            m = pmd->map(kIOMapDefaultCache);
                            pmd->release();
                            if (m) { usedMode = 1; PFBLOG("carveout: buffer %u phys 0x%llx mapped write-back",
                                          i, (unsigned long long)p); }
                            else PFBLOG("carveout: buffer %u write-back map refused, using BAR", i);
                        }
                    }
                    if (!m) {
                        const uint64_t barAddr = fBase + (p - fbPhys);
                        IODeviceMemory *dm = IODeviceMemory::withRange(barAddr, bytes);
                        if (!dm) { PFBLOG("carveout: no BAR memory at 0x%llx (phys 0x%llx)", (unsigned long long)barAddr, (unsigned long long)p); return false; }
                        m = dm->map(kIOMapWriteCombineCache); dm->release();
                        if (!m) { PFBLOG("carveout: BAR map of 0x%llx failed", (unsigned long long)barAddr); return false; }
                        PFBLOG("carveout: buffer %u phys 0x%llx through BAR 0x%llx", i, (unsigned long long)p, (unsigned long long)barAddr);
                    }
                    fCarveMap[i] = m;
                    fCarvePhys[i] = p;
                    fCarveCacheUsed[i] = usedMode;
                }
                if (!gGpuCopy) {
                    bcopy((const void *)fSurfMap->getVirtualAddress(), (void *)fCarveMap[i]->getVirtualAddress(), bytes);
                    __asm__ __volatile__("sfence" ::: "memory");
                    // The two priming copies are made through the same mapping as the frame path: a write-back view keeps
                    // the stores in the CPU cache until something pushes them out, so do it here as well.
                    if (gCarveCache) {
                        const uint8_t *q = (const uint8_t *)fCarveMap[i]->getVirtualAddress();
                        for (uint64_t off = 0; off < bytes; off += 64) __asm__ __volatile__("clwb (%0)" :: "r"(q + off) : "memory");
                        __asm__ __volatile__("sfence" ::: "memory");
                    }
                }
            }
            fCarveWrite = 1; fCarveRead = 0;
            // Tell PhxBringup which physical ranges BOIMPORTPHYS may import: these two buffers and nothing else.
            setProperty("phx-carve-size", (unsigned long long)bytes, 64);
            setProperty("phx-carve-phys-0", (unsigned long long)fCarvePhys[0], 64);
            setProperty("phx-carve-phys-1", (unsigned long long)fCarvePhys[1], 64);
            fCarveOldLo = r[b + 0x060a]; fCarveOldHi = r[b + 0x060b];
            fCarveOldSurfCfg = r[b + 0x05e5];
            __atomic_store_n(&fScanFormat, (uint32_t)(fCarveOldSurfCfg & kHubpSurfFormatMask), __ATOMIC_RELEASE);
            if (gGpuCopy) {
                // The userspace GPU copy owns both buffers. CPU priming into the 63 MiB arena costs ~29 s per buffer
                // (above the 64 MiB fast window), so map and publish them, leave HUBP on the current frame, and let
                // the first plugin flip switch the pipe. If no confirmation arrives, phxGpuCopyWanted() disables this.
                fGpuOnly = true;
                // WindowServer may still be opening its client after GUI login.
                // Allow the initial connection retries only during handoff.
                // The first completed flip replaces this with the 1 s lease.
                __atomic_store_n(&gGpuDeadlineNs, phxNowNs() + 5000000000ull, __ATOMIC_RELEASE);
                fCarveOn = true;
                fCarveWanted = true;
                phxIopShadowInvalidate();
                PFBLOG("carveout: GPU-only, %llu bytes, read 0x%llx write 0x%llx, HUBP stays 0x%08x%08x",
                       bytes, (unsigned long long)fCarvePhys[fCarveRead],
                       (unsigned long long)fCarvePhys[fCarveWrite], fCarveOldHi, fCarveOldLo);
                return true;
            }
            const uint64_t va = ((uint64_t)fbBase << 24) + (fCarvePhys[fCarveRead] - ((uint64_t)fbOff << 24));
            PFBLOG("carveout: double buffered, %llu bytes, read 0x%llx (va 0x%llx) write 0x%llx (old addr 0x%08x%08x)",
                   bytes, (unsigned long long)fCarvePhys[fCarveRead], (unsigned long long)va,
                   (unsigned long long)fCarvePhys[fCarveWrite], fCarveOldHi, fCarveOldLo);
            r[b + 0x060b] = (uint32_t)(va >> 32);
            r[b + 0x060a] = (uint32_t)va;
            fCarveOn = true;
            fCarveWanted = true;
            phxIopShadowInvalidate();   // the buffers were just primed: their old shadows no longer describe them
            IOSleep(30);
            PFBLOG("carveout: ON, HUBP 0x%08x%08x", r[b + 0x060b], r[b + 0x060a]);
            return true;
        }
        r[b + 0x060b] = fCarveOldHi;
        r[b + 0x060a] = fCarveOldLo;
        r[b + 0x05e5] = fCarveOldSurfCfg;
        fCarveOn = false;
        fGpuOnly = false;
        if (user) fCarveWanted = false;   // PM2: an explicit disable is a request, not just an engine state
        fFlipArmed = false;   // the pending swap describes the carve-out, not the boot framebuffer
        // SC-02: do NOT clear fCarveDmaBusy here. The GPU may still be writing those pages; the owner releases them
        // (0x104 {buf,0}) after its fence, and a later enable refuses while any buffer is still busy.
        // drop the BOIMPORTPHYS whitelist with the buffers it describes
        removeProperty("phx-carve-phys-0");
        removeProperty("phx-carve-phys-1");
        removeProperty("phx-carve-size");
        phxIopShadowInvalidate();   // back on the firmware framebuffer: shadows of the carve-out do not apply
        IOSleep(30);
        PFBLOG("carveout: OFF, HUBP 0x%08x%08x", r[b + 0x060b], r[b + 0x060a]);
        return true;
    }
    // DCN 3.1.4 (dcn_3_1_4_offset/sh_mask): HUBPREQ0_DCSURF_FLIP_CONTROL at 0x061b, SURFACE_FLIP_PENDING bit 8;
    // HUBPREQ0_DCSURF_SURFACE_INUSE at 0x0621/0x0622 holds the address the pipe is actually scanning. A software VBL
    // tick proves nothing about the latch. If the hardware has not confirmed, the buffers are NOT swapped: with double
    // buffering there is no free buffer at that moment, and the caller must skip the frame (kIOReturnNotReady) rather
    // than write into the one DCN is still scanning. A clock-gated HUBP or a status that never matches also means
    // "not free" — releasing on a timer would bring the original race back on the exceptional path.
    uint64_t fLastPendingAbs = 0;
    bool carveApplyFlip() {
        if (!fFlipArmed) return true;
        uint32_t ctl = 0xffffffffu;
        uint64_t inuse = 0;
        if (fBlMap) {
            volatile uint32_t *r = (volatile uint32_t *)fBlMap->getVirtualAddress();
            const uint32_t b = 0x34c0;
            ctl = r[b + 0x061b];
            // Linux hubp2_is_flip_pending() compares SURFACE_EARLIEST_INUSE (0x0625/0x0626), not SURFACE_INUSE
            // (0x0621/0x0622): the earliest in-use address is the one the pipe may still read, the ordinary in-use
            // register reads 0 on this HUBP.
            inuse = ((uint64_t)r[b + 0x0626] << 32) | r[b + 0x0625];
        }
        if (ctl != 0xffffffffu) {
            // SURFACE_FLIP_PENDING is the hardware latch: while it is set, the swap has not happened. Measured on
            // 83D3: this HUBP reports SURFACE_INUSE as 0 (the register is not populated), so it can only be used when
            // it is non-zero; a mismatch there is still a refusal. No software timer releases the buffer any more.
            const bool pending = (ctl & 0x100u) != 0;
            const bool inuseMismatch = inuse != 0 && inuse != fFlipPendingVa;
            if (!pending && !inuseMismatch) {
                if (inuse == 0 && !fFlipHwLogged) {
                    fFlipHwLogged = true;
                    PFBLOG("flip: SURFACE_FLIP_PENDING cleared; EARLIEST_INUSE unreadable on this HUBP, using pending");
                }
                const uint64_t sample = mach_absolute_time();
                uint64_t limit; nanoseconds_to_absolutetime(750000, &limit);
                if (fLastPendingAbs && sample - fLastPendingAbs < limit)
                    __atomic_store_n(&gLatchAbs, fLastPendingAbs + (sample - fLastPendingAbs) / 2, __ATOMIC_RELEASE);
                const unsigned t = fCarveRead;
                fCarveRead = fFlipPendingWrite;
                OSAddAtomic64(1, &gPipeLatched);
                fCarveWrite = t;
                fFlipArmed = false;
                fFlipArmedNs = 0;
                return true;
            }
            if (pending) fLastPendingAbs = mach_absolute_time();
            static unsigned long long late;
            if (++late == 240 || late % 600 == 0)
                PFBLOG("flip: pending %d, in-use 0x%llx, want 0x%llx: no free buffer, frames skipped",
                       pending, (unsigned long long)inuse, (unsigned long long)fFlipPendingVa);
            return false;
        }
        // A clock-gated HUBP cannot tell us anything: keep the buffer owned rather than guess.
        static unsigned long long gated;
        if (++gated == 240 || gated % 600 == 0)
            PFBLOG("flip: HUBP status unreadable (0x%x): no free buffer, frames skipped", ctl);
        return false;
    }
    bool carveFlip(bool force = false) {
        if (gUcFreeze && !force) return false;
        if (!fCarveOn || !fBlMap || !fCarveMap[fCarveWrite]) return false;
        if (!carveApplyFlip()) return false;   // the previous request has not latched: no buffer to program
        volatile uint32_t *r = (volatile uint32_t *)fBlMap->getVirtualAddress();
        const uint32_t b = 0x34c0, fbBase = r[b + 0x0475], fbOff = r[b + 0x0477];
        const uint64_t va = ((uint64_t)fbBase << 24) + (fCarvePhys[fCarveWrite] - ((uint64_t)fbOff << 24));
        // Program SURFACE_CONFIG before the address that arms the flip: both belong to the same request and latch at
        // the vupdate. Only the format field is ours; the rest of the register is whatever the firmware left there.
        const uint32_t wantFmt = __atomic_load_n(&fScanFormat, __ATOMIC_ACQUIRE);
        const uint32_t cfg = r[b + 0x05e5];
        const uint32_t curFmt = cfg & kHubpSurfFormatMask;
        if (wantFmt && wantFmt != curFmt) {
            r[b + 0x05e5] = (cfg & ~kHubpSurfFormatMask) | wantFmt;
            static unsigned long long fmtLogs;
            if (++fmtLogs <= 8) PFBLOG("flip: HUBP surface format 0x%x -> 0x%x", curFmt, wantFmt);
        }
        r[b + 0x060b] = (uint32_t)(va >> 32);
        r[b + 0x060a] = (uint32_t)va;
        fLastPendingAbs = 0;
        fFlipArmed = true;
        fFlipArmedNs = mach_absolute_time();
        fFlipPendingWrite = fCarveWrite;
        fFlipPendingVa = va;
        fFlipVbl = (uint64_t)gVblN;
        return true;
    }
    bool setPoolScan(bool on) {
        if (!fBlMap) { PFBLOG("poolscan: no MMIO view"); return false; }
        volatile uint32_t *r = (volatile uint32_t *)fBlMap->getVirtualAddress();
        const uint32_t b = 0x34c0;
        if (on == fPoolScanOn) return true;
        if (on) {
            const size_t bytes = (size_t)fRowBytes * fHeight;
            if (!fScanBuf) {
                IOBufferMemoryDescriptor *nb = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                    kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, 0x0000FFFFFFFFF000ull);
                if (!nb) { PFBLOG("poolscan: no contiguous buffer of %zu bytes", bytes); return false; }
                // D2: only publish the buffer after prepare+map both succeed; a half-made one made the retry skip
                // the block and program HUBP with an unmapped (zero) address.
                if (nb->prepare() != kIOReturnSuccess) { PFBLOG("poolscan: prepare FAILED for %zu bytes", bytes); nb->release(); return false; }
                IOMemoryMap *map = nb->map();
                const uint64_t phys = map ? nb->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone) : 0;
                if (!map || !phys) { PFBLOG("poolscan: buffer would not map (map %p phys 0x%llx)", map, (unsigned long long)phys);
                    if (map) map->release();
                    nb->complete(); nb->release(); return false; }
                fScanBuf = nb; fScanPhys = phys; fScanMap = map;
                PFBLOG("poolscan: buffer %zu bytes at phys 0x%llx", bytes, (unsigned long long)fScanPhys);
            }
            if (!fScanBuf || !fScanMap || !fScanPhys) { PFBLOG("poolscan: buffer is not prepared/mapped"); return false; }
            const uint32_t fbBase = r[b + 0x0475];
            fScanOff = (uint32_t)(fScanPhys & ~0xFFFFFFull);
            const uint64_t va = ((uint64_t)fbBase << 24) + (fScanPhys - fScanOff);
            fOldFbOff = r[b + 0x0477];
            fOldHubpLo = r[b + 0x060a]; fOldHubpHi = r[b + 0x060b];
            PFBLOG("poolscan: fb base 0x%x old offset 0x%x old addr 0x%08x%08x -> off 0x%x va 0x%llx",
                   fbBase, fOldFbOff, fOldHubpHi, fOldHubpLo, fScanOff, (unsigned long long)va);
            r[b + 0x0477] = fScanOff >> 24;
            r[b + 0x060b] = (uint32_t)(va >> 32);
            r[b + 0x060a] = (uint32_t)va;
            fPoolScanOn = true;
            IOSleep(30);
            PFBLOG("poolscan: ON, HUBP 0x%08x%08x offset 0x%x", r[b + 0x060b], r[b + 0x060a], r[b + 0x0477]);
            return true;
        }
        r[b + 0x0477] = fOldFbOff;
        r[b + 0x060b] = fOldHubpHi;
        r[b + 0x060a] = fOldHubpLo;
        fPoolScanOn = false;
        IOSleep(30);
        PFBLOG("poolscan: OFF, restored HUBP 0x%08x%08x offset 0x%x", r[b + 0x060b], r[b + 0x060a], r[b + 0x0477]);
        return true;
    }
    // Read-only: where the display engine says it scans out from (DCN 3.1.4 HUBP0, segment 2 base 0x34C0), and the
    // geometry it believes. A zero address means the panel is not being scanned by HUBP at all, and a page flip would
    // have nothing to program.
    void dumpHubp() {
        if (!fBlMap) { PFBLOG("HUBP0: no MMIO view"); return; }
        volatile uint32_t *r = (volatile uint32_t *)fBlMap->getVirtualAddress();
        const uint32_t b = 0x34c0;
        const uint32_t lo = r[b + 0x060a], hi = r[b + 0x060b];
        const uint32_t pitch = r[b + 0x0607], fc = r[b + 0x061b];
        const uint32_t ac = r[b + 0x05e6], sc = r[b + 0x05e5];
        const uint32_t vmid = r[b + 0x0609], sc2 = r[b + 0x061a], cntl = r[b + 0x05f3];
        const uint32_t ptLo = r[b + 0x055b], ptHi = r[b + 0x055a];
        const uint32_t apLo = r[b + 0x0635], apHi = r[b + 0x0636];
        const uint32_t inLo = r[b + 0x0621], inHi = r[b + 0x0622];
        const uint32_t fbBase = r[b + 0x0475], fbTop = r[b + 0x0476], fbOff = r[b + 0x0477];
        const uint32_t tlb = r[b + 0x0643];
        const uint32_t curCtl = r[b + 0x0678], curLo = r[b + 0x0679], curHi = r[b + 0x067a];
        const uint32_t curSize = r[b + 0x067b], curPos = r[b + 0x067c];
        PFBLOG("HUBP0: addr 0x%08x%08x pitch %u (raw 0x%x) flipctl 0x%x [lock %u type %u pending %u] "
               "addr_cfg 0x%x surf_cfg 0x%x | vmid 0x%x surf_ctl 0x%x dchubp_cntl 0x%x ctx0_pt 0x%08x%08x "
               "| aperture lo 0x%x hi 0x%x (256K units, bytes 0x%llx..0x%llx) inuse 0x%08x%08x "
               "| FB base 0x%x top 0x%x offset 0x%x (16M units, bytes 0x%llx/0x%llx/0x%llx) tlb 0x%x sam %u "
               "| fBase 0x%llx %ux%u row %u refresh %u mHz",
               hi, lo, pitch & 0x3fffu, pitch, fc, fc & 1, (fc >> 1) & 1, (fc >> 8) & 1, ac, sc,
               vmid, sc2, cntl, ptHi, ptLo,
               apLo, apHi, ((uint64_t)apLo) << 18, ((uint64_t)apHi) << 18, inHi, inLo,
               fbBase, fbTop, fbOff, ((uint64_t)fbBase) << 24, ((uint64_t)fbTop) << 24, ((uint64_t)fbOff) << 24,
               tlb, (tlb >> 3) & 3u,
               (unsigned long long)fBase, fWidth, fHeight, fRowBytes, fRefreshMilliHz);
        PFBLOG("HUBP0 cursor: ctl 0x%x (enable %u) addr 0x%08x%08x size 0x%x pos 0x%x (x %u y %u)",
               curCtl, curCtl & 1u, curHi, curLo, curSize, curPos, curPos & 0x3fffu, (curPos >> 16) & 0x3fffu);
        for (uint32_t p = 0; p < 4; p++) {
            const uint32_t o = b + p * 0xdc;
            PFBLOG("HUBP%u: addr 0x%08x%08x pitch %u vmid 0x%x surf_cfg 0x%x flipctl 0x%x dchubp 0x%x",
                   p, r[o + 0x060b], r[o + 0x060a], r[o + 0x0607] & 0x3fffu, r[o + 0x0609] & 0xfu,
                   r[o + 0x05e5] & 0xfu, r[o + 0x061b], r[o + 0x05f3]);
        }
        for (uint32_t base = 0x0590; base < 0x0620; base += 8) {
            PFBLOG("HUBP0 [%#06x] %08x %08x %08x %08x  %08x %08x %08x %08x", b + base,
                   r[b + base], r[b + base + 1], r[b + base + 2], r[b + base + 3],
                   r[b + base + 4], r[b + base + 5], r[b + base + 6], r[b + base + 7]);
        }
    }
    // Test-only: point HUBP0 at another address for two seconds, then put the old one back. Proves whether the engine
    // reads physical addresses (the framebuffer's own phys keeps the picture) or another space (the panel goes black).
    void testScanout(int which) {
        if (!fBlMap) { PFBLOG("scanout test: no MMIO view"); return; }
        uint64_t addr = 0;
        if (which == 1) {
            uint64_t fbPhys = 0;
            if (OSIterator *it = fPCI->getChildIterator(gIOServicePlane)) {
                while (OSObject *o = it->getNextObject()) {
                    IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
                    OSNumber *n = e ? OSDynamicCast(OSNumber, e->getProperty("phx-fb-phys")) : nullptr;
                    if (n) { fbPhys = n->unsigned64BitValue(); break; }
                }
                it->release();
            }
            addr = fbPhys;
        } else if (which == 2) {
            addr = 0x8000000000ull;
        }
        if (!addr) { PFBLOG("scanout test: no address for mode %d", which); return; }
        volatile uint32_t *r = (volatile uint32_t *)fBlMap->getVirtualAddress();
        const uint32_t b = 0x34c0;
        const uint32_t oldLo = r[b + 0x060a], oldHi = r[b + 0x060b];
        PFBLOG("scanout test %d: 0x%08x%08x -> 0x%llx for 2 s", which, oldHi, oldLo, (unsigned long long)addr);
        r[b + 0x060b] = (uint32_t)(addr >> 32);
        r[b + 0x060a] = (uint32_t)addr;
        IOSleep(2000);
        r[b + 0x060b] = oldHi;
        r[b + 0x060a] = oldLo;
        PFBLOG("scanout test %d: restored 0x%08x%08x", which, oldHi, oldLo);
    }
    bool blSet(uint32_t level) { return fBlMap ? fBl.set(level) : false; }
    bool fPowerOff = false;   // PM6: the PM/DPMS source holds the panel dark until its own "on"
    void applyBacklight() {
        if (!fBlMap || (gPhxX & 16)) return;
        // PM6: a brightness of 0 is floored by the curve (196 on a 16-bit DPCD panel): the blank path sends the real
        // zero or disables the OLED enable bit.
        fBl.blank(fBlDark || fPowerOff);
    }
    void blPower(bool on) { if (fBlMap && !(gPhxX & 16)) { fPowerOff = !on; applyBacklight(); } }   // phxfb-x bit 16: leave the backlight alone
    uint32_t blLevel() const { return fBl.level; }
    static constexpr uint32_t kBlLevels = phxbl::Panel::kLevels;
    // the backlight as 0..kBlMax of full; phxbl.h drives the panel (PWM generators, or the OLED's AUX source-backlight)
    bool backlightRead(uint32_t *level) {
        if (!fBlMap || !level || fBl.mode == phxbl::Panel::None) return false;
        *level = (uint32_t)((uint64_t)fBl.level * kBlMax / kBlLevels);
        return true;
    }
    bool backlightWrite(uint32_t level) {
        if (!fBlMap || fBl.mode == phxbl::Panel::None) return false;
        if (level > kBlMax) level = kBlMax;
        return fBl.set((uint32_t)((uint64_t)level * kBlLevels / kBlMax));
    }
    // Display sleep left the backlight lit over a black or torn frame (2026-10-25). Besides brightness 0, a connection
    // powered down goes dark and gets its level back on power-up; a brightness set while dark waits.
    bool fBlDark = false;
    uint32_t fBlSaved = kBlMax;
    bool backlightSet(uint32_t level) {
        if (fBlDark) { fBlSaved = level > kBlMax ? kBlMax : level; return true; }
        return backlightWrite(level);
    }
    void displayPower(bool on) {
        if (!fBacklight || on != fBlDark) return;
        if (!on && !backlightRead(&fBlSaved)) return;
        fBlDark = !on;
        // PM6: one sequential procedure for every power source; an "on" from one source never clears the other's hold.
        applyBacklight();
        if (on && !fBlDark && !fPowerOff) {
            if (!backlightWrite(fBlSaved)) PFBLOG("backlight: restore of level %u FAILED", fBlSaved);
        }
        fBacklight->setProperty("PhxDark", fBlDark);
        PFBLOG("backlight: display power %s, level %u", on ? "on" : "off", fBlSaved);
    }
    bool backlightDark() const { return fBlDark; }
    // which calls reach the panel, newest first, as the registry property PhxTrace (the brightness slider moved and no
    // brightness parameter arrived, 2026-10-25); the log does not reach the unified log
    char fTrace[16][48] = {}; unsigned fTraceN = 0;
    void trace(const char *what, uint32_t a, uint64_t v) {
        char line[48]; snprintf(line, sizeof line, "%s %c%c%c%c=0x%llx", what, (char)(a >> 24), (char)(a >> 16), (char)(a >> 8), (char)a,
                                (unsigned long long)v);
        if (fTraceN && !strcmp(line, fTrace[(fTraceN - 1) % 16])) return;   // repeats of the last call
        strlcpy(fTrace[fTraceN++ % 16], line, sizeof fTrace[0]);
        char all[16 * 48 + 16] = ""; for (unsigned i = 0; i < 16 && i < fTraceN; i++) { strlcat(all, fTrace[(fTraceN - 1 - i) % 16], sizeof all); strlcat(all, "; ", sizeof all); }
        setProperty("PhxTrace", all);
    }
    // the built-in panel is a TFT: AppleBacklightDisplay then drives it (brightness, dimming), as on a MacBook
    IOReturn getAppleSense(IOIndex idx, UInt32 *senseType, UInt32 *primary, UInt32 *extended, UInt32 *displayType) override {
        if (idx != 0 || !fBacklight) return kIOReturnUnsupported;
        if (senseType) *senseType = 0;
        if (primary) *primary = 0;
        if (extended) *extended = 0;
        if (displayType) *displayType = 2;   // kPanelTFTConnect (IOMacOSVideo.h, the NDRV headers)
        return kIOReturnSuccess;
    }
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn enableController() override { return kIOReturnSuccess; }
    // userspace accelerator access: only the two double-buffered carve-out pages, nothing else
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **clientH) override;
    bool ucScanoutInfo(PhxUcScanoutInfo *out) {
        if (!out) return false;
        if (!carveApplyFlip()) return false;   // flip still pending: no buffer is free to hand out
        memset(out, 0, sizeof *out);
        out->size = (uint64_t)fRowBytes * fHeight;
        out->pitch = fRowBytes;
        out->height = fHeight;
        out->readIndex = fCarveRead;
        out->writeIndex = fCarveWrite;
        out->active = fCarveOn ? 1 : 0;
        for (unsigned i = 0; i < kPhxUcBufferCount; i++) out->phys[i] = fCarvePhys[i];
        return fCarveOn;
    }
    IOMemoryDescriptor *ucScanoutMemory(UInt32 idx) {
        if (!fCarveOn || idx >= kPhxUcBufferCount || !fCarvePhys[idx]) return nullptr;
        const uint64_t bytes = (uint64_t)fRowBytes * fHeight;
        return IOMemoryDescriptor::withPhysicalAddress(fCarvePhys[idx], bytes, kIODirectionInOut);
    }
    // reads the buffer back through the BAR mapping the kext already keeps, so the check does not trust the pages the
    // client imported (the two views of the same memory are independent paths)
    bool ucBarChecksum(UInt32 idx, uint64_t *hash, uint64_t *len) {
        if (!fCarveOn || idx >= kPhxUcBufferCount || !fCarveMap[idx] || !hash || !len) return false;
        const volatile uint64_t *p = (const volatile uint64_t *)fCarveMap[idx]->getVirtualAddress();
        const uint64_t bytes = (uint64_t)fRowBytes * fHeight, qwords = bytes / 8;
        uint64_t h = 1469598103934665603ull;
        for (uint64_t i = 0; i < qwords; i++) { h ^= p[i]; h *= 1099511628211ull; }
        *hash = h; *len = bytes;
        return true;
    }
    // the userspace accelerator finished writing the buffer it was handed: show it (the same flip the CPU path makes)
    int ucFlip(uint32_t pixelFormat = 0) {
        if (pixelFormat) {
            const uint32_t dcnFmt = phxHubpFormatForPixelFormat(pixelFormat);
            if (!dcnFmt) return 0;   // unknown source layout: refuse rather than show rainbow pixels
            setScanFormat(dcnFmt);
        }
        return carveFlip(true) ? 1 : 0;
    }
    bool matchesScanout(uint64_t w, uint64_t h, uint64_t row) const {
        return w && h && w == fWidth && h == fHeight && row == fRowBytes && row >= 4 * w;
    }
    void setScanFormat(uint32_t dcnFormat) {
        if (dcnFormat) __atomic_store_n(&fScanFormat, dcnFormat, __ATOMIC_RELEASE);
    }
    bool carveActive() const { return fCarveOn; }
    // GPU-only enable timed out or lost its heartbeat: if no DMA still owns a buffer, restore the old HUBP and let the
    // CPU path use the normal framebuffer. If DMA is busy, keep ownership and retry on the next frame.
    bool gpuOnlyFailed() {
        if (!fGpuOnly) return false;
        if (dmaActive()) return false;
        setCarveOut(false);
        return true;
    }
    // true while the carve-out is mapped write-back, i.e. the frame copy has to be flushed out of the CPU cache
    bool carveCached() const { return fCarveOn && gCarveCache != 0; }
    // which carve-out buffer a scan-out address belongs to: the dirty path keeps one shadow per buffer
    int carveBufferIndex(const void *p) const {
        if (!p) return -1;
        for (unsigned i = 0; i < kPhxUcBufferCount; i++)
            if (fCarveMap[i] && (const void *)fCarveMap[i]->getVirtualAddress() == p) return (int)i;
        return -1;
    }
    // The userspace DMA path quarantines a buffer whose fence did not retire. The kext owns the same buffers for the
    // CPU path, so it must know: writing it from the CPU while the GPU may still be writing it is a race neither side
    // can see. 0x104 from the plugin sets/clears this flag.
    // A read lease belongs to the DMA destination. A query, flip failure or
    // heartbeat timeout cannot prove completion. Only the DMA owner releases it.
    uint32_t fDmaSource[kPhxUcBufferCount]{};
    IOReturn setCarveDmaBusy(int buf, int busy, uint32_t source) {
        if (buf < 0 || buf >= (int)kPhxUcBufferCount) return kIOReturnBadArgument;
        IOLock *l = phxScanLock();
        if (!l) return kIOReturnNoMemory;
        IOLockLock(l);
        IOReturn result = kIOReturnSuccess;
        if (busy) {
            if (!source || source != phxReadyScanLocked() || !gGpuCopy ||
                !fCarveOn || (unsigned)buf != fCarveWrite || fFlipArmed ||
                fCarveDmaBusy[0] || fCarveDmaBusy[1]) {
                result = kIOReturnBusy;
            } else if (phxAccelSurfaceReadAcquire(source)) {
                result = kIOReturnNotReady;
            } else {
                if (source == gScanSurface) gScanClaimed = true;
                else OSAddAtomic64(1, &gPipeDeferred);
                gPrevEligible = false;
                fDmaSource[buf] = source;
                __atomic_store_n(&fCarveDmaBusy[buf], true, __ATOMIC_RELEASE);
            }
        } else if (fDmaSource[buf]) {
            phxAccelSurfaceReadRelease(fDmaSource[buf]);
            fDmaSource[buf] = 0;
            __atomic_store_n(&fCarveDmaBusy[buf], false, __ATOMIC_RELEASE);
        }
        IOLockUnlock(l);
        /* PM3: a wake that was refused because the DMA still owned a buffer is retried when the last buffer is
           released (never on a timer, never while holding the scan lock). */
        if (!busy && result == kIOReturnSuccess && fCarveWanted && !fCarveOn && fAwake) {
            if (!setCarveOut(true)) PFBLOG("carveout: retry after DMA release still refused");
        }
        return result;
    }
    // BackendController: the plugin confirms a completed copy+flip. 1 keeps the CPU path off; 0 immediately restores it,
    // so a failing GPU backend degrades to the known-good CPU copy instead of a frozen picture.
    IOReturn setGpuReady(int ready) {
        if (ready && !gGpuCopy) return kIOReturnNotReady;
        if (ready) {
            // D1: an armed flip that has not latched is a debt. A static screen may renew the heartbeat, but a
            // stalled flip may not: once the debt is older than 250 ms renewal is refused and the GPU producer
            // loses the panel (the 1 s deadline in phxGpuCopyWanted() then restores the CPU copy).
            if (fFlipArmed && fFlipArmedNs) {
                uint64_t limit; nanoseconds_to_absolutetime(250000000ull, &limit);
                if (mach_absolute_time() - fFlipArmedNs > limit) {
                    static unsigned long long refused;
                    if (++refused <= 4 || !(refused % 256))
                        PFBLOG("gpucopy: flip armed but not latched for >250 ms - heartbeat renewal refused (%llu)", refused);
                    return kIOReturnNotReady;
                }
            }
            if (!phxRenewGpu(phxNowNs())) return kIOReturnNotReady;
        } else {
            __atomic_store_n(&gGpuDeadlineNs, 0, __ATOMIC_RELEASE);
            gGpuCopy = 0;
            PFBLOG("gpucopy: plugin reports not ready, CPU path restored");
        }
        return kIOReturnSuccess;
    }

    // Program the HUBP0 cursor plane from the state we keep. DCN 3.1.4: control +0x0678, address +0x0679/+0x067a,
    // size +0x067b, position +0x067c, all relative to the DCN block at 0x34c0. The address is a DCN address
    // (fbBase<<24 + phys - fbOff<<24), the same arithmetic carveFlip() uses, not a GPU VA.
    void cursorApply(bool on) {
        if (!fBlMap) return;
        volatile uint32_t *r = (volatile uint32_t *)fBlMap->getVirtualAddress();
        const uint32_t b = 0x34c0;
        if (on && fCurMap && fCurPhys && fCurW && fCurH) {
            const uint32_t fbBase = r[b + 0x0475], fbOff = r[b + 0x0477];
            const uint64_t va = ((uint64_t)fbBase << 24) + (fCurPhys - ((uint64_t)fbOff << 24));
            r[b + 0x0679] = (uint32_t)va;
            r[b + 0x067a] = (uint32_t)(va >> 32);
            // DCN 3.1.4 masks: SIZE width 24:16, height 8:0 (9 bits each); POSITION x 29:16, y 13:0; CONTROL has
            // CURSOR_ENABLE at bit 0 and CURSOR_MODE at 10:8 (32-bit ARGB pre-multiplied = 2), not a mode bit at 1.
            r[b + 0x067b] = (((fCurW - 1u) & 0x1ffu) << 16) | ((fCurH - 1u) & 0x1ffu);
            const int32_t px = fCurX - fCurHotX, py = fCurY - fCurHotY;
            r[b + 0x067c] = (((uint32_t)px & 0x3fffu) << 16) | ((uint32_t)py & 0x3fffu);
            const uint32_t ctl = r[b + 0x0678] & ~((0x7u << 8) | 0x1u);
            r[b + 0x0678] = ctl | (fCurVisible ? ((2u << 8) | 0x1u) : 0u);
        } else {
            r[b + 0x0678] &= ~0x1u;
        }
    }

    IOReturn setCursorImage(void *cursorImage) override {
        if (!gCursor) return kIOReturnUnsupported;   // software cursor in the frame, as before
        if (!fBlMap) return kIOReturnNotReady;
        const uint32_t W = 64, H = 64;
        if (!fCurMap) {
            uint64_t fbPhys = 0, arenaOff = 0, arenaLen = 0, aperLen = 0;
            const uint64_t bytes = (uint64_t)W * H * 4;
            const uint64_t curOff = kCursorOff;   // +56 MiB inside the 63 MiB arena: after buffer 1, inside BAR0
            if (!phxFbPhys(&fbPhys) || !phxDisplayArena(&arenaOff, &arenaLen) || !phxFbApertureLen(&aperLen)) {
                PFBLOG("cursor: no owner arena/aperture (fbPhys 0x%llx arena 0x%llx/%llu aper 0x%llx)",
                       (unsigned long long)fbPhys, (unsigned long long)arenaOff,
                       (unsigned long long)arenaLen, (unsigned long long)aperLen);
                return kIOReturnNoMemory;
            }
            if (arenaLen < curOff + bytes || arenaOff + curOff + bytes > aperLen) {
                PFBLOG("cursor: slot 0x%llx+%llu does not fit arena 0x%llx/%llu or CPU window 0x%llx",
                       (unsigned long long)arenaOff, (unsigned long long)curOff,
                       (unsigned long long)arenaOff, (unsigned long long)arenaLen,
                       (unsigned long long)aperLen);
                return kIOReturnNoMemory;
            }
            const uint64_t cursorBar = fBase + arenaOff + curOff;
            IODeviceMemory *dm = IODeviceMemory::withRange(cursorBar, bytes);
            if (!dm) { PFBLOG("cursor: no BAR memory at 0x%llx", (unsigned long long)cursorBar); return kIOReturnNoMemory; }
            fCurMap = dm->map(kIOMapWriteCombineCache);
            dm->release();
            if (!fCurMap) { PFBLOG("cursor: BAR map of 0x%llx failed", (unsigned long long)cursorBar); return kIOReturnNoMemory; }
            fCurKva = (void *)fCurMap->getVirtualAddress();
            fCurPhys = fbPhys + arenaOff + curOff;
            PFBLOG("cursor: slot phys 0x%llx (arena 0x%llx +56 MiB), kva %p", (unsigned long long)fCurPhys,
                   (unsigned long long)arenaOff, fCurKva);
        }
        IOHardwareCursorDescriptor desc = {};
        desc.majorVersion = kHardwareCursorDescriptorMajorVersion;
        desc.minorVersion = kHardwareCursorDescriptorMinorVersion;
        desc.width = W; desc.height = H;
        desc.bitDepth = 32;
        desc.supportedSpecialEncodings = kTransparentEncodedPixel;
        IOHardwareCursorInfo info = {};
        info.majorVersion = kHardwareCursorInfoMajorVersion;
        info.minorVersion = kHardwareCursorInfoMinorVersion;
        info.hardwareCursorData = (UInt8 *)fCurKva;
        if (!convertCursorImage(cursorImage, &desc, &info)) {
            static int said; if (!said++) PFBLOG("cursor: convertCursorImage refused the image");
            return kIOReturnUnsupported;
        }
        fCurW = info.cursorWidth ? info.cursorWidth : W;
        fCurH = info.cursorHeight ? info.cursorHeight : H;
        fCurHotX = info.cursorHotSpotX ? info.cursorHotSpotX : 0;
        fCurHotY = info.cursorHotSpotY ? info.cursorHotSpotY : 0;
        fCurLoaded = true;
        static int said2; if (!said2++) PFBLOG("cursor: image %ux%u hotspot %d,%d", fCurW, fCurH, fCurHotX, fCurHotY);
        cursorApply(true);
        return kIOReturnSuccess;
    }

    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override {
        if (!gCursor) return kIOReturnUnsupported;
        fCurX = x; fCurY = y; fCurVisible = visible;
        cursorApply(true);
        return kIOReturnSuccess;
    }
    bool isConsoleDevice() override { return !fBeside; }
    IODeviceMemory *getApertureRange(IOPixelAperture aperture) override {
        if (aperture != kIOFBSystemAperture) return nullptr;
        return IODeviceMemory::withRange(fBase, (IOPhysicalLength)fRowBytes * fHeight);
    }
    IODeviceMemory *getVRAMRange() override { return getApertureRange(kIOFBSystemAperture); }
    const char *getPixelFormats() override { return IO32BitDirectPixels "\0"; }
    IOItemCount getDisplayModeCount() override { PTR("getDisplayModeCount"); return 1; }
    IOReturn getDisplayModes(IODisplayModeID *modes) override { PTR("getDisplayModes"); modes[0] = 1; return kIOReturnSuccess; }
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override {
        // WindowServer failed "obtain mode info" with the single id 1 on 26.7: answer for any id and log which it asked for
        static int n; if (n++ < 20) PFBLOG("getInformationForDisplayMode(%#x)", (unsigned)mode);
        if (!info) return kIOReturnBadArgument;
        bzero(info, sizeof(*info));
        info->maxDepthIndex = 0; info->nominalWidth = fWidth; info->nominalHeight = fHeight;
        // Physical size of the active image, in millimetres, as IODisplayModeInformation defines it; zero means unknown
        // and CoreDisplay falls back to 72 dpi for the whole display (CGDisplayScreenSize was 1016x635 mm).
        info->imageWidth = 302; info->imageHeight = 189;
        info->refreshRate = (IOFixed1616)(((uint64_t)fRefreshMilliHz << 16) / 1000); info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag | kFramebufferSupportsGammaCorrection;
        // 2026-10-25: the mode the panel runs is its native, built-in, accelerated one and may be used for HiDPI; a framebuffer
        // that does not say so gets no scaled ("looks like") modes from CoreDisplay however the display override lists them.
        // `nvram phxfb-x=4` brings the old flags back.
        if (!(gPhxX & 4)) info->flags |= kDisplayModeNativeFlag | kDisplayModeBuiltInFlag | kDisplayModeValidForHiResFlag |
                                         kDisplayModeAcceleratorBackedFlag | kDisplayModeValidForMirroringFlag;
        return kIOReturnSuccess;
    }
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) override { return 0; }
    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture, IOPixelInformation *pi) override {
        static int n; if (n++ < 20) PFBLOG("getPixelInformation(mode %#x, depth %d, aperture %d)", (unsigned)mode, (int)depth, (int)aperture);
        if (aperture != kIOFBSystemAperture || !pi) return kIOReturnUnsupportedMode;
        bzero(pi, sizeof(*pi));
        pi->bytesPerRow = fRowBytes; pi->bitsPerPixel = 32; pi->pixelType = kIORGBDirectPixels;
        pi->componentCount = 3; pi->bitsPerComponent = 8;
        pi->componentMasks[0] = 0x00FF0000; pi->componentMasks[1] = 0x0000FF00; pi->componentMasks[2] = 0x000000FF;
        strlcpy(pi->pixelFormat, IO32BitDirectPixels, sizeof(pi->pixelFormat));
        pi->activeWidth = fWidth; pi->activeHeight = fHeight;
        return kIOReturnSuccess;
    }
    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) override { PTR("getCurrentDisplayMode"); *mode = 1; *depth = 0; return kIOReturnSuccess; }
    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) override { return getCurrentDisplayMode(mode, depth); }
    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) override { PFBLOG("setDisplayMode(%#x, %d)", (unsigned)mode, (int)depth); return kIOReturnSuccess; }
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override {
        static int n; if (n++ < 20) PFBLOG("getTimingInfoForDisplayMode(%#x)", (unsigned)mode);
        if (!info) return kIOReturnUnsupportedMode;
        bzero(info, sizeof(*info));
        info->appleTimingID = kIOTimingIDInvalid;
        // Answer every id (WindowServer probes more than the one mode PhxFB reports); detailed timing only for mode 1.
        if (mode == 1 && fPanelTimingValid) {
            const auto &p = fPanelTiming;
            auto &t = info->detailedInfo.v2;
            t.pixelClock = p.pixelClock;
            // Unknown clock error bounds stay zero; do not enable clock-based VBL throttling.
            t.horizontalActive = p.width; t.horizontalBlanking = p.hTotal - p.width;
            t.horizontalSyncOffset = p.hSyncOffset; t.horizontalSyncPulseWidth = p.hSyncWidth;
            t.verticalActive = p.height; t.verticalBlanking = p.vTotal - p.height;
            t.verticalSyncOffset = p.vSyncOffset; t.verticalSyncPulseWidth = p.vSyncWidth;
            t.signalConfig = kIODigitalSignal;
            t.horizontalSyncConfig = p.hPositive ? kIOSyncPositivePolarity : 0;
            t.verticalSyncConfig = p.vPositive ? kIOSyncPositivePolarity : 0;
            info->flags = kIODetailedTimingValid;
        }
        return kIOReturnSuccess;
    }
    // WindowServer ended with display id 0 on 26.7: CoreDisplay names a display from its EDID, and PhxFB published none (the
    // firmware lit the panel; there is no DDC on an eDP panel). One synthetic 128-byte EDID 1.4 block describes the panel
    // at the mode PhxFB reports (CVT reduced blanking), vendor LEN, name "Built-in".
    bool hasDDCConnect(IOIndex idx) override { return idx == 0; }
    IOReturn getDDCBlock(IOIndex idx, UInt32 bn, IOSelect type, IOOptionBits, UInt8 *data, IOByteCount *len) override {
        PFBLOG("getDDCBlock(conn %d, block %u, type %u, len %llu)", (int)idx, (unsigned)bn, (unsigned)type, len ? (unsigned long long)*len : 0ull);
        if (idx != 0 || !data || !len || *len < 128 || bn < 1 || bn > 2) return kIOReturnNoDevice;
        memcpy(data, kRealEdidData + (bn - 1) * 128, 128);
        *len = 128;
        return kIOReturnSuccess;
    }
    IOItemCount getConnectionCount() override { return 1; }
    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **iref) override {
        if (type == kIOFBVBLInterruptType) {
            for (Irq &q : fVbl) if (!q.proc) {
                q.target = target; q.ref = ref; __atomic_store_n(&q.proc, proc, __ATOMIC_RELEASE);
                PFBLOG("VBL handler %u: %s", (unsigned)(&q - fVbl), target ? target->getMetaClass()->getClassName() : "(no target)");
                if (iref) *iref = &q;
                return kIOReturnSuccess;
            }
            PFBLOG("VBL handler refused: all %u taken", (unsigned)(sizeof fVbl / sizeof fVbl[0]));
            return kIOReturnNoResources;
        }
        if (type == kIOFBConnectInterruptType) {
            fConnect = { proc, target, ref }; if (iref) *iref = &fConnect;
            PFBLOG("connect handler registered: %s", target ? target->getMetaClass()->getClassName() : "(none)");
            // The connection never "changed" for a framebuffer the firmware lit, so IOFramebuffer never probed the panel
            // (no getDDCBlock call, no display connect, display id 0 in WindowServer): raise it ourselves, twice.
            __atomic_add_fetch(&fTimerSubmitters, 1u, __ATOMIC_SEQ_CST);
            if (!__atomic_load_n(&fStopping, __ATOMIC_SEQ_CST) && fConnCall && !(gPhxX & 64)) { fConnShots = 2; uint64_t dl; clock_interval_to_deadline(500, kMillisecondScale, &dl); thread_call_enter_delayed(fConnCall, dl); }
            __atomic_sub_fetch(&fTimerSubmitters, 1u, __ATOMIC_SEQ_CST);
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }
    IOReturn unregisterInterrupt(void *iref) override {
        for (Irq &q : fVbl) if (iref == &q) __atomic_store_n(&q.proc, (IOFBInterruptProc)nullptr, __ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }
    IOReturn setInterruptState(void *, UInt32) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *, bool) override { return kIOReturnSuccess; }
    IOReturn setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setApertureEnable(IOPixelAperture, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override { return kIOReturnSuccess; }
    // power and connection answers as NullMoth's NMIntelFB/NVRMFB give them: acknowledge at once, never queue on the
    // controller thread (a base-class power change waited 45 s for an acknowledge and froze WindowServer restarts)
    IOReturn setPowerState(unsigned long ordinal, IOService *) override {
        // The display pipe does not keep our scan-out address across a power cycle: the panel woke up black
        // (2026-12-07). Put the engine back on the boot framebuffer before it sleeps, retake it after wake.
        // Do NOT clear fCarveOn first: setCarveOut(false) starts with `if (on == fCarveOn) return true`, so clearing
        // the flag here made it return immediately and the old HUBP address was never restored.
        fAwake = ordinal != 0;
        if (!ordinal && fCarveOn) setCarveOut(false);
        if (ordinal) blPower(true);
        if (ordinal && fCarveWanted && !fCarveOn) {
            if (!setCarveOut(true)) PFBLOG("carveout: wake re-arm refused (DMA owns a buffer?), will retry on release");
        }
        handleEvent(ordinal ? kIOFBNotifyDidPowerOn : kIOFBNotifyWillPowerOff);
        if (!ordinal) blPower(false);
        return kIOPMAckImplied;
    }
    IOReturn setAttribute(IOSelect attribute, uintptr_t value) override {
        trace("attr", attribute, value);
        seenAttr("setAttribute", 0, attribute, value);
        PTR("setAttribute('%c%c%c%c', %#lx)", (char)(attribute >> 24), (char)(attribute >> 16), (char)(attribute >> 8), (char)attribute, (unsigned long)value);
        if (attribute == kIOWindowServerActiveAttribute) return kIOReturnSuccess;
        if (attribute == kIOPowerAttribute) {
            displayPower(value != 0);
            if (value) { blPower(true); IOReturn r = IOFramebuffer::setAttribute(attribute, value); handleEvent(kIOFBNotifyDidPowerOn);
                         return r == kIOReturnUnsupported ? kIOReturnSuccess : r; }
            handleEvent(kIOFBNotifyWillPowerOff);
            blPower(false);
            IOReturn r = IOFramebuffer::setAttribute(attribute, value);
            return r == kIOReturnUnsupported ? kIOReturnSuccess : r;
        }
        return IOFramebuffer::setAttribute(attribute, value);
    }
    IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override {
        seenAttr("getAttribute", 0, attribute, 0);
        PTR("getAttribute('%c%c%c%c')", (char)(attribute >> 24), (char)(attribute >> 16), (char)(attribute >> 8), (char)attribute);
        if (attribute == kIOWindowServerActiveAttribute) { if (value) *value = 1; return kIOReturnSuccess; }
        return IOFramebuffer::getAttribute(attribute, value);
    }
    IOReturn setAttributeForConnection(IOIndex idx, IOSelect attribute, uintptr_t value) override {
        trace("conn", attribute, value);
        seenAttr("setAttributeForConnection", (uint32_t)idx, attribute, value);
        PTR("setAttributeForConnection(%d, '%c%c%c%c', %#lx)", (int)idx, (char)(attribute >> 24), (char)(attribute >> 16), (char)(attribute >> 8), (char)attribute, (unsigned long)value);
        switch (attribute) {
        case kConnectionPower:
            displayPower(value != 0);
            return kIOReturnSuccess;
        case kConnectionColorModesSupported: case kConnectionColorDepthsSupported:
        case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported: case kConnectionColorMode:
        case kConnectionDisplayFlags: case kConnectionFlags:
            return kIOReturnSuccess;
        default: return IOFramebuffer::setAttributeForConnection(idx, attribute, value);
        }
    }
    IOReturn getAttributeForConnection(IOIndex idx, IOSelect attr, uintptr_t *value) override {
        seenAttr("getAttributeForConnection", (uint32_t)idx, attr, 0);
        PTR("getAttributeForConnection(%d, '%c%c%c%c')", (int)idx, (char)(attr >> 24), (char)(attr >> 16), (char)(attr >> 8), (char)attr);
        if (idx != 0) return kIOReturnBadArgument;
        // AppleDisplay asks kConnectionSupportsHLDDCSense with a NULL value before it reads the EDID: answer it first
        if (attr == kConnectionSupportsHLDDCSense) return kIOReturnSuccess;
        if (!value) return kIOReturnBadArgument;
        switch (attr) {
        case kConnectionEnable: case kConnectionCheckEnable: *value = 1; return kIOReturnSuccess;
        case kConnectionFlags: *value = (gPhxX & 1) ? 0 : kIOConnectionBuiltIn; return kIOReturnSuccess;
        case kConnectionColorModesSupported: case kConnectionColorMode: *value = 0x00000001; return kIOReturnSuccess;
        case kConnectionColorDepthsSupported: case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported:
            *value = 0x00000002; return kIOReturnSuccess;
        default: return IOFramebuffer::getAttributeForConnection(idx, attr, value);
        }
    }
    IOReturn connectFlags(IOIndex c, IODisplayModeID m, IOOptionBits *flags) override {
        PTR("connectFlags(%d, %#x)", (int)c, (unsigned)m);
        if (flags) *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
        return kIOReturnSuccess;
    }
    // The accelerator's display pipe asks for the scan-out: its CPU mapping (frames are copied in) and its physical
    // address in the GPU's VRAM aperture. With no address the pipe got no framebuffer resource, and IOAcceleratorFamily
    // marks a display pipe active only once one exists (init_framebuffer_resource sets +0x298): every WindowServer
    // transaction ended kIOReturnNotReady and no frame reached the panel (2026-10-20).
    // The scan-out through the carve-out, once PhxBringup has published where the carve-out sits (phx-fb-phys) and only
    // if that view holds the pixels the BAR shows. NULL (copy through the BAR) until then.
    IOMemoryMap *aliasMap() {
        if (fAliasMap || fAliasTries >= 3) return fAliasMap;
        if (!OSCompareAndSwap(0, 1, &fAliasBusy)) return nullptr;
        if (!fAliasMap && fAliasTries < 3) {
            fAliasTries++;
            uint64_t fbPhys = 0, barOff = ~0ull;
            if (OSIterator *it = fPCI->getChildIterator(gIOServicePlane)) {
                while (OSObject *o = it->getNextObject()) {
                    IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
                    OSNumber *n = e ? OSDynamicCast(OSNumber, e->getProperty("phx-fb-phys")) : nullptr;
                    if (n) { fbPhys = n->unsigned64BitValue(); break; }
                }
                it->release();
            }
            for (uint32_t i = 0; i < fPCI->getDeviceMemoryCount(); i++) {
                IODeviceMemory *dm = fPCI->getDeviceMemoryWithIndex(i);
                if (dm && fBase >= dm->getPhysicalAddress() && fBase - dm->getPhysicalAddress() < dm->getLength()) {
                    barOff = fBase - dm->getPhysicalAddress();
                    break;
                }
            }
            const uint64_t phys = fbPhys + barOff, bytes = (uint64_t)fRowBytes * fHeight;
            IOMemoryMap *m = nullptr;
            if (fbPhys && barOff != ~0ull)
                if (IODeviceMemory *dm = IODeviceMemory::withRange(phys, bytes)) { m = dm->map(gWbScanout ? kIOMapDefaultCache : kIOMapWriteCombineCache); dm->release(); }
            if (m) {
                const volatile uint32_t *a = (const volatile uint32_t *)m->getVirtualAddress();
                const volatile uint32_t *b = (const volatile uint32_t *)fSurfMap->getVirtualAddress();
                const uint64_t words = bytes / 4, step = words / 4096 ? words / 4096 : 1;
                unsigned same = 0, nz = 0, n = 0;
                for (uint64_t w = 0; w < words; w += step, n++) { const uint32_t x = a[w], y = b[w]; same += x == y; nz += y != 0; }
                PFBLOG("alias: scan-out at BAR offset 0x%llx = system RAM 0x%llx: %u of %u samples match the BAR (%u non-zero)",
                       barOff, phys, same, n, nz);
                if (same == n && nz) fAliasMap = m; else m->release();
            } else {
                PFBLOG("alias: carve-out 0x%llx, scan-out BAR offset 0x%llx: no system-RAM view, copying through the BAR", fbPhys, barOff);
            }
        }
        fAliasBusy = 0;
        return fAliasMap;
    }
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override {
        if (fn && fn->isEqualTo(NVRM_VRAM_FN_SCANOUT)) {
            NVRMVramRequest *r = (NVRMVramRequest *)p1;
            if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
            if (!fSurfMap) return kIOReturnNotReady;
            // The CPU copy is about to write: only a buffer whose flip has latched is free. While the flip is pending
            // there is no free buffer at all, so skip the frame instead of racing DCN.
            if (!carveApplyFlip()) return kIOReturnNotReady;
            if (fCarveOn && dmaActive()) return kIOReturnNotReady;
            if (fCarveOn && fCarveMap[fCarveWrite]) {
                r->kva = (void *)fCarveMap[fCarveWrite]->getVirtualAddress();
                r->phys = fCarvePhys[fCarveWrite];
            } else if (fPoolScanOn && fScanMap) {
                r->kva = (void *)fScanMap->getVirtualAddress();
                r->phys = fScanPhys;
            } else {
                IOMemoryMap *alias = gAlias ? aliasMap() : nullptr;
                r->kva = (void *)(alias ? alias : fSurfMap)->getVirtualAddress();
                r->phys = fBase;
            }
            r->actualSize = round_page_64((uint64_t)fRowBytes * fHeight);
            r->width = fWidth; r->height = fHeight; r->pitch = fRowBytes;
            return kIOReturnSuccess;
        }
        if (fn && fn->isEqualTo(NVRM_VRAM_FN_ALLOC)) return vramAlloc((NVRMVramRequest *)p1);
        if (fn && fn->isEqualTo(NVRM_VRAM_FN_FREE)) return vramFree((NVRMVramRequest *)p1);
        if (fn && (fn->isEqualTo(NVRM_GPUVA_FN_HANDLES) || fn->isEqualTo(NVRM_GPUVA_FN_ALLOC) || fn->isEqualTo(NVRM_GPUVA_FN_MAP) ||
                   fn->isEqualTo(NVRM_GPUVA_FN_FREE)))
            return rmCall(fn, p1);
        return IOFramebuffer::callPlatformFunction(fn, wait, p1, p2, p3, p4);
    }
};

OSDefineMetaClassAndStructors(PhxAMDFB, IOFramebuffer)

static void phxfbDumpHubp() {
    if (gHubpFb) gHubpFb->dumpHubp();
    else PFBLOG("HUBP0: no framebuffer registered");
}
extern "C" void phxCarveFlipIfPending() {
    if (gHubpFb) gHubpFb->carveFlip();
}
// nvrm-accel asks before its CPU copy: the userspace accelerator already put this frame in the carve-out write buffer.
// gpucopy=1 is only a request until the plugin confirms a completed copy+flip (0x105). Until then there is a 500 ms
// handshake window; if no confirmation arrives the CPU copy is restored by itself, so a broken GPU backend can never
// leave the panel frozen.
extern "C" int phxGpuCopyWanted() {
    if (!gGpuCopy || !gHubpFb || !gHubpFb->carveActive()) return 0;
    const uint64_t deadline = __atomic_load_n(&gGpuDeadlineNs, __ATOMIC_ACQUIRE);
    if (!deadline) return 0;
    const uint64_t now = phxNowNs();
    if (now <= deadline) return 1;
    // A concurrent renewal wins. Only one caller can perform fallback.
    if (!phxExpireGpu(deadline, now))
        return gGpuCopy && __atomic_load_n(&gGpuDeadlineNs, __ATOMIC_ACQUIRE) != 0;
    gGpuCopy = 0;
    const bool off = gHubpFb && gHubpFb->gpuOnlyFailed();
    PFBLOG("gpucopy: deadline expired by %llu us, CPU path restored (GPU-only disabled %d)",
           (unsigned long long)((now - deadline) / 1000), off);
    return 0;
}
// The frame path copied into a write-back mapping (debug.phxfb_cache=1): the stores sit dirty in the CPU cache and have
// to be pushed out before the display engine scans them, exactly like the older debug.phxfb_wb mode.
extern "C" int phxCarveCached() {
    return gHubpFb && gHubpFb->carveCached() ? 1 : 0;
}
extern "C" int phxCarveBufferIndex(const void *p) {
    return gHubpFb ? gHubpFb->carveBufferIndex(p) : -1;
}
// nvrm-accel records the surface its transaction is about, so the userspace copy picks the frame the pipe will show
extern "C" void phxSetScanSurface(uint32_t id) {
    // The userspace copy sees a frame one transaction late: by the time nvmtl's part lands, the pipe has already moved
    // on to the next surface. Track whether the prior transaction still needs a copy.
    IOLock *l = phxScanLock();
    if (!l) {
        const uint32_t previous = __atomic_load_n(&gScanSurface, __ATOMIC_ACQUIRE);
        if (id != previous) { __atomic_store_n(&gPrevScanSurface, previous, __ATOMIC_RELEASE); __atomic_store_n(&gScanSurface, id, __ATOMIC_RELEASE); }
        return;
    }
    IOLockLock(l);
    phxAdvanceScanLocked(id);
    IOLockUnlock(l);
}
// Publish intent only. No CPU mapping, source read or destination reservation.
// The plugin checks completion and setCarveDmaBusy acquires the actual read lease.
extern "C" bool phxPublishGpuSurface(IOService *fb, uint32_t id, uint64_t w, uint64_t h, uint64_t row, uint32_t pixelFormat) {
    PhxAMDFB *panel = gHubpFb;
    const uint32_t dcnFmt = phxHubpFormatForPixelFormat(pixelFormat);
    if (!panel || fb != panel || !id || !dcnFmt || !panel->matchesScanout(w, h, row) || !phxGpuCopyWanted()) return false;
    // The userspace GPU copy moves the surface's bytes verbatim, so tell HUBP which layout it will scan before the
    // plugin sees the new surface id and flips to it.
    panel->setScanFormat(dcnFmt);
    phxSetScanSurface(id);
    OSAddAtomic64(1, &gPipePublished);
    return true;
}
// The CPU fallback narrows every surface it copies to 8-bit BGRA, so it declares that format before its flip.
extern "C" bool phxSetScanPixelFormat(uint32_t pixelFormat) {
    PhxAMDFB *panel = gHubpFb;
    const uint32_t dcnFmt = phxHubpFormatForPixelFormat(pixelFormat);
    if (!panel || !dcnFmt) return false;
    panel->setScanFormat(dcnFmt);
    return true;
}
extern "C" uint32_t phxScanSurface() {
    IOLock *l = phxScanLock(); if (!l) return __atomic_load_n(&gScanSurface, __ATOMIC_ACQUIRE);
    IOLockLock(l); const uint32_t id = gScanSurface; IOLockUnlock(l); return id;
}
extern "C" uint32_t phxPrevScanSurface() {
    IOLock *l = phxScanLock(); if (!l) return __atomic_load_n(&gPrevScanSurface, __ATOMIC_ACQUIRE);
    IOLockLock(l); const uint32_t id = gPrevScanSurface; IOLockUnlock(l); return id;
}
extern "C" int phxUcScanSurfaces(uint64_t *out, size_t count) {
    if (!out || count < 2) return -1;
    IOLock *l = phxScanLock(); if (!l) return -1;
    IOLockLock(l);
    // 0x103 is a snapshot. WindowServer may query many times without copying.
    out[0] = phxReadyScanLocked();
    out[1] = out[0] == gScanSurface ? gPrevScanSurface : gScanSurface;
    IOLockUnlock(l);
    return 0;
}
// Direct entry points for the accelerator's proxy user client: WindowServer cannot open PhxAMDFB itself, and nesting a
// user client inside another one does not work either (the inner externalMethod is refused), so the proxy calls these.
extern "C" int phxUcScanoutInfo(void *out, size_t sz) {
    if (!gHubpFb || !out || sz < sizeof(PhxUcScanoutInfo)) return -1;
    PhxUcScanoutInfo info{};
    const bool on = gHubpFb->ucScanoutInfo(&info);
    memcpy(out, &info, sizeof info);
    return on ? 0 : -2;
}
extern "C" int phxUcFlipNowFormat(uint32_t pixelFormat) {
    return gHubpFb ? gHubpFb->ucFlip(pixelFormat) : 0;
}
extern "C" int phxUcFlipNow() {
    const int flipped = gHubpFb ? gHubpFb->ucFlip() : 0;
    return flipped;
}
extern "C" IOReturn phxUcSetDmaBusy(int buf, int busy, uint32_t source) { return gHubpFb ? gHubpFb->setCarveDmaBusy(buf, busy, source) : kIOReturnNotReady; }
extern "C" IOReturn phxUcSetGpuReady(int ready) {
    return gHubpFb ? gHubpFb->setGpuReady(ready) : kIOReturnNotReady;
}
extern "C" IOMemoryDescriptor *phxUcBufferMemory(uint32_t idx) {
    return gHubpFb ? gHubpFb->ucScanoutMemory(idx) : nullptr;
}
static bool phxfbSetCarveOut(int on) {
    if (gHubpFb) return gHubpFb->setCarveOut(on != 0, true);
    PFBLOG("carveout: no framebuffer registered");
    return false;
}
static void phxfbSetPoolScan(int on) {
    if (gHubpFb) gHubpFb->setPoolScan(on != 0);
    else PFBLOG("poolscan: no framebuffer registered");
}
static void phxfbTestScanout(int which) {
    if (gHubpFb) gHubpFb->testScanout(which);
    else PFBLOG("scanout test: no framebuffer registered");
}

// log each distinct framebuffer attribute selector the first time it is seen (backlight hunt, 2026-10-25): which selector does the
// brightness slider use, if not the IODisplay parameter handler
static void seenAttr(const char *kind, uint32_t idx, uint32_t attr, uintptr_t value)
{
    static uint32_t seen[96]; static int n = 0;
    for (int i = 0; i < n; i++) if (seen[i] == (attr ^ (idx << 28) ^ (kind[0] << 24))) return;
    if (n >= 96) return;
    seen[n++] = attr ^ (idx << 28) ^ (kind[0] << 24);
    auto pc = [](uint32_t c) { return (c >= 32 && c < 127) ? (char)c : '.'; };
    BLLOG("first %s(%u, '%c%c%c%c' %#x, %#lx)", kind, idx, pc(attr >> 24), pc((attr >> 16) & 255), pc((attr >> 8) & 255), pc(attr & 255), attr, (unsigned long)value);
}
// The panel's brightness as a display parameter. IOGraphics looks for parameter handlers under the framebuffer, and
// takes a built-in TFT panel for a backlit one (AppleBacklightDisplay) only while a service named "backlight" exists.
class PhxBacklight : public IODisplayParameterHandler {
    OSDeclareDefaultStructors(PhxBacklight)
    PhxAMDFB *fFB = nullptr;
    uint32_t fLevel = kBlMax;
public:
    static PhxBacklight *withFramebuffer(PhxAMDFB *fb) {
        PhxBacklight *b = new PhxBacklight;
        if (b && !b->init()) OSSafeReleaseNULL(b);
        if (b) { b->fFB = fb; fb->backlightRead(&b->fLevel); }
        return b;
    }
    bool setDisplay(IODisplay *display) override {
        if (!display) return true;
        OSObject *p = display->copyProperty(gIODisplayParametersKey);
        OSDictionary *cur = OSDynamicCast(OSDictionary, p);
        OSDictionary *params = cur ? OSDictionary::withDictionary(cur) : OSDictionary::withCapacity(2);
        OSSafeReleaseNULL(p);
        if (!params) return false;
        fFB->backlightRead(&fLevel);
        IODisplay::addParameter(params, gIODisplayBrightnessKey, 0, kBlMax);
        IODisplay::setParameter(params, gIODisplayBrightnessKey, (SInt32)fLevel);
        // CoreBrightness sets the linear ones, as an Intel MacBook's framebuffer offers them: with "brightness" alone
        // the slider moved and no parameter ever reached the panel (2026-10-25)
        const OSSymbol *linear[] = { gIODisplayLinearBrightnessKey, gIODisplayUsableLinearBrightnessKey };
        for (const OSSymbol *k : linear) { IODisplay::addParameter(params, k, 0, kBlMax); IODisplay::setParameter(params, k, (SInt32)fLevel); }
        display->setProperty(gIODisplayParametersKey, params);
        params->release();
        PFBLOG("backlight: brightness parameter on %s, %u of %u", display->getName(), fLevel, kBlMax);
        return true;
    }
    // the last parameter set, in the registry: PhxAMDFB's log does not reach the unified log
    uint32_t fSets = 0;
    bool doIntegerSet(OSDictionary *, const OSSymbol *paramName, UInt32 value) override {
        setProperty("PhxLastParam", const_cast<OSSymbol *>(paramName)); setProperty("PhxLastValue", value, 32); setProperty("PhxSets", ++fSets, 32);
        fFB->trace(paramName->getCStringNoCopy(), 0x20202020, value);
        setProperty("PhxDark", fFB->backlightDark());
        if (paramName != gIODisplayBrightnessKey && paramName != gIODisplayLinearBrightnessKey
            && paramName != gIODisplayUsableLinearBrightnessKey) return false;
        if (!fFB->backlightSet(value)) return false;
        fLevel = value > kBlMax ? kBlMax : value;
        return true;
    }
    bool doDataSet(const OSSymbol *, OSData *) override { return false; }
    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *d = OSDynamicCast(OSDictionary, properties);
        if (OSCollectionIterator *it = d ? OSCollectionIterator::withCollection(d) : nullptr) {
            while (const OSSymbol *k = OSDynamicCast(OSSymbol, it->getNextObject())) fFB->trace(k->getCStringNoCopy(), 0x2a2a2a2a, 0);
            it->release();
        }
        return kIOReturnUnsupported;
    }
    bool doUpdate() override { return true; }
};
OSDefineMetaClassAndStructors(PhxBacklight, IODisplayParameterHandler)

static IOService *phxBacklightCreate(PhxAMDFB *fb)
{
    PhxBacklight *b = PhxBacklight::withFramebuffer(fb);
    if (!b) return nullptr;
    b->setName("backlight");
    if (!b->attach(fb)) { b->release(); return nullptr; }
    b->registerService();
    return b;
}

// One boot per arming: `nvram <name>=1` lets the next start use the feature, and start removes the variable and
// commits NVRAM at once, so a boot that panics (or shows a black panel) after this point comes back without hands.
static bool takeOneShot(const char *name)
{
    // AppleEFINVRAM publishes /options late: the kext's start can run before it exists, and a boot armed with
    // `nvram phxfb-boot=1` then looked unarmed (2026-12-07). Wait for it, up to two seconds.
    IORegistryEntry *opts = nullptr;
    for (int i = 0; i < 100 && !opts; i++) {
        opts = IORegistryEntry::fromPath("/options", gIODTPlane);
        if (!opts) IOSleep(20);
    }
    if (!opts) return false;
    OSObject *o = opts->copyProperty(name);
    const bool armed = o != nullptr;
    bool stuck = false;
    OSSafeReleaseNULL(o);
    if (armed) {
        opts->removeProperty(name);
        // the forced commit: the throttled one (IONVRAM-SYNCNOW) left the variable in flash once, and the boot after a
        // panic took the panel again (2026-10-20)
        if (OSString *why = OSString::withCString("phxfb")) { opts->setProperty("IONVRAM-FORCESYNCNOW-PROPERTY", why); why->release(); }
        o = opts->copyProperty(name);
        stuck = o != nullptr;
        PFBLOG("NVRAM %s taken (%s)", name, stuck ? "STILL SET: removal refused, ignoring it" : "removed and committed");
        OSSafeReleaseNULL(o);
    }
    opts->release();
    return armed && !stuck;
}
static bool nvramHas(const char *name)
{
    IORegistryEntry *opts = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!opts) return false;
    OSObject *o = opts->copyProperty(name);
    const bool has = o != nullptr;
    OSSafeReleaseNULL(o); opts->release();
    return has;
}
static bool takeBootArming() { return takeOneShot("phxfb-boot"); }

static void readExperimentSwitch()
{
    IORegistryEntry *opts = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!opts) return;
    OSObject *o = opts->copyProperty("phxfb-x");
    char buf[16] = {0};
    if (OSData *d = OSDynamicCast(OSData, o)) { unsigned n = d->getLength() < 15 ? d->getLength() : 15; memcpy(buf, d->getBytesNoCopy(), n); }
    else if (OSString *st = OSDynamicCast(OSString, o)) strlcpy(buf, st->getCStringNoCopy(), sizeof buf);
    else if (OSNumber *nn = OSDynamicCast(OSNumber, o)) snprintf(buf, sizeof buf, "%u", nn->unsigned32BitValue());
    OSSafeReleaseNULL(o); opts->release();
    uint32_t v = 0; for (const char *c = buf; *c >= '0' && *c <= '9'; c++) v = v * 10 + (uint32_t)(*c - '0');
    gPhxX = v; phxbl::gPhxBlNoOled = (v & 32) != 0; PFBLOG("experiment switch phxfb-x = %u", v);
}

bool PhxAMDFB::start(IOService *provider)
{
    char arg[8];
    if (PE_parse_boot_argn("-phxfboff", arg, sizeof arg)) { PFBLOG("-phxfboff: leaving the firmware framebuffer"); return false; }
    readExperimentSwitch();
    if (!takeBootArming()) { PFBLOG("NVRAM phxfb-boot not set: leaving the firmware framebuffer this boot"); return false; }
    fPCI = OSDynamicCast(IOPCIDevice, provider);
    if (!fPCI) return false;
    if (OSIterator *it = fPCI->getChildIterator(gIOServicePlane)) {
        while (OSObject *o = it->getNextObject())
            if (o != this && OSDynamicCast(IOFramebuffer, o)) fBeside = true;
        it->release();
    }
    PE_Video v;
    bzero(&v, sizeof(v));
    IOPlatformExpert *pe = getPlatform();
    if (!pe || pe->getConsoleInfo(&v) != kIOReturnSuccess || !v.v_baseAddr || v.v_depth != 32 || !v.v_width || !v.v_height ||
        v.v_width > 16384 || v.v_height > 16384 || v.v_rowBytes < v.v_width * 4 ||
        v.v_rowBytes > 0xffffffffull || (v.v_rowBytes & 3)) {
        PFBLOG("no usable boot console (base 0x%lx %lux%lu depth %lu row %lu): leaving the firmware framebuffer",
               v.v_baseAddr, v.v_width, v.v_height, v.v_depth, v.v_rowBytes);
        return false;
    }
    fWidth = (uint32_t)v.v_width; fHeight = (uint32_t)v.v_height; fRowBytes = (uint32_t)v.v_rowBytes;
    // Only BAR0 contains scanout memory. Never sample doorbells or registers.
    IODeviceMemory *bar0 = fPCI->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!bar0) return false;
    const uint64_t aperture = bar0->getPhysicalAddress(), length = bar0->getLength();
    const uint64_t frameBytes = (uint64_t)fRowBytes * fHeight;
    if (!aperture || length > UINT64_MAX - aperture || frameBytes > length) return false;
    uint64_t base = v.v_baseAddr;
    if (base >= 0xFFFF800000000000ull) {
        const volatile uint32_t *con = (const volatile uint32_t *)(uintptr_t)base;
        const uint32_t probeBytes = frameBytes < 65536 ? (uint32_t)frameBytes : 65536;
        IODeviceMemory *sub = IODeviceMemory::withSubRange(bar0, 0, probeBytes);
        IOMemoryMap *m = sub ? sub->map(kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(sub);
        if (!m) return false;
        const volatile uint32_t *bar = (const volatile uint32_t *)m->getVirtualAddress();
        bool match = bar && m->getLength() >= probeBytes, nonzero = false;
        for (uint32_t w = 0; match && w < probeBytes / 4; ++w) {
            const uint32_t pixel = con[w];
            match = pixel == bar[w];
            nonzero |= pixel != 0;
        }
        m->release();
        if (!match || !nonzero) { PFBLOG("cannot confirm console at BAR0"); return false; }
        base = aperture;
    } else {
        // Early platform console encodes flags in the low address bits.
        base &= ~(uint64_t)PAGE_MASK;
    }
    if (base < aperture || base - aperture > length - frameBytes) {
        PFBLOG("console outside BAR0; leaving firmware framebuffer");
        return false;
    }
    fBase = (IOPhysicalAddress)base;
    PFBLOG("console: %ux%u row %u depth %lu at physical 0x%llx", fWidth, fHeight, fRowBytes, v.v_depth, (unsigned long long)fBase);
    if (IODeviceMemory *sm = IODeviceMemory::withRange(fBase, (IOPhysicalLength)fRowBytes * fHeight)) {
        fSurfMap = sm->map(gWbScanout ? kIOMapDefaultCache : kIOMapWriteCombineCache); sm->release();
    }
    if (!fSurfMap || !fSurfMap->getVirtualAddress() || fSurfMap->getLength() < frameBytes) { OSSafeReleaseNULL(fSurfMap); PFBLOG("the console surface at 0x%llx would not map write-combined", (unsigned long long)fBase); return false; }
    // IOFramebuffer::start makes the framebuffer's controller only from a dependent ID that is already set
    // (IOFBController::copyController(kDepIDCreate)); without one the controller stays NULL and the first power-change
    // callout dereferences it (IOFramebuffer::powerStateWillChangeTo, panic 2026-10-20)
    if (!setProperty("IOFBDependentID", 0x50485846ull << 32 | 1, 64) ||
        !setProperty("IOFBDependentIndex", 0ull, 32)) {
        OSSafeReleaseNULL(fSurfMap);
        return false;
    }
    // the backlight's handler comes first: IOGraphics checks for a "backlight" service once, when the framebuffer opens
    fMmio = fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5);
    if (fMmio && fMmio->getLength() < (kBlLock + kBlSeqs[1] + 1) * 4) OSSafeReleaseNULL(fMmio);
    uint32_t bl = 0;
    if (PE_parse_boot_argn("-phxbloff", arg, sizeof arg)) PFBLOG("backlight: -phxbloff, no brightness control");
    else if (!(gPhxX & 8) && (blInit(), !backlightRead(&bl))) PFBLOG("backlight: no panel control found (no MMIO view, PWM off, no OLED AUX), no brightness control");
    else if (!(fBacklight = phxBacklightCreate(this))) PFBLOG("backlight: the handler would not attach");
    else PFBLOG("backlight: %s at %u of %u", fBl.mode == phxbl::Panel::Oled ? "OLED AUX" : fBl.mode == phxbl::Panel::Pwm ? "PWM" : "DPCD", bl, kBlMax);
    // CoreDisplay takes the physical size from these display properties. Without them it assumes 72 dpi
    // (CGDisplayScreenSize came out 1016x635 mm for this 2880x1800 panel) and refuses to synthesize the HiDPI
    // ladder even though the mode carries kDisplayModeValidForHiResFlag. The panel's own 302x189 mm come from
    // the EDID detailed timing.
    {
        uint32_t hsize = 302, vsize = 189;
        PFBLOG("panel size for CoreDisplay: %u x %u mm (ppmm %.2f)", hsize, vsize, fWidth / (double)hsize);
        setProperty(kDisplayHorizontalImageSize, &hsize, sizeof hsize);
        setProperty(kDisplayVerticalImageSize, &vsize, sizeof vsize);
        // 2880x1800 as the EDID/override encode it: big-endian width, height.
        uint8_t dims[8] = {0, 0, 0x0B, 0x40, 0, 0, 0x07, 0x08};
        setProperty("DisplayPixelDimensions", dims, sizeof dims);
        if (fBacklight) {
            fBacklight->setProperty(kDisplayHorizontalImageSize, &hsize, sizeof hsize);
            fBacklight->setProperty(kDisplayVerticalImageSize, &vsize, sizeof vsize);
        }
    }
    fVa = IORangeAllocator::withRange(kVaSize - 1, PAGE_SIZE, 0, IORangeAllocator::kLocking);
    fVblTimer = thread_call_allocate(vblFire, this);
    fConnCall = thread_call_allocate(connFire, this);
    if (!fVa || !fVblTimer || !fConnCall || !IOFramebuffer::start(provider)) {
        __atomic_store_n(&fStopping, true, __ATOMIC_SEQ_CST);
        drainTimers();
        if (fBacklight) { fBacklight->detach(this); OSSafeReleaseNULL(fBacklight); }
        OSSafeReleaseNULL(fVa);
        OSSafeReleaseNULL(fBlMap);
        OSSafeReleaseNULL(fMmio);
        OSSafeReleaseNULL(fSurfMap);
        return false;
    }
    poolInit();
    setProperty("built-in", kOSBooleanTrue);
    setProperty("IOFBGammaWidth", 8ull, 32);
    setProperty("IOFBGammaCount", 256ull, 32);
    setProperty("DisplayGammaChannels", 3ull, 32);
    setProperty("DisplayGammaEntryCount", 256ull, 32);
    setProperty("DisplayGammaEntrySize", 1ull, 32);
    setProperty("PhxFBWidth", fWidth, 32); setProperty("PhxFBHeight", fHeight, 32);   // the AGDC's panel timing reads these
    measureRefresh();
    setProperty("PhxFBRefreshMilliHz", fRefreshMilliHz, 32);
    if (fHTotal) { setProperty("PhxFBHTotal", fHTotal, 32); setProperty("PhxFBVTotal", fVTotal, 32); }   // the AGDC's panel timing
    nanoseconds_to_absolutetime(fFrameNs, &gPhxFrameAbs);
    if (fVblTimer) { uint64_t d; clock_interval_to_deadline((uint32_t)(fFrameNs / 1000), kMicrosecondScale, &d); fVblNext = d; thread_call_enter_delayed(fVblTimer, d); }
    static IOPMPowerState states[2] = {
        { 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    registerPowerDriver(this, states, 2);
    phxHoldInit(this, kBootHoldSec);
    phxAgdcInstall();
    gHubpFb = this;
    if (!gAliasSysctl) { for (auto *o : kFbOids) sysctl_register_oid(o); gAliasSysctl = true; }
    PFBLOG("panel published: %ux%u row %u at 0x%llx (vbl timer %s)", fWidth, fHeight, fRowBytes,
           (unsigned long long)fBase, fVblTimer ? "running" : "MISSING");
    return true;
}

void PhxAMDFB::stop(IOService *provider)
{
    __atomic_store_n(&fStopping, true, __ATOMIC_SEQ_CST);
    drainTimers();
    phxAgdcRemove();
    OSSafeReleaseNULL(fBlMap);
    if (gAliasSysctl) { for (auto *o : kFbOids) sysctl_unregister_oid(o); gAliasSysctl = false; }
    if (gHubpFb == this) gHubpFb = nullptr;
    gPhxFrameAbs = 0;
    if (fBacklight) { fBacklight->terminate(); OSSafeReleaseNULL(fBacklight); }
    OSSafeReleaseNULL(fMmio);
    OSSafeReleaseNULL(fAliasMap);
    OSSafeReleaseNULL(fCurMap);   // SC-12: cursor slot is a BAR mapping, not an owned descriptor
    OSSafeReleaseNULL(fSurfMap);
    OSSafeReleaseNULL(fVa);
    poolFree();
    IOFramebuffer::stop(provider);
}

// ---------------------------------------------------------------------------
// The userspace side of the scan-out: the RADV plugin imports these two pages through VK_EXT_external_memory_host and
// copies a frame with the GPU. Only the two double-buffered carve-out pages are reachable from here; there is no request
// that names an address, so the client cannot map arbitrary physical memory.
class PhxScanoutClient : public IOUserClient {
    OSDeclareDefaultStructors(PhxScanoutClient)
public:
    static IOReturn sGetInfo(OSObject *target, void *reference, IOExternalMethodArguments *args);
    static IOReturn sChecksum(OSObject *target, void *reference, IOExternalMethodArguments *args);
    static IOReturn sFlip(OSObject *target, void *reference, IOExternalMethodArguments *args);
    static IOReturn sSurface(OSObject *target, void *reference, IOExternalMethodArguments *args);
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;
};
OSDefineMetaClassAndStructors(PhxScanoutClient, IOUserClient)

static const IOExternalMethodDispatch sPhxUcMethods[] = {
    { &PhxScanoutClient::sGetInfo, 0, 0, (uint32_t)(sizeof(PhxUcScanoutInfo) / sizeof(uint64_t)), 0 },
    { &PhxScanoutClient::sChecksum, 1, 0, 2, 0 },
    { &PhxScanoutClient::sFlip, 0, 0, 0, 0 },
    { &PhxScanoutClient::sSurface, 0, 0, 1, 0 },
};

IOReturn PhxScanoutClient::sGetInfo(OSObject *target, void *, IOExternalMethodArguments *args)
{
    PhxAMDFB *fb = OSDynamicCast(PhxAMDFB, static_cast<PhxScanoutClient *>(target)->getProvider());
    if (!fb) return kIOReturnNotAttached;
    PhxUcScanoutInfo info{};
    const bool active = fb->ucScanoutInfo(&info);
    if (!args->scalarOutput) return kIOReturnBadArgument;
    memcpy(args->scalarOutput, &info, sizeof info);
    return active ? kIOReturnSuccess : kIOReturnNotReady;
}

IOReturn PhxScanoutClient::sChecksum(OSObject *target, void *, IOExternalMethodArguments *args)
{
    PhxAMDFB *fb = OSDynamicCast(PhxAMDFB, static_cast<PhxScanoutClient *>(target)->getProvider());
    if (!fb) return kIOReturnNotAttached;
    if (args->scalarInputCount < 1 || args->scalarOutputCount < 2) return kIOReturnBadArgument;
    uint64_t h = 0, len = 0;
    if (!fb->ucBarChecksum((UInt32)args->scalarInput[0], &h, &len)) return kIOReturnNotReady;
    args->scalarOutput[0] = h;
    args->scalarOutput[1] = len;
    return kIOReturnSuccess;
}

IOReturn PhxScanoutClient::sFlip(OSObject *target, void *, IOExternalMethodArguments *)
{
    PhxAMDFB *fb = OSDynamicCast(PhxAMDFB, static_cast<PhxScanoutClient *>(target)->getProvider());
    if (!fb) return kIOReturnNotAttached;
    const int flipped = fb->ucFlip();
    return flipped ? kIOReturnSuccess : kIOReturnNotReady;
}

IOReturn PhxScanoutClient::sSurface(OSObject *, void *, IOExternalMethodArguments *args)
{
    if (!args->scalarOutput || args->scalarOutputCount < 1) return kIOReturnBadArgument;
    args->scalarOutput[0] = phxScanSurface();
    return kIOReturnSuccess;
}

IOReturn PhxScanoutClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
    if (!memory || type >= kPhxUcBufferCount) return kIOReturnUnsupported;
    PhxAMDFB *fb = OSDynamicCast(PhxAMDFB, getProvider());
    if (!fb) return kIOReturnNotAttached;
    IOMemoryDescriptor *md = fb->ucScanoutMemory(type);
    if (!md) return kIOReturnNotReady;
    *memory = md;
    if (options) *options = kIOMapDefaultCache | kIOMapAnywhere;
    PFBLOG("userclient: mapped carve-out buffer %u (%llu bytes)", (unsigned)type, (unsigned long long)md->getLength());
    return kIOReturnSuccess;
}

IOReturn PhxScanoutClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                          IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
    if (selector >= sizeof sPhxUcMethods / sizeof sPhxUcMethods[0]) return kIOReturnUnsupported;
    return IOUserClient::externalMethod(selector, args, (IOExternalMethodDispatch *)&sPhxUcMethods[selector], this, nullptr);
}

IOReturn PhxAMDFB::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **clientH)
{
    if (type != kPhxUcType) return IOFramebuffer::newUserClient(owningTask, securityID, type, clientH);
    if (!clientH) return kIOReturnBadArgument;
    // The sysctl says the carve-out must be on. It is switched off for sleep/DPMS, and a WindowServer restart opens a
    // fresh client without any power transition: without re-arming here the new client finds `active = 0`, the plugin
    // keeps failing GetInfo and cpdma never recovers until the sysctl is cycled by hand.
    if (gCarveOut && !fCarveOn) {
        PFBLOG("userclient: carve-out is off with debug.phxfb_carveout=1, re-arming");
        setCarveOut(true);
    }
    PhxScanoutClient *c = new PhxScanoutClient;
    if (!c) return kIOReturnNoMemory;
    if (!c->initWithTask(owningTask, securityID, type, nullptr) || !c->attach(this) || !c->start(this)) {
        c->release();
        return kIOReturnError;
    }
    PFBLOG("userclient: scan-out client opened");
    *clientH = c;
    return kIOReturnSuccess;
}
