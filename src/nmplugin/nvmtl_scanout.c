// nvmtl_scanout.c — copies the presented drawable into the scan-out carve-out with the GPU.
//
// The kext (PhxAMDFB) owns two double-buffered carve-out pages and hands them out through the user client: type 0 and
// type 1 map the two buffers, selector 0 returns their physical addresses and geometry, selector 2 flips the display
// pipe to the buffer just written. This side imports the pages as host memory and runs a GPU copy from the drawable's
// image into the inactive buffer. The idle fallback here is the Vulkan copy; nvmtl_cpdma.c is the RADV-free path.
#include <IOKit/IOKitLib.h>
#include <sys/sysctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dispatch/dispatch.h>

#define kPhxUcType 0x4E34384Eu   // "'N48N'": the one type WindowServer's sandbox lets through; scan-out memory runs multiplexed at +0x1000 (above BO handles 1..4095)
#define kPhxUcGetInfoSelector 0x100
#define kPhxUcFlipSelector 0x102
#define kPhxUcSurfaceSelector 0x103

typedef struct {
    uint64_t phys[2];
    uint64_t size;
    uint32_t pitch, height;
    uint32_t readIndex, writeIndex;
    uint32_t active, reserved;
} NvmtlPhxUcInfo;

static struct {
    _Atomic io_connect_t conn;   /* D5: the 500 ms heartbeat timer reads these from another queue */

    mach_vm_address_t map[2];
    nvk_buffer buf[2];
    NvmtlPhxUcInfo info;
    unsigned cur;
    _Atomic int state;      // 0 untried, 1 open, -1 failed (retried once a second: carve-out comes and goes with a sysctl)
    unsigned long long copies, fails, flips, skipped, dropped;
    unsigned long long copy_us_sum, copy_us_max;
    // why a frame did not reach the copy; kept apart so one glance at the snapshot tells the story
    unsigned long long calls, gated, noimg, size_skip, surf_skip, busy_drop, ok, fail, last_rc;
    _Atomic int hb_ok;      // last copy+flip completed: the idle heartbeat may keep the GPU backend alive
} g_sc;
static _Atomic int g_sc_busy;   // 1 while a copy is in flight, so frames do not pile up behind it
static dispatch_source_t g_hb;

static void nvmtl_hb_stop(void)
{
    if (g_hb) { dispatch_source_cancel(g_hb); g_hb = NULL; }
}

// The kext's 1 s heartbeat used to expire on a static screen because only a completed copy refreshed it. Keep it alive
// with a timer while the last copy+flip is still good; a failed copy sets hb_ok=0 and the timer stops confirming.
static void nvmtl_hb_start(void)
{
    if (g_hb) return;
    g_hb = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                  dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
    if (!g_hb) return;
    dispatch_source_set_timer(g_hb, dispatch_time(DISPATCH_TIME_NOW, 500ull * NSEC_PER_MSEC),
                              500ull * NSEC_PER_MSEC, 50ull * NSEC_PER_MSEC);
    dispatch_source_set_event_handler(g_hb, ^{
        /* D5: snapshot the connection and the confirmation once; a concurrent close clears both before it closes
           the port, so the timer never uses a connection that is being torn down. */
        io_connect_t c = atomic_load(&g_sc.conn);
        const int ok = atomic_load(&g_sc.hb_ok);
        if (atomic_load(&g_sc.state) == 1 && c && ok) {
            uint64_t rdy[1] = { 1 };
            IOConnectCallScalarMethod(c, 0x105, rdy, 1, NULL, NULL);
        }
    });
    dispatch_resume(g_hb);
}

static double nvmtl_scanout_now_us(void)
{
    return (double)clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1e3;
}

// The plugin reads the copied surface's pixel format and passes it with the flip; the kext programs HUBP's
// SURFACE_PIXEL_FORMAT from it. Zero keeps the format the accelerator published with the surface id.
kern_return_t nvmtl_scanout_flip(uint32_t pixelFormat)
{
    io_connect_t c = atomic_load(&g_sc.conn);
    if (atomic_load(&g_sc.state) != 1 || !c) return kIOReturnNotReady;
    uint64_t fmt[1] = { pixelFormat };
    return IOConnectCallScalarMethod(c, kPhxUcFlipSelector,
                                     pixelFormat ? fmt : NULL, pixelFormat ? 1 : 0, NULL, NULL);
}

// The kext flag is the single switch: debug.phxfb_gpucopy=1 is what turns the kext's CPU copy off, so the plugin has
// to read that same flag instead of keeping an environment variable of its own. It used to read only
// NVMTL_SCANOUT_GPU, which WindowServer does not have set, and enabling the kext flag then left nobody copying the
// frame at all - the panel froze. Read live (a sysctl is ~1 us): a toggle must not need a WindowServer restart.
static int nvmtl_scanout_want(void)
{
    static int forced = -1;
    if (forced < 0) {
        const char *e = getenv("NVMTL_SCANOUT_GPU");
        forced = (e && *e && *e != '0') ? 1 : 0;
        if (forced) nvlog("scanout: forced on by NVMTL_SCANOUT_GPU");
    }
    if (forced) return 1;
    int v = 0; size_t len = sizeof v;
    if (sysctlbyname("debug.phxfb_gpucopy", &v, &len, NULL, 0) != 0) return 0;
    return v ? 1 : 0;
}

// A snapshot that does not go through nvlog: the log keeps only the first few lines per format string, so a counter
// read from it is a guess. Written whole each time, so whatever is in the file is the current state.
// Throttled to four snapshots a second: the file is for a human reading it, while this function is reached from the
// frame path, where open+write+close per call is pure overhead off the frame budget.
static void nvmtl_scanout_stat(int want)
{
    static unsigned long long next_us;
    const unsigned long long now = (unsigned long long)nvmtl_scanout_now_us();
    if (now < next_us) return;
    next_us = now + 250000ull;
    char b[640];
    int n = snprintf(b, sizeof b,
        "want %d state %d active %u bufs %.3llx/%.3llx write %u %ux%u pitch %u\n"
        "calls %llu ok %llu fail %llu last_rc %llu\n"
        "gated %llu noimg %llu size %llu surf %llu busy %llu drop %llu skip %llu\n"
        "copies %llu flips %llu fails %llu copy_us max %llu total %llu\n",
        want, (int)atomic_load(&g_sc.state), g_sc.info.active,
        (unsigned long long)g_sc.info.phys[0], (unsigned long long)g_sc.info.phys[1],
        g_sc.info.writeIndex, g_sc.info.pitch / 4, g_sc.info.height, g_sc.info.pitch,
        g_sc.calls, g_sc.ok, g_sc.fail, g_sc.last_rc,
        g_sc.gated, g_sc.noimg, g_sc.size_skip, g_sc.surf_skip, g_sc.busy_drop, g_sc.dropped, g_sc.skipped,
        g_sc.copies, g_sc.flips, g_sc.fails, g_sc.copy_us_max, g_sc.copy_us_sum);
    if (n <= 0) return;
    int fd = open("/tmp/nvmtl.scanout", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    ssize_t w = write(fd, b, (size_t)n); (void)w;
    close(fd);
}

// Drop the client and everything mapped through it. A re-open starts from a clean connection: after a WindowServer
// restart the old connection is gone with the old process, and a connection that answered "not ready" while the
// carve-out was off cannot be used to map buffers later.
void nvmtl_scanout_close(void)
{
    if (atomic_exchange(&g_sc_busy, 1)) return;
    /* D5: unpublish the connection first; whoever already loaded it gets a failed call, not a half-closed port. */
    io_connect_t conn = atomic_exchange(&g_sc.conn, 0);
    atomic_store(&g_sc.hb_ok, 0);
    atomic_store(&g_sc.state, 0);
    nvmtl_hb_stop();
    for (int i = 0; i < 2; i++) {
        if (g_sc.buf[i].buf) nvmtl_vk_buffer_destroy(&g_sc.buf[i]);   // SC-09: destroy before dropping the mapping
        g_sc.buf[i].buf = 0;
        if (conn && g_sc.map[i])
            IOConnectUnmapMemory64(conn, 0x1000u + (uint32_t)i, mach_task_self(), g_sc.map[i]);
    }
    if (conn) IOServiceClose(conn);
    g_sc.map[0] = g_sc.map[1] = 0;
    memset(g_sc.buf, 0, sizeof g_sc.buf);
    memset(&g_sc.info, 0, sizeof g_sc.info);
    g_sc.state = 0;
    atomic_store(&g_sc_busy, 0);
}

static int nvmtl_scanout_open(void)
{
    // WindowServer cannot open PhxAMDFB itself (sandboxed: kIOReturnNotPermitted); the accelerator's user client is
    // reachable and proxies to the framebuffer's scan-out client
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NMXAccel"));
    if (!svc) svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxAMDFB"));
    if (!svc) { nvlog("scanout: neither NMXAccel nor PhxAMDFB found"); return -1; }
    io_connect_t nc = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), kPhxUcType, &nc);
    IOObjectRelease(svc);
    if (kr) { nvlog("scanout: IOServiceOpen 0x%x", kr); return -1; }
    atomic_store(&g_sc.conn, nc);

    uint64_t out[6] = { 0 };
    uint32_t cnt = 6;
    kr = IOConnectCallScalarMethod(g_sc.conn, kPhxUcGetInfoSelector, NULL, 0, out, &cnt);
    if (kr) { nvlog("scanout: GetInfo 0x%x", kr); nvmtl_scanout_close(); return -1; }
    memcpy(&g_sc.info, out, sizeof g_sc.info);
    if (!g_sc.info.active || !g_sc.info.pitch || !g_sc.info.height || g_sc.info.size < (uint64_t)g_sc.info.pitch * g_sc.info.height) {
        nvlog("scanout: carve-out is not active (debug.phxfb_carveout=1 first)"); nvmtl_scanout_close(); return -1;
    }
    // The Vulkan host import is only needed by the RADV copy backend. CP DMA imports the carve-out by physical address
    // through PhxBringup; requiring Vulkan here made the "RADV-free" path depend on RADV and allocate mappings it never
    // uses (and could fail the whole scan-out on a Vulkan error).
    const char *path = getenv("NVMTL_SCANOUT_PATH");
    const bool want_vk = path && !strcmp(path, "radv");
    size_t span = 0;
    if (want_vk) {
        const size_t al = nvmtl_vk_host_import_align();
        if (!al || (al & (al - 1)) || g_sc.info.size > SIZE_MAX - (al - 1)) { nvlog("scanout: invalid import span"); nvmtl_scanout_close(); return -1; }
        span = ((size_t)g_sc.info.size + al - 1) & ~(al - 1);
    }
    if (want_vk) {
        for (int i = 0; i < 2; i++) {
            mach_vm_size_t msz = 0;
            kr = IOConnectMapMemory64(g_sc.conn, 0x1000u + (uint32_t)i, mach_task_self(), &g_sc.map[i], &msz, kIOMapAnywhere);
            if (kr) { nvlog("scanout: map %d 0x%x", i, kr); nvmtl_scanout_close(); return -1; }
            if (!g_sc.map[i] || msz < span ||
                nvmtl_vk_buffer_import_host((void *)g_sc.map[i], span, &g_sc.buf[i])) {
                nvlog("scanout: import of buffer %d failed", i); nvmtl_scanout_close(); return -1;
            }
        }
    } else {
        // CP DMA imports both buffers by physical address through PhxBringup and never dereferences a CPU mapping.
        // IOConnectMapMemory64 of a 20 MiB carve-out buffer at 0x784100000 put WindowServer into an uninterruptible
        // wait (2026-12-08), so the CP DMA path must not map them at all.
        nvlog("scanout: CP DMA path, buffers by phys, no BAR maps");
    }
    g_sc.cur = g_sc.info.writeIndex & 1u;
    g_sc.hb_ok = 0;   // no confirmation until a copy+flip actually completes
    nvmtl_hb_start();
    nvlog("scanout: %ux%u pitch %u, buffers %.3llx/%.3llx, writing %u, flip on copy",
          g_sc.info.pitch / 4, g_sc.info.height, g_sc.info.pitch,
          (unsigned long long)g_sc.info.phys[0], (unsigned long long)g_sc.info.phys[1], g_sc.cur);
    return 0;
}

// Open the scan-out client, retrying at most once a second. WindowServer starts before debug.phxfb_carveout is
// switched on, and a WindowServer restart starts a fresh process: a single "not ready" answer must not be final for
// the life of the process, or cpdma keeps failing with GetInfo 0x100 after every restart.
int nvmtl_scanout_ensure(void)
{
    static unsigned long long next_try_us;
    if (g_sc.state == 1 && g_sc.conn) return 0;
    const unsigned long long now_us = (unsigned long long)nvmtl_scanout_now_us();
    if (now_us < next_try_us) return -1;
    next_try_us = now_us + 1000000ull;
    nvmtl_scanout_close();
    if (nvmtl_scanout_open()) { g_sc.state = -1; return -1; }
    g_sc.state = 1;
    nvlog("scanout: opened after retry (%llu calls, %llu refused so far)", g_sc.calls, g_sc.noimg);
    return 0;
}

int nvmtl_scanout_copy(nvk_queue *q, nvk_image *img, uint32_t surfID, uint32_t pixelFormat)
{
    static _Atomic int entered;
    if (atomic_fetch_add(&entered, 1) < 4)
        nvlog("scanout: enter q %p img %p %ux%u", q, img ? img->img : NULL, img ? img->w : 0, img ? img->h : 0);
    g_sc.calls++;
    const int want = nvmtl_scanout_want();
    if (!want) { g_sc.gated++; nvmtl_scanout_stat(want); return -1; }
    {
        // A failed open used to be final for the life of the process. WindowServer starts before the carve-out is
        // switched on, so the first frame failed with "not active" and every later frame was refused even after
        // debug.phxfb_carveout=1 - and with debug.phxfb_gpucopy=1 the kext had stopped copying too, so the panel
        // froze. Retry instead, at most once a second.
        if (g_sc.state != 1 && nvmtl_scanout_ensure()) {
            g_sc.noimg++; g_sc.last_rc = 2; nvmtl_scanout_stat(want); return -1;
        }
    }
    if (g_sc.state != 1 || !q || !img || !img->img) { g_sc.noimg++; g_sc.last_rc = 2; nvmtl_scanout_stat(want); return -1; }
    if (img->bw > 1 || img->bh > 1) { g_sc.size_skip++; g_sc.fails++; g_sc.last_rc = 3; nvmtl_scanout_stat(want); return -1; }
    if (img->w != (uint32_t)g_sc.info.pitch / 4 || img->h != g_sc.info.height) {   // only the full frame, not every landed texture
        g_sc.size_skip++; g_sc.fails++; g_sc.last_rc = 4; nvmtl_scanout_stat(want); return -1;
    }
    {
        // the display pipe tells us which IOSurface it is about to show: a 2880x1800 texture that merely lands in this
        // command buffer (wallpaper, backdrop, a full-screen window) is not the frame, and copying it showed garbage
        uint64_t want_id[2] = { 0, 0 };
        uint32_t cnt = 2;
        if (IOConnectCallScalarMethod(g_sc.conn, kPhxUcSurfaceSelector, NULL, 0, want_id, &cnt) == KERN_SUCCESS) {
            const uint32_t now = (uint32_t)want_id[0], prev = (uint32_t)want_id[1];
            if (!surfID || surfID != now) {
                g_sc.skipped++; g_sc.surf_skip++; g_sc.last_rc = 5;
                if (g_sc.surf_skip <= 4 || g_sc.surf_skip % 5000 == 0)
                    nvlog("scanout: skip surface 0x%x (pipe has 0x%x/0x%x), %llu skipped", surfID, now, prev, g_sc.surf_skip);
                nvmtl_scanout_stat(want);
                return -1;
            }
        }
    }
    nvk_buffer *hb;
    unsigned dstIdx = 0;
    {
        // ask the kext which buffer the display pipe is not scanning right now
        uint64_t info_out[6] = { 0 };
        uint32_t cnt = 6;
        if (IOConnectCallScalarMethod(g_sc.conn, kPhxUcGetInfoSelector, NULL, 0, info_out, &cnt)) {
            // the kext answered a live connection with an error: the carve-out went off under us (DPMS, restart of
            // the framebuffer). Drop the client so the next frame re-opens and re-arms it through newUserClient.
            g_sc.fails++; g_sc.last_rc = 6; nvmtl_scanout_close(); nvmtl_scanout_stat(want); return -1;
        }
        NvmtlPhxUcInfo now;
        memcpy(&now, info_out, sizeof now);
        if (!now.active || now.writeIndex > 1 || now.pitch != g_sc.info.pitch ||
            now.height != g_sc.info.height || now.size != g_sc.info.size ||
            now.phys[0] != g_sc.info.phys[0] || now.phys[1] != g_sc.info.phys[1]) { g_sc.fails++; g_sc.last_rc = 7; nvmtl_scanout_close(); nvmtl_scanout_stat(want); return -1; }
        hb = &g_sc.buf[now.writeIndex & 1u];
        dstIdx = now.writeIndex & 1u;
    }
    // One copy at a time, and never queue another while one is in flight: the copy waits for its own fence on a serial
    // queue, and stacking every frame behind it made WindowServer fall behind. A skipped frame simply keeps the
    // previous picture on the panel.
    if (atomic_exchange(&g_sc_busy, 1)) {
        g_sc.dropped++; g_sc.busy_drop++; g_sc.last_rc = 8;
        if (g_sc.busy_drop <= 4 || g_sc.busy_drop % 2000 == 0)
            nvlog("scanout: drop frame, copy still in flight (%llu dropped)", g_sc.busy_drop);
        nvmtl_scanout_stat(want);
        return -1;
    }
    if (g_sc.state != 1 || !g_sc.conn || !hb->buf) {
        atomic_store(&g_sc_busy, 0);
        return -1;
    }
    // SC-03: claim the destination before the Vulkan copy, exactly like the CP DMA path. Until the explicit release the
    // kext's CPU copy cannot write these pages; a failed claim is a skipped frame, not a race.
    uint64_t own[3] = { dstIdx, 1, surfID };
    if (IOConnectCallScalarMethod(g_sc.conn, 0x104, own, 3, NULL, NULL)) {
        atomic_store(&g_sc_busy, 0);
        g_sc.dropped++; g_sc.last_rc = 9; nvmtl_scanout_stat(want); return -1;
    }
    g_sc.hb_ok = 0;   // a copy is in flight; the idle timer confirms again only after a successful flip
    const double t0 = nvmtl_scanout_now_us();
    int rc = nvmtl_vk_image_host_xfer(q, img, hb, 0, g_sc.info.pitch, 0);
    const double dt = nvmtl_scanout_now_us() - t0;
    if (rc) {
        // -2 means device loss or uncertain completion. Never recycle the DMA
        // destination, source lease or mapped Vulkan buffer without a fence.
        if (rc != -2) {
            own[1] = 0;
            IOConnectCallScalarMethod(g_sc.conn, 0x104, own, 2, NULL, NULL);
            atomic_store(&g_sc_busy, 0);
        }
        uint64_t rdy[1] = { 0 };
        IOConnectCallScalarMethod(g_sc.conn, 0x105, rdy, 1, NULL, NULL);
        g_sc.fails++; g_sc.fail++; g_sc.last_rc = 100 + rc;
        if (g_sc.fails < 4) nvlog("scanout: copy failed (%d)", rc);
        nvmtl_scanout_stat(want);
        return rc;
    }
    // show it now, after the copy: the kext's display-pipe transaction skips both the copy and the flip in this mode,
    // so this is the only place the pipe advances and it can never show an unwritten buffer
    kern_return_t kr = nvmtl_scanout_flip(pixelFormat);
    own[1] = 0;
    IOConnectCallScalarMethod(g_sc.conn, 0x104, own, 2, NULL, NULL);
    atomic_store(&g_sc_busy, 0);
    {
        uint64_t rdy[1] = { kr ? 0 : 1 };   // SC-03: only a completed flip keeps the CPU path off
        IOConnectCallScalarMethod(g_sc.conn, 0x105, rdy, 1, NULL, NULL);
    }
    g_sc.copies++;   // the Vulkan copy ran; ok/flips stay separate from it
    if (kr) {
        g_sc.fails++; g_sc.last_rc = 11;
        if (g_sc.fails < 4) nvlog("scanout: flip 0x%x", kr);
        nvmtl_scanout_stat(want);
        return -1;
    }
    g_sc.flips++;
    g_sc.ok++;
    g_sc.last_rc = 0;
    g_sc.hb_ok = 1;   // a completed copy+flip may now be kept alive by the idle timer
    g_sc.copy_us_sum += (unsigned long long)dt;
    if (dt > g_sc.copy_us_max) g_sc.copy_us_max = (unsigned long long)dt;
    if (g_sc.copies <= 4 || g_sc.copies % 120 == 0)
        nvlog("scanout: copy %llu %.0f us (avg %.0f, max %llu), %llu flips, %llu fails",
              g_sc.copies, dt, (double)g_sc.copy_us_sum / g_sc.copies, g_sc.copy_us_max, g_sc.flips, g_sc.fails);
    nvmtl_scanout_stat(want);
    return 0;
}
