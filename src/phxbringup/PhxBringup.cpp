//
//  PhxBringup.cpp — Phoenix (Radeon 780M, 1002:1900) bring-up kext, step E1.
//
//  Publishes the service the RADV Darwin backend opens (class PhxBringup, user client type 'N48N')
//  and answers ABI v1 selectors 0..8 with the same rules as Mesa's in-process mock kext
//  (src/amd/common/darwin/ac_darwin_mock.c): buffers are kernel/user shared system memory,
//  GPU VA mappings are bookkeeping only, and Submit retires at once without touching the GPU.
//  E1 proves the IOKit transport end to end; E3/E4 put the GPU behind the same calls.
//
//  Boot-arg -phxbringupoff disables it. ReadRegs (MMIO read) is root-only; nothing else touches hardware.
//

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/proc.h>          // proc_selfpid() for allocation-failure attribution
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <stdarg.h>
#include <string.h>

#include "PhxNativeABI.h"
#include "PhxGpuQueue.h"
#include "PhxSequence.h"
#include "PhxPendingFences.h"
#include "PhxRange.h"
#include "PhxPageTable.h"
#include "PhxVramRegistry.h"
#include "../phxcommon/PhxHardwareOps.h"
#include "../phxcommon/PhxMmioWindow.h"

#define PHX_KEXT_BUILD 35u

// GPU-06: the one VRAM registry this server owns. PhxAccel reads it as phx-vram-reserved (uint64 {offset,length}
// pairs) and refuses a carve-out that intersects any entry, instead of guessing "the next 16 MiB". States follow the
// ownership model: 0 UNKNOWN, 1 FIRMWARE_RESERVED, 2 GPU_RESERVED, 3 FREE_VERIFIED, 4 SCANOUT_RESERVED,
// 5 CURSOR_RESERVED.
// debug.phxbos_flush: how a client's BOs are made coherent around each submission and each completed wait.
// 2 = clflush every line (the bring-up way), 1 = clflushopt (the same lines, pipelined), 0 = none (the GPU maps system
// memory snooped, kPteSysFlags). With clflush, WindowServer spent ~73% of its CPU here and composited ~13 fps; with
// none, 41 fps and no artifacts (2026-10-20), hence the default.
static int gBosFlush = 0;
static volatile SInt64 gBosFlushBytes;
SYSCTL_INT(_debug, OID_AUTO, phxbos_flush, CTLFLAG_RW | CTLFLAG_LOCKED, &gBosFlush, 0,
           "BO cache maintenance per submit/wait: 0 none, 1 clflushopt, 2 clflush");
SYSCTL_QUAD(_debug, OID_AUTO, phxbos_flush_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gBosFlushBytes,
            "bytes of BOs flushed from the CPU caches");
// debug.phx_hang_ms: a queue holding work whose fence has not moved for this long gets the waves of its oldest
// submission's VMID killed (Linux's gfx_v11_0_ring_soft_recovery), and every wave if it still stands half as long
// again; 0 turns it off. One hung app (Geekbench's OpenCL Feature Matching, 2026-10-26) otherwise froze WindowServer
// until its watchdog took the session down; a spinning wave killed this way by hand freed the queue in place.
static int gHangMs = 3000;
static volatile SInt32 gHangKills;
// How many PFP_SYNC_ME packets were inserted after a GPUVM TLB flush (A/B with the Linux gfx_v11_0_ring_emit_vm_flush order).
static volatile SInt64 gPfpSyncCount;
SYSCTL_INT(_debug, OID_AUTO, phx_hang_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gHangMs, 0,
           "ms without progress before a hung submission's waves are killed (0 off)");
SYSCTL_QUAD(_debug, OID_AUTO, phx_pfp_sync, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gPfpSyncCount,
            "PFP_SYNC_ME packets emitted after a GPUVM TLB flush");
SYSCTL_INT(_debug, OID_AUTO, phx_hang_kills, CTLFLAG_RD | CTLFLAG_LOCKED, (int *)&gHangKills, 0,
           "hung submissions whose waves were killed");
// Persistable progress for the boot-time PhxAccel matching request. Values are documented beside claimAccel().
static volatile SInt32 gClaimStage;
SYSCTL_INT(_debug, OID_AUTO, phxclaim_stage, CTLFLAG_RD | CTLFLAG_LOCKED, (int *)&gClaimStage, 0,
           "PhxBringup claimAccel progress stage");
// GC 11.0.1 registers (segment 0 base 0x1260, segment 1 base 0xa000)
static constexpr uint32_t kRegSqCmd = 0x1260 + 0x111b, kRegRlcSafeMode = 0xa000 + 0x0980;
static volatile UInt32 gSysctlUp;

// psp_gfx_rb_frame (64 B) — the ring entry the PSP reads. Only 5 fields are set; the rest stay zero
// (Linux amdgpu_psp.c:3485: a non-zero cmd_buf_size makes the PSP silently drop the frame).
struct PhxGfxRbFrame {
    uint32_t cmd_buf_addr_lo, cmd_buf_addr_hi, cmd_buf_size;
    uint32_t fence_addr_lo, fence_addr_hi, fence_value;
    uint32_t sid_lo, sid_hi;
    uint8_t vmid, frame_type, reserved1[2];
    uint32_t reserved2[7];
} __attribute__((packed));
static_assert(sizeof(PhxGfxRbFrame) == 64, "PhxGfxRbFrame must be 64 B");

// Canned "phoenix" table (Mesa amdgpu_devices.c): GB_ADDR_CONFIG and GC 11.0.1.
static constexpr uint32_t kGbAddrConfig = 0x00000242;
static constexpr uint32_t kGcVersion = (11u << 16) | (0u << 8) | 1u;

// Pools reported to RADV. E1 backs every BO with system memory, so these are budgets, not hardware:
// BAR0 is 256 MiB on this machine, the UMA carve-out 6 GiB.
static constexpr uint64_t kVisTotal = 256ull << 20;
static constexpr uint64_t kHiTotal = 1536ull << 20;
// GTT is the heap RADV keeps its buffers, textures and descriptor pools in. 512 MiB ran out under Apple Music:
// doBoCreate returned kIOReturnNoMemory, RADV surfaced VK_ERROR_OUT_OF_DEVICE_MEMORY (-2) from
// vkCreateDescriptorPool, draws were skipped and CoreAnimation aborted WindowServer (2026-12-10 21:49:44). The
// machine has 32 GiB of RAM and the BOs are ordinary system memory, so the cap was the limit, not the hardware.
static constexpr uint64_t kGttCap = 2048ull << 20;
static constexpr uint64_t kGttMaxBo = 256ull << 20;
static constexpr uint64_t kHostCap = 4096ull << 20, kHostMaxBo = 1024ull << 20;   // host imports, per client
static constexpr uint64_t kVaMask = (1ull << 48) - 1;
static constexpr int kMaxMaps = 4096;
// GTT accounting for the userspace driver. Without these numbers a descriptor-pool OOM (-2), a leaked BO and a cap
// that never reached the booted kext look identical from outside (2026-12-10: 2 GiB build still reported -2).
static SInt64 gGttUsedTotal, gGttRefused, gUnmapFreedCtx, gUnmapHeld;
static SInt64 gLiveBos, gDeferredBytes;
static SInt64 gGttCapValue = (SInt64)kGttCap;
// Every pool and every refusal point is counted on its own. From outside, a visible-VRAM refusal, a high-VRAM
// refusal, a GTT cap hit and a failed page-table mapping all surface as the same VK_ERROR_OUT_OF_DEVICE_MEMORY: on
// 2026-12-10 WebKit.GPU died inside RADV while gtt_refused stayed 0, so the OOM could not be attributed at all.
static SInt64 gVisUsedTotal, gHiUsedTotal, gHostUsedTotal;
static SInt64 gVisRefused, gHiRefused, gHostRefused, gGttMaxBoRefused, gBoSlotsFull;
static SInt64 gMapSlotsFull, gDeferredFull;
static SInt64 gPtReused, gPtFull, gPtBusy, gPtAllocated, gPtReturned;
static SInt64 gMdAllocFailed, gMdPrepareFailed, gVmMapFailed, gVmFlushFailed;
static SInt64 gMapSlotsUsed, gDeferredSlotsUsed;
static SInt64 gFwVerified, gFwMismatch;   // firmwareLoad round-trips vs the staged range in fw_buf
static SInt64 gVisCapValue = (SInt64)kVisTotal, gHiCapValue = (SInt64)kHiTotal;
static SInt64 gHostCapValue = (SInt64)kHostCap, gGttMaxBoValue = (SInt64)kGttMaxBo;
static SInt64 gBoSlotsCapValue = (SInt64)PHXN_MAX_BOS, gMapSlotsCapValue = (SInt64)kMaxMaps;
static SInt64 gDeferredSlotsCapValue = 512;   // IOAccelPhxNativeClient::kMaxDeferredBos
// High-water marks: the caps above never move, these show how close a run actually came. gVisHwm is the peak of the
// per-client charged visible bytes; the allocator itself is one IOBufferMemoryDescriptor per BO (no arena), so
// "fragmentation" is only observable as refusals and as the size mix below.
static SInt64 gBoHwm, gMapHwm, gDeferredHwm, gVisHwm;
static SInt64 gVisAllocCount, gVisAllocMax;
static uint64_t gLastHangTs;
static uint32_t gClientSeq;
static uint32_t gGenSeq;
// A bounded event ring. Every record is written with plain stores, so the cost per event is a few instructions and the
// reader may see a torn tail — acceptable for a diagnostic that must not shift the timings it measures.
enum { TR_BO_CREATE = 1, TR_BO_MAP, TR_BO_UNMAP, TR_FREE_REQUEST, TR_DEFERRED, TR_DESTROY, TR_HANG, TR_CMAP, TR_SUBMIT };
struct PhxTraceRec {
    uint64_t ts, size;
    uint64_t seq;
    uint64_t va;              // GPU virtual address for MAP/UNMAP/FREE_REQUEST, 0 otherwise
    uint32_t op, client, handle, gen, domain;
    int32_t result;
};
static constexpr uint32_t kTraceN = 4096;
static PhxTraceRec gTrace[kTraceN];
static uint64_t gTraceSeq;
static void phxTrace(uint32_t op, uint32_t client, uint32_t handle, uint32_t gen,
                     uint64_t size, uint32_t domain, int32_t result, uint64_t va = 0) {
    const uint64_t s = __atomic_fetch_add(&gTraceSeq, 1, __ATOMIC_RELAXED);
    PhxTraceRec &r = gTrace[s % kTraceN];
    r.ts = mach_absolute_time();
    r.seq = s;
    r.op = op;
    r.client = client;
    r.handle = handle;
    r.gen = gen;
    r.size = size;
    r.domain = domain;
    r.result = result;
    r.va = va;
}
struct PhxDeferredRec {
    uint64_t ts, size, seq;
    uint32_t idx, domain, bits, host, vmid, cid;
};
static constexpr uint32_t kDefTraceN = 512;
static PhxDeferredRec gDefTrace[kDefTraceN];
static uint64_t gDefSeq;
// Snapshot of the queue that tripped the hang check, taken before killWaves: dmesg does not survive the reboot that
// follows a watchdog, so the gfx/compute split and the ring pointers have to live in a sysctl.
static char gQueueSnap[512];
static int gQueueSnapLen;
// The first dwords of the newest command IBs, keyed by sequence. When the gfx queue wedges, the PM4 packets at the head
// of the stuck submission are what names the operation (WAIT_REG_MEM, DMA_DATA, RELEASE_MEM, an EOP event, ...).
static constexpr int kIbSnapSlots = 8, kIbSnapDwords = 256;
static uint32_t gIbSnap[kIbSnapSlots][kIbSnapDwords];
static uint64_t gIbSeq[kIbSnapSlots], gIbVa[kIbSnapSlots];
static uint32_t gIbDw[kIbSnapSlots];
static uint64_t gHangSeq;
// Attribute-ring VA from the newest ge_rings preamble (SET_UCONFIG_REG 0x444, value attr_ring_va >> 16). The PTE for
// this VA is what the SQC data fault should be checked against.
static uint64_t gLastAttrRingVa;
// Nested INDIRECT_BUFFER VAs of the newest IB: the CP resolves those through the active VMID, and the dump checks
// every page table for them to see which VMID can actually read the IB the queue is standing on.
static constexpr int kNestedIbMax = 4;
static uint64_t gNestedIbVa[kNestedIbMax];
static uint32_t gNestedIbDw[kNestedIbMax];
static int gNestedIbN;
static uint8_t gIbNestedCount[kIbSnapSlots];
static uint64_t gIbNestedVa[kIbSnapSlots][kNestedIbMax];
static uint32_t gIbNestedDw[kIbSnapSlots][kNestedIbMax];
// Register offsets: GC block offsets from Linux gc_11_0_0_offset.h plus the GC segment base 0x1260 the bring-up already
// uses (GB_ADDR_CONFIG 0x13de reads as 0x263e in bringup3.sh). Not guessed: names and BASE_IDX were checked against the
// generated header. CP_GFX_HQD_RPTR is the driver-written position (0 while the queue runs); the CP's own pointers are
// CSMD_RPTR and CP_RB_RPTR — the hang check must read those, not RPTR.
static constexpr uint32_t kRegGrbmStatus = 0x1260 + 0x0da4;
static constexpr uint32_t kRegGrbmStatus2 = 0x1260 + 0x0da2;
static constexpr uint32_t kRegGrbmStatusSe0 = 0x1260 + 0x0da5;
static constexpr uint32_t kRegCpStat = 0x1260 + 0x0f40;
static constexpr uint32_t kRegCpBusyStat = 0x1260 + 0x0f3f;
static constexpr uint32_t kRegCpStalled1 = 0x1260 + 0x0f3d;
static constexpr uint32_t kRegCpStalled2 = 0x1260 + 0x0f3e;
static constexpr uint32_t kRegCpStalled3 = 0x1260 + 0x0f3c;
static constexpr uint32_t kRegCpPfpHeader = 0x1260 + 0x0f42;
static constexpr uint32_t kRegCpMeHeader = 0x1260 + 0x0f41;
static constexpr uint32_t kRegCpRbRptr = 0x1260 + 0x0f60;
static constexpr uint32_t kRegGfxHqdActive = 0x1260 + 0x1e80;
static constexpr uint32_t kRegGfxHqdVmid = 0x1260 + 0x1e81;
static constexpr uint32_t kRegGfxHqdRptr = 0x1260 + 0x1e88;
static constexpr uint32_t kRegGfxHqdCsmdRptr = 0x1260 + 0x1e90;
static constexpr uint32_t kRegGfxHqdWptr = 0x1260 + 0x1e91;
static constexpr uint32_t kRegGfxHqdWptrHi = 0x1260 + 0x1e92;
static constexpr uint32_t kRegGfxHqdCntl = 0x1260 + 0x1e8f;
static constexpr uint32_t kRegGfxHqdStatus0 = 0x1260 + 0x1e98;
static constexpr uint32_t kRegGcvmFaultStatus = 0x1260 + 0x15c8;
static constexpr uint32_t kRegGcvmFaultAddrLo = 0x1260 + 0x15c9;
static constexpr uint32_t kRegGcvmFaultAddrHi = 0x1260 + 0x15ca;
static constexpr uint32_t kRegCpgUtcl1Status = 0x1260 + 0x1f54;
static constexpr uint32_t kRegCpcUtcl1Status = 0x1260 + 0x1f55;
static constexpr uint32_t kRegCpfUtcl1Status = 0x1260 + 0x1f56;
// CP_IB1_* live in GC segment 1 (BASE_IDX 1). Both candidate addresses are read: the segment base is not documented
// in the local headers, and guessing one would hide which one is real.
static constexpr uint32_t kRegCpIb1BaseLo0 = 0x1260 + 0x20cc;
static constexpr uint32_t kRegCpIb1BaseLo1 = 0x1260 + 0x10000 + 0x20cc;
// Taken inside hangCheck with gpuLock held, before and after killWaves; a third sample follows on the next tick while
// the queue is still stuck. Four 320-byte lines fit.
static char gHangRegs[65536];
static int gHangRegsLen;
// The ring keeps only the newest 240 records, and a hang is noticed a tick later: by then the BO_MAP/BO_UNMAP events
// that led to it have been overwritten. Copy the window once, at the first HANG, so the trace shows what preceded it.
// The last 16 submissions with the client, VMID and binding they carried: the hang is noticed a tick after the
// transition, and the submission that started it may be several entries back.
static constexpr int kSubmitHistN = 16;
struct PhxSubmitRec {
    uint64_t seq, va, fence;
    uint32_t cid, vmid, binding, gfx;
};
static PhxSubmitRec gSubmitHist[kSubmitHistN];
static uint32_t gSubmitHistIdx;
static PhxTraceRec gTraceSnap[240];
static int gTraceSnapN;
static void snapshotTraceAtHang(void) {
    const uint64_t end = __atomic_load_n(&gTraceSeq, __ATOMIC_RELAXED);
    uint64_t start = end > kTraceN ? end - kTraceN : 0;
    if (end - start > 240) start = end - 240;
    int n = 0;
    for (uint64_t s = start; s < end && n < 240; s++) {
        const PhxTraceRec &r = gTrace[s % kTraceN];
        if (r.seq != s) continue;
        gTraceSnap[n++] = r;
    }
    gTraceSnapN = n;
}
static uint64_t gIbTreeSeq[kIbSnapSlots];
static char gIbTree[kIbSnapSlots][8192];
// The submission that hangs is several sequences old by the time the check fires, and new SUBMITs overwrite its slot.
// Copy its tree at the first HANG; the sysctl prefers this copy.
static char gHangIbTree[8192];
static uint64_t gHangIbTreeSeq;
static void snapshotIbTreeAtHang(void) {
    gHangIbTreeSeq = 0;
    for (int i = 0; i < kIbSnapSlots; i++) {
        if (gIbTreeSeq[i] != gHangSeq) continue;
        strlcpy(gHangIbTree, gIbTree[i], sizeof gHangIbTree);
        gHangIbTreeSeq = gHangSeq;
        return;
    }
}
static int sysctl_phxb_ib SYSCTL_HANDLER_ARGS {
    const size_t cap = 16384;
    char *buf = (char *)IOMalloc(cap);
    if (!buf) return ENOMEM;
    size_t off = 0;
    int slot = -1;
    for (int i = 0; i < kIbSnapSlots; i++)
        if (gIbSeq[i] == gHangSeq || (slot < 0 && gIbSeq[i])) {
            if (gIbSeq[i] == gHangSeq) { slot = i; break; }
        }
    if (slot < 0)
        for (int i = 0; i < kIbSnapSlots; i++)
            if (gIbSeq[i] > (slot < 0 ? 0 : gIbSeq[slot])) slot = i;
    if (slot >= 0) {
        const uint32_t n = gIbDw[slot] < kIbSnapDwords ? gIbDw[slot] : kIbSnapDwords;
        int k = snprintf(buf, cap, "seq=%llu va=0x%llx dwords=%u shown=%u\n",
                         (unsigned long long)gIbSeq[slot], (unsigned long long)gIbVa[slot], gIbDw[slot], n);
        if (k > 0) off = (size_t)k;
        for (uint32_t i = 0; i < n && off + 16 < cap; i += 4) {
            k = snprintf(buf + off, cap - off, "%04x: %08x %08x %08x %08x\n", i,
                         gIbSnap[slot][i], i + 1 < n ? gIbSnap[slot][i + 1] : 0,
                         i + 2 < n ? gIbSnap[slot][i + 2] : 0, i + 3 < n ? gIbSnap[slot][i + 3] : 0);
            if (k <= 0) break;
            off += (size_t)k;
        }
    }
    const int err = SYSCTL_OUT(req, buf, off);
    IOFree(buf, cap);
    return err;
}
static int sysctl_phxb_hist SYSCTL_HANDLER_ARGS {
    const size_t cap = 8192;
    char *buf = (char *)IOMalloc(cap);
    if (!buf) return ENOMEM;
    size_t off = 0;
    for (int i = 0; i < kSubmitHistN && off + 160 < cap; i++) {
        const PhxSubmitRec &r = gSubmitHist[(gSubmitHistIdx + (uint32_t)i) % kSubmitHistN];
        if (!r.seq) continue;
        int n = snprintf(buf + off, cap - off, "seq=%llu q=%s va=0x%llx fence=0x%llx cid=%u vmid=%u binding=%u\n",
                         (unsigned long long)r.seq, r.gfx ? "gfx" : "compute",
                         (unsigned long long)r.va, (unsigned long long)r.fence,
                         r.cid, r.vmid, r.binding);
        if (n <= 0) break;
        off += (size_t)n;
    }
    const int err = SYSCTL_OUT(req, buf, off);
    IOFree(buf, cap);
    return err;
}
static int sysctl_phxb_regs SYSCTL_HANDLER_ARGS {
    return SYSCTL_OUT(req, gHangRegs, (size_t)gHangRegsLen);
}
// The PM4 walk of the newest (or stuck) IB: every nested INDIRECT_BUFFER with its VA and size, whether the map table
// covered it at submit time, and the RELEASE_MEM/ACQUIRE_MEM operands around it.
static int sysctl_phxb_ibtree SYSCTL_HANDLER_ARGS {
    int slot = -1;
    for (int i = 0; i < kIbSnapSlots; i++) {
        if (gIbTreeSeq[i] == gHangSeq) { slot = i; break; }
        if (slot < 0 || gIbTreeSeq[i] > gIbTreeSeq[slot]) slot = i;
    }
    if (gHangIbTreeSeq) return SYSCTL_OUT(req, gHangIbTree, strlen(gHangIbTree));
    if (slot < 0) return SYSCTL_OUT(req, "", 0);
    return SYSCTL_OUT(req, gIbTree[slot], strlen(gIbTree[slot]));
}
static void phxDefTrace(uint32_t idx, uint64_t size, uint64_t seq, uint32_t domain, uint32_t bits,
                        uint32_t host, uint32_t vmid, uint32_t cid) {
    const uint64_t s = __atomic_fetch_add(&gDefSeq, 1, __ATOMIC_RELAXED);
    PhxDeferredRec &r = gDefTrace[s % kDefTraceN];
    r.ts = mach_absolute_time();
    r.idx = idx;
    r.size = size;
    r.seq = seq;
    r.domain = domain;
    r.bits = bits;
    r.host = host;
    r.vmid = vmid;
    r.cid = cid;
}
static int sysctl_phxb_trace SYSCTL_HANDLER_ARGS {
    const size_t cap = 16384;
    char *buf = (char *)IOMalloc(cap);
    if (!buf) return ENOMEM;
    size_t off = 0;
    // Once a HANG was seen, the interesting window is the one copied at the hang: the live ring has already pushed
    // the preceding BO_MAP/BO_UNMAP events out.
    if (gTraceSnapN > 0) {
        for (int i = 0; i < gTraceSnapN && off + 160 < cap; i++) {
            const PhxTraceRec &r = gTraceSnap[i];
            int n = snprintf(buf + off, cap - off, "%llu %u %u %u %u %llu %u %d 0x%llx\n",
                             (unsigned long long)r.ts, r.op, r.client, r.handle, r.gen,
                             (unsigned long long)r.size, r.domain, r.result, (unsigned long long)r.va);
            if (n <= 0) break;
            off += (size_t)n;
        }
        const int snapErr = SYSCTL_OUT(req, buf, off);
        IOFree(buf, cap);
        return snapErr;
    }
    const uint64_t end = __atomic_load_n(&gTraceSeq, __ATOMIC_RELAXED);
    uint64_t start = end > kTraceN ? end - kTraceN : 0;
    // 16 KiB holds roughly 240 lines. Emit the NEWEST window, not the oldest: HANG, CMAP and the last DEFERRED
    // events live at the tail, and the previous "start..end" order hid exactly those (2026-12-11: hang_kills 2 with
    // no HANG line in the output).
    if (end - start > 240) start = end - 240;
    for (uint64_t s = start; s < end && off + 160 < cap; s++) {
        const PhxTraceRec &r = gTrace[s % kTraceN];
        if (r.seq != s) continue;
        int n = snprintf(buf + off, cap - off, "%llu %u %u %u %u %llu %u %d 0x%llx\n",
                         (unsigned long long)r.ts, r.op, r.client, r.handle, r.gen,
                         (unsigned long long)r.size, r.domain, r.result, (unsigned long long)r.va);
        if (n <= 0) break;
        off += (size_t)n;
    }
    const int err = SYSCTL_OUT(req, buf, off);
    IOFree(buf, cap);
    return err;
}
static int sysctl_phxb_deferred SYSCTL_HANDLER_ARGS;
SYSCTL_QUAD(_debug, OID_AUTO, phxb_bo_hwm, CTLFLAG_RD | CTLFLAG_LOCKED, &gBoHwm, "peak live BOs across all clients");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_map_hwm, CTLFLAG_RD | CTLFLAG_LOCKED, &gMapHwm, "peak GPUVM mappings across all clients");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_deferred_hwm, CTLFLAG_RD | CTLFLAG_LOCKED, &gDeferredHwm, "peak deferred-free slots");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_vis_hwm, CTLFLAG_RD | CTLFLAG_LOCKED, &gVisHwm, "peak visible VRAM charged to one client");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_vis_alloc_count, CTLFLAG_RD | CTLFLAG_LOCKED, &gVisAllocCount, "visible-pool BOs created since boot");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_vis_alloc_max, CTLFLAG_RD | CTLFLAG_LOCKED, &gVisAllocMax, "largest single visible-pool BO seen");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_last_hang_ts, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gLastHangTs, "mach_absolute_time of the last killWaves");
SYSCTL_PROC(_debug, OID_AUTO, phxb_trace, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
            sysctl_phxb_trace, "S", "ts op client handle gen size domain result (ring, oldest first)");
SYSCTL_PROC(_debug, OID_AUTO, phxb_deferred, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
            sysctl_phxb_deferred, "S", "deferred-free entries: index domain bits host size seq age_ms reason vmid cid bad");
static int sysctl_phxb_queues SYSCTL_HANDLER_ARGS {
    if (gQueueSnapLen <= 0) return SYSCTL_OUT(req, "", 0);
    return SYSCTL_OUT(req, gQueueSnap, (size_t)gQueueSnapLen);
}
SYSCTL_PROC(_debug, OID_AUTO, phxb_queues, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
            sysctl_phxb_queues, "S", "queue that tripped the hang check: gfx/compute, done, wptr, head, tail, oldest, fseq, fend");
SYSCTL_PROC(_debug, OID_AUTO, phxb_regs, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
            sysctl_phxb_regs, "S",
            "GRBM/CP/HQD/GCVM registers sampled before, after and one tick after killWaves");
SYSCTL_PROC(_debug, OID_AUTO, phxb_hist, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
            sysctl_phxb_hist, "S", "last 16 submissions: seq, queue, IB va, fence, cid, vmid, binding");
SYSCTL_PROC(_debug, OID_AUTO, phxb_ibtree, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
            sysctl_phxb_ibtree, "S",
            "PM4 walk of the stuck IB: nested INDIRECT_BUFFER VAs, covered flag, RELEASE_MEM/ACQUIRE_MEM operands");
SYSCTL_PROC(_debug, OID_AUTO, phxb_ib, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
            sysctl_phxb_ib, "S", "head dwords of the stuck (or newest) command IB, hex, 4 per line");
static int sysctl_phxb_deferred SYSCTL_HANDLER_ARGS {
    const size_t cap = 16384;
    char *buf = (char *)IOMalloc(cap);
    if (!buf) return ENOMEM;
    size_t off = 0;
    const uint64_t now = mach_absolute_time();
    const uint64_t end = __atomic_load_n(&gDefSeq, __ATOMIC_RELAXED);
    uint64_t start = end > kDefTraceN ? end - kDefTraceN : 0;
    if (end - start > 240) start = end - 240;   // newest window fits 16 KiB; the recent parks are the interesting ones
    for (uint64_t s = start; s < end && off + 160 < cap; s++) {
        const PhxDeferredRec &r = gDefTrace[s % kDefTraceN];
        uint64_t age_ns = 0;
        if (now > r.ts) absolutetime_to_nanoseconds(now - r.ts, &age_ns);
        // vmid must be one of the eight GPUVM contexts this kext hands out (8..15): a value outside is a lifetime or
        // accounting defect, not a cosmetic one.
        int n = snprintf(buf + off, cap - off, "%u %u 0x%x %u %llu %llu %llu %s %u %u bad=%d\n",
                         r.idx, r.domain, r.bits, r.host, (unsigned long long)r.size,
                         (unsigned long long)r.seq, (unsigned long long)(age_ns / 1000000ull),
                         r.size ? "fence" : "map-only", r.vmid, r.cid,
                         (r.vmid < 8 || r.vmid > 15) ? 1 : 0);
        if (n <= 0) break;
        off += (size_t)n;
    }
    const int err = SYSCTL_OUT(req, buf, off);
    IOFree(buf, cap);
    return err;
}
SYSCTL_QUAD(_debug, OID_AUTO, phxb_gtt_used, CTLFLAG_RD | CTLFLAG_LOCKED, &gGttUsedTotal,
            "bytes of GTT currently held by all clients");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_gtt_cap, CTLFLAG_RD | CTLFLAG_LOCKED, &gGttCapValue,
            "the GTT cap this build uses (kGttCap)");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_gtt_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &gGttRefused,
            "GTT allocations refused because the cap was reached");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_gtt_max_bo, CTLFLAG_RD | CTLFLAG_LOCKED, &gGttMaxBoValue,
            "largest single GTT BO this build accepts (kGttMaxBo)");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_gtt_maxbo_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &gGttMaxBoRefused,
            "GTT allocations refused because one BO exceeded kGttMaxBo");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_vis_used, CTLFLAG_RD | CTLFLAG_LOCKED, &gVisUsedTotal,
            "bytes of visible VRAM currently held by all clients");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_vis_cap, CTLFLAG_RD | CTLFLAG_LOCKED, &gVisCapValue,
            "the visible VRAM budget this build uses (kVisTotal)");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_vis_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &gVisRefused,
            "BOs refused with the visible pool as the blocker (full, or flags forbade the high pool)");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_hi_used, CTLFLAG_RD | CTLFLAG_LOCKED, &gHiUsedTotal,
            "bytes of the high VRAM pool currently held by all clients");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_hi_cap, CTLFLAG_RD | CTLFLAG_LOCKED, &gHiCapValue,
            "the high VRAM budget this build uses (kHiTotal)");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_hi_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &gHiRefused,
            "BOs refused because the high VRAM pool was full");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_host_used, CTLFLAG_RD | CTLFLAG_LOCKED, &gHostUsedTotal,
            "bytes imported from callers' pages and held by all clients");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_host_cap, CTLFLAG_RD | CTLFLAG_LOCKED, &gHostCapValue,
            "the host-import budget this build uses (kHostCap)");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_host_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &gHostRefused,
            "host imports refused because the budget was reached or one import exceeded kHostMaxBo");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_bo_slots_cap, CTLFLAG_RD | CTLFLAG_LOCKED, &gBoSlotsCapValue,
            "BO handles available per client (PHXN_MAX_BOS)");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_bo_slots_full, CTLFLAG_RD | CTLFLAG_LOCKED, &gBoSlotsFull,
            "allocations refused because the client's BO handle table was full");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_map_slots_used, CTLFLAG_RD | CTLFLAG_LOCKED, &gMapSlotsUsed,
            "GPUVM mapping slots currently used across all clients");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_map_slots_cap, CTLFLAG_RD | CTLFLAG_LOCKED, &gMapSlotsCapValue,
            "GPUVM mapping slots available per client (kMaxMaps)");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_map_slots_full, CTLFLAG_RD | CTLFLAG_LOCKED, &gMapSlotsFull,
            "GPUVM maps refused because the client's mapping table was full");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_deferred_full, CTLFLAG_RD | CTLFLAG_LOCKED, &gDeferredFull,
            "frees refused because the client's deferred-free table was full");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_deferred_slots_used, CTLFLAG_RD | CTLFLAG_LOCKED, &gDeferredSlotsUsed,
            "deferred-free slots currently occupied across all clients");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_deferred_slots_cap, CTLFLAG_RD | CTLFLAG_LOCKED, &gDeferredSlotsCapValue,
            "deferred-free slots available per client (kMaxDeferredBos)");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_md_alloc_failed, CTLFLAG_RD | CTLFLAG_LOCKED, &gMdAllocFailed,
            "BO allocations refused because IOBufferMemoryDescriptor could not be created");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_md_prepare_failed, CTLFLAG_RD | CTLFLAG_LOCKED, &gMdPrepareFailed,
            "host imports refused because the memory descriptor could not be prepared");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_pt_allocated, CTLFLAG_RD | CTLFLAG_LOCKED, &gPtAllocated, "64 KiB table chunks allocated");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_pt_returned, CTLFLAG_RD | CTLFLAG_LOCKED, &gPtReturned, "64 KiB table chunks returned on trim or context retirement");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_pt_reused, CTLFLAG_RD | CTLFLAG_LOCKED, &gPtReused, "Empty page tables reused");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_pt_full, CTLFLAG_RD | CTLFLAG_LOCKED, &gPtFull, "No empty page table in this context");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_pt_busy, CTLFLAG_RD | CTLFLAG_LOCKED, &gPtBusy, "Table reuse deferred for outstanding GPU work");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_vm_map_failed, CTLFLAG_RD | CTLFLAG_LOCKED, &gVmMapFailed,
            "GPUVM maps that failed after an allocation succeeded");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_vm_flush_failed, CTLFLAG_RD | CTLFLAG_LOCKED, &gVmFlushFailed,
            "TLB flushes that failed (vmMap/vmUnmap)");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_unmap_freed_ctx, CTLFLAG_RD | CTLFLAG_LOCKED, &gUnmapFreedCtx,
            "frees proven safe by a freed VMID (vmidFree zeroed the PT and flushed the TLB)");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_unmap_held, CTLFLAG_RD | CTLFLAG_LOCKED, &gUnmapHeld,
            "frees refused because the unmap could not prove the VA unreachable (BO kept)");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_live_bos, CTLFLAG_RD | CTLFLAG_LOCKED, &gLiveBos,
            "BOs currently alive across all clients");
SYSCTL_QUAD(_debug, OID_AUTO, phxb_deferred_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, &gDeferredBytes,
            "bytes parked in the deferred-free table waiting for their fence");

static bool vaCanonical(uint64_t va) {
    uint64_t top = va >> 47;
    return top == 0 || top == 0x1FFFF;
}

class IOAccelPhxNativeClient;

static struct sysctl_oid *const kBringupOids[] = {
    &sysctl__debug_phxbos_flush,
    &sysctl__debug_phxbos_flush_bytes,
    &sysctl__debug_phx_hang_ms,
    &sysctl__debug_phx_hang_kills,
    &sysctl__debug_phxclaim_stage,
    &sysctl__debug_phxb_gtt_used,
    &sysctl__debug_phxb_gtt_cap,
    &sysctl__debug_phxb_gtt_refused,
    &sysctl__debug_phxb_gtt_max_bo,
    &sysctl__debug_phxb_gtt_maxbo_refused,
    &sysctl__debug_phxb_vis_used,
    &sysctl__debug_phxb_vis_cap,
    &sysctl__debug_phxb_vis_refused,
    &sysctl__debug_phxb_hi_used,
    &sysctl__debug_phxb_hi_cap,
    &sysctl__debug_phxb_hi_refused,
    &sysctl__debug_phxb_host_used,
    &sysctl__debug_phxb_host_cap,
    &sysctl__debug_phxb_host_refused,
    &sysctl__debug_phxb_bo_slots_cap,
    &sysctl__debug_phxb_bo_slots_full,
    &sysctl__debug_phxb_map_slots_used,
    &sysctl__debug_phxb_map_slots_cap,
    &sysctl__debug_phxb_map_slots_full,
    &sysctl__debug_phxb_deferred_full,
    &sysctl__debug_phxb_bo_hwm,
    &sysctl__debug_phxb_map_hwm,
    &sysctl__debug_phxb_deferred_hwm,
    &sysctl__debug_phxb_vis_hwm,
    &sysctl__debug_phxb_vis_alloc_count,
    &sysctl__debug_phxb_vis_alloc_max,
    &sysctl__debug_phxb_last_hang_ts,
    &sysctl__debug_phxb_trace,
    &sysctl__debug_phxb_deferred,
    &sysctl__debug_phxb_queues,
    &sysctl__debug_phxb_ib,
    &sysctl__debug_phxb_regs,
    &sysctl__debug_phxb_ibtree,
    &sysctl__debug_phxb_hist,
    &sysctl__debug_phx_pfp_sync,
    &sysctl__debug_phxb_deferred_slots_used,
    &sysctl__debug_phxb_deferred_slots_cap,
    &sysctl__debug_phxb_md_alloc_failed,
    &sysctl__debug_phxb_md_prepare_failed,
    &sysctl__debug_phxb_pt_allocated,
    &sysctl__debug_phxb_pt_returned,
    &sysctl__debug_phxb_pt_reused,
    &sysctl__debug_phxb_pt_full,
    &sysctl__debug_phxb_pt_busy,
    &sysctl__debug_phxb_vm_map_failed,
    &sysctl__debug_phxb_vm_flush_failed,
    &sysctl__debug_phxb_unmap_freed_ctx,
    &sysctl__debug_phxb_unmap_held,
    &sysctl__debug_phxb_live_bos,
    &sysctl__debug_phxb_deferred_bytes,
};

class PhxBringup : public IOService {
    OSDeclareDefaultStructors(PhxBringup)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    bool beginAccess();
    void endAccess();
    bool isStopped() const { return __atomic_load_n(&stopped, __ATOMIC_ACQUIRE); }
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;

    bool claimSession();
    void releaseSession();
    IOReturn readRegs(uint32_t first, uint32_t count, uint32_t *out);
    IOReturn vramRead(uint32_t byteOff, uint32_t count, uint32_t *out);
    IOReturn writeReg(uint32_t reg, uint32_t value, uint32_t *readback);
    IOReturn vramWrite(uint32_t byteOff, uint32_t value);
    IOReturn doorbellWrite(uint64_t byteOff, uint64_t value);
    IOReturn sysMem(uint64_t op, uint64_t a, uint64_t b, uint64_t *out0, uint64_t *out1);
    IOReturn smuMessage(uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *argAfter);
    IOReturn pspRing(uint32_t op, uint64_t carveOffset, uint64_t out[4]);
    IOReturn pspSubmit(uint32_t cmdId, uint64_t out[4]);
    IOReturn fwStage(uint32_t dstOffset, const void *bytes, uint32_t len);
    IOReturn loadIpFw(uint32_t fwType, uint32_t fwBufOffset, uint32_t size, uint64_t out[4]);
    IOReturn pspCtl(uint32_t op, uint32_t arg, uint64_t out[4]);
    IOReturn pspRaw(uint32_t cmdId, const uint32_t words[6], uint64_t out[4]);
    bool debugEnabled() const { return debug; }
    // E8: GPU execution. The userspace bring-up maps MES queues (compute = 0, gfx = 1) and hands them over (adoptQueue);
    // user BOs are then mapped into the VMID 8 page table and SUBMIT writes INDIRECT_BUFFERs into the queue's ring.
    IOReturn adoptQueue(const uint64_t in[6]);
    IOReturn claimAccel();
    bool ownsClaim{false};
    bool ownsSysctls{false};
    IOReturn nextMockSequence(uint64_t *seq);
    bool vmHealthy() const { return !__atomic_load_n(&vmFaulted, __ATOMIC_ACQUIRE); }
    bool gpuReady() const { return gq[0].ready || gq[1].ready; }
    // one GPUVM context (VMID 8..15) per client process: RADV instances allocate VAs independently
    uint32_t vmidAlloc();
    bool vmidFree(uint32_t vmid, uint64_t lastSeq);
    void deferClient(IOAccelPhxNativeClient *client);
    IOReturn vmMap(uint32_t vmid, uint64_t va, IOMemoryDescriptor *md, uint64_t off, uint64_t size);
    IOReturn vmUnmap(uint32_t vmid, uint64_t va, uint64_t size);
    // True only when the VMID was allocated and then freed: vmidFree zeroes the whole page table and flushes the TLB
    // before clearing busy (a failed flush keeps busy set), so no live PTE can remain for this context.
    bool vmCtxGone(uint32_t handle) const { return handle && handle <= kMaxCtx && !vm[handle - 1].busy; }
    IOReturn gpuSubmit(uint32_t vmid, bool gfx, const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n, uint64_t *seq,
                      uint32_t cid);
    uint64_t gpuRetired() const;
    // Short sleep slice for fence waits: no busy-spin in kernel on every wait (IOLockSleepDeadline wakes on the
    // microsecond deadline like the flip wait in PhxAccel; the GPU fence is polled around each slice).
    void fenceWaitSleep(uint64_t ns) {
        if (!waitLock) {
            IODelay(50);
            return;
        }
        uint64_t us = (ns + 999ull) / 1000ull;
        if (!us) us = 1;
        if (us > 1000000ull) us = 1000000ull;
        uint64_t deadline = 0;
        clock_interval_to_deadline((uint32_t)us, kMicrosecondScale, &deadline);
        IOLockLock(waitLock);
        IOLockSleepDeadline(waitLock, (event_t)waitLock, deadline, THREAD_UNINT);
        IOLockUnlock(waitLock);
    }
    // Releases a buffer allocated through hardwareOps (the handle is the retained descriptor). Falls back to a direct
    // release when the memory backend is not installed, so a missing MMIO window cannot turn a free into a leak.
    bool releaseMemory(uint64_t handle) {
        if (!handle)
            return false;
        if (hardwareOps.memoryRelease)
            return phxHardwareRelease(hardwareOps, PhxHardwareBackendKind::Native, handle) ==
                   PhxHardwareError::None;
        reinterpret_cast<IOBufferMemoryDescriptor *>(static_cast<uintptr_t>(handle))->release();
        return true;
    }
    bool allocateMemory(uint64_t bytes, uint64_t alignment, uint64_t *handle) {
        return phxHardwareAllocate(hardwareOps, PhxHardwareBackendKind::Native, bytes, alignment, handle) ==
               PhxHardwareError::None;
    }
    // ABI 2: retired sequence across all queues through PhxHardwareOps, with a direct fallback for early boot.
    bool readRetired(uint64_t *sequence) const {
        if (!sequence)
            return false;
        if (hardwareOps.retiredRead)
            return phxHardwareRetired(hardwareOps, PhxHardwareBackendKind::Native, sequence) ==
                   PhxHardwareError::None;
        *sequence = gpuRetired();
        return true;
    }
    const phx_topology *capturedTopology() const { return topology; }
    IOReturn setPowerState(unsigned long ordinal, IOService *whichDevice) override;

private:
    uint32_t rreg(uint32_t reg) const;
    void wreg(uint32_t reg, uint32_t value) const;
    static bool nativeMemoryAllocate(void *context, uint64_t bytes, uint64_t alignment, uint64_t *handle);
    static bool nativeMemoryRelease(void *context, uint64_t handle);
    static bool nativeMmioRead32(void *context, uint64_t offset, uint32_t *value);
    static bool nativeMmioWrite32(void *context, uint64_t offset, uint32_t value);
    static bool nativeRetiredRead(void *context, uint64_t *sequence);
    static int32_t nativeVmMapRange(void *context, uint8_t vmid, uint64_t handle, uint64_t offset, uint64_t va,
                                    uint64_t bytes, uint32_t flags);
    static int32_t nativeVmUnmapRange(void *context, uint8_t vmid, uint64_t va, uint64_t bytes);
    static int32_t nativeSubmitIb(void *context, uint8_t queue, uint32_t handle, const uint64_t *ibVa,
                                  const uint32_t *ibDw, uint32_t count, uint32_t cid, uint64_t *sequence);
    static int32_t nativeFenceWaitRange(void *context, uint8_t queue, uint64_t sequence, uint64_t timeoutNs);
    static bool nativeFirmwareLoad(void *context, uint32_t imageId, const void **bytes, uint64_t *length,
                                   uint32_t *version);
    static void nativeFirmwareRelease(void *context, const void *bytes, uint64_t length);
    bool firmwareRemember(uint32_t imageId, uint32_t offset, uint32_t size);
    void releaseFirmwareImages();
    IOReturn vmMapNative(uint32_t vmid, uint64_t va, IOMemoryDescriptor *md, uint64_t off, uint64_t size);
    IOReturn vmUnmapNative(uint32_t vmid, uint64_t va, uint64_t size);
    IOReturn gpuSubmitNative(uint32_t handle, bool gfx, const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n,
                             uint64_t *seqOut, uint32_t cid);
    uint32_t smuPoll() const;
    bool pspWaitTos(uint32_t timeoutMs) const;
    IOReturn pspRunCmd(uint32_t cmdId, const uint32_t *unionWords, uint32_t nWords, uint64_t out[4]);
    void hdpFlush() const;
    PhxVramRegistry vramPlan{};
    bool publishVram(PhxVramRegistry &plan) {
        return setProperty("phx-vram-state", plan.states, (UInt32)(plan.count * 4)) &&
               setProperty("phx-vram-reserved", plan.ranges, (UInt32)(plan.count * 16));
    }
    void readFbLayout();
    void clearRing();
    IOReturn sysMemLocked(uint64_t op, uint64_t a, uint64_t b, uint64_t *out0, uint64_t *out1);

    IORWLock *lifecycleLock{nullptr};
    bool stopped{false};
    const phx_topology *topology{nullptr};
    bool isSleeping{false};
    IOPCIDevice *pci{nullptr};
    IOMemoryMap *mmio{nullptr};
    PhxHardwareOps hardwareOps{};
    PhxMmioWindow mmioWindow{};
    IOLock *smuLock{nullptr};
    // UMA carve-out ("VRAM"): GPU MC address range and the system physical address behind it.
    uint64_t fbMcBase{0}, fbSize{0}, fbPhys{0};
    // BAR0 framebuffer aperture: the CPU window into the first fbAperLen bytes of VRAM. It is an MMIO
    // region above system RAM (phys 0x8_2040_0000 here, 256 MiB), so CPU writes through it reach the
    // GPU's local memory and never the macOS heap. This is how the PSP ring is initialised.
    IOMemoryMap *fbAper{nullptr};
    IOMemoryMap *doorbellMap{nullptr}; // BAR2: doorbell aperture (2 MiB)
    IOBufferMemoryDescriptor *sysBuf{nullptr}; // debug: physically contiguous system memory for GPU VM experiments
    uint64_t fbAperPhys{0}, fbAperLen{0};
    // MMIO dword to write 0 to for an HDP flush (0 if the NBIO remap register was implausible).
    uint32_t hdpFlushDword{0};
    // PSP KM ring (debug selector 101): MC address once created, else 0. The GPCOM command + fence buffers
    // (selector 103) live just above the ring in VRAM; offsets are VRAM byte offsets, Mc the matching MC address.
    uint64_t ringMc{0}, ringOff{0};
    uint64_t cmdOff{0}, cmdMc{0}, fenceOff{0}, fenceMc{0};
    uint32_t fenceCounter{0};
    // Firmware bring-up regions (set when the ring is created): TMR the PSP copies firmware into, and fw_buf
    // where the CPU stages ucode for LOAD_IP_FW. Offsets are VRAM byte offsets, Mc the matching MC addresses.
    uint64_t tmrOff{0}, tmrMc{0}, tmrSize{0};
    uint64_t fwBufOff{0}, fwBufMc{0}, fwBufSize{0};
    // Driver-owned copies of firmware images served through PhxHardwareOps: the load path records the staged range
    // here and reads it back through the contract, so the driver, not the userspace file, is the image owner.
    struct FwImg { uint32_t id{0}; uint8_t *bytes{nullptr}; uint32_t len{0}; };
    FwImg fwImg[4];
    bool tmrSetUp{false};
    // E8 state: the adopted queues (ring/wb/fence are VRAM byte offsets reached through BAR0) and the VMID 8
    // page-table pool (physically contiguous system memory; page 0 is the root). Sequence numbers are global across
    // the queues; each queue's fence holds the last sequence it finished, and fseq/fend keep its outstanding
    // submissions in order (sequence, ring position after it).
    using GpuQueue = PhxGpuQueue;
    GpuQueue gq[2]{};
    // A GPUVM flush happened since the last submission: the next gfx submission must start with PFP_SYNC_ME, as
    // gfx_v11_0_ring_emit_vm_flush does ("sync PFP to ME, otherwise we might get invalid PFP reads").
    bool tlbFlushed{false};
    uint64_t gSeq{0};
    uint64_t queueFence(const GpuQueue &q) const;
    uint64_t gpuRetiredLocked() const;          // caller holds gpuLock (including vmBind)
    IOLock *gpuLock{nullptr};
    IOLock *waitLock{nullptr};   // sleep anchor for fenceWaitSleep (released while sleeping; never guards state)
    // One GPUVM context (page tables) per client, and the eight hardware VMIDs lent to contexts at submission time,
    // as amdgpu does: a fixed VMID per client capped Metal at eight processes, and with every app allowed Metal the
    // ninth got no device (2026-10-20). A context's handle is its index + 1.
    // A context's page tables, in physically contiguous 64 KiB chunks allocated as it maps (most contexts need one or
    // two): a single 4 MiB contiguous pool per context failed once memory was fragmented. Table i is page i % 16 of
    // chunk i / 16; table 0 is the root.
    static constexpr uint32_t kPtChunkBytes = 64u << 10, kPtChunkPages = kPtChunkBytes / 4096, kPtChunks = (16u << 20) / kPtChunkBytes;
    struct VmCtx {
        IOBufferMemoryDescriptor *chunk[kPtChunks];
        uint64_t chunkPhys[kPtChunks];
        uint64_t phys;                    // the root table
        uint32_t pages, used;
        uint32_t spareCount;
        uint64_t spare[32];
        bool busy;
        uint32_t hw;                      // the hardware VMID pointed at these tables, 0 = none
    };
    static constexpr uint32_t kMaxCtx = kPhxMaxVmContexts;
    VmCtx vm[kMaxCtx]{};
    struct HwVmid {
        uint32_t ctx;                     // handle of the context it points at, 0 = free
        uint64_t lastSeq, lastUse;        // its newest submission; when it was last bound or used
        uint64_t binding;                 // survives free/rebind, even to the same context handle
    };
    HwVmid hwv[8]{};
    uint64_t hwTick{0};
    uint32_t vmBind(uint32_t handle);
    VmCtx *vmCtx(uint32_t handle) { return handle && handle <= kMaxCtx && vm[handle - 1].busy ? &vm[handle - 1] : nullptr; }
    uint64_t *ptTable(const VmCtx &c, uint64_t phys) const;
    bool readPhysical64ReadOnly(uint64_t phys, uint64_t *value) const;
    void hangPt0Range(uint64_t root, uint64_t va, uint64_t bytes, const char *label);
    uint64_t ptTablePhys(VmCtx &c, uint32_t i);
    void trimTables(VmCtx &c, bool retiring);
    bool finishUnmap(VmCtx &c, uint64_t va, uint64_t size);
    uint64_t *emptyTableLink(VmCtx &c, uint64_t table, uint64_t keep, unsigned depth);
    uint64_t *vmPte(VmCtx &c, uint64_t va, bool alloc, IOReturn *error = nullptr);
    bool vmFlushTlb(uint32_t vmid);
    bool vmFaulted{false};
    void ringPut(GpuQueue &q, uint32_t idx, uint32_t value);
    thread_call_t hangCall{nullptr};
    volatile bool hangStop{false};
    static void hangTick(thread_call_param_t self, thread_call_param_t);
    void hangCheck();
    void hangRegsLocked(const char *tag);
    void hangPtesLocked();
    void reapClients();
    IOAccelPhxNativeClient *retiringClients{nullptr};
    void killWaves(uint32_t vmid, bool all);
    bool debug{false};
    bool smuUsed{false};
    volatile SInt32 sessionOpen{0};
};

OSDefineMetaClassAndStructors(PhxBringup, IOService)

class IOAccelPhxNativeClient : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelPhxNativeClient)
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void free() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;

private:
    friend class PhxBringup;
    IOAccelPhxNativeClient *retiringNext{nullptr};
    bool closing{false};
    uint32_t cid{0};              // trace id, unique per client for the life of the kext
    bool releaseResources();
    struct Bo {
        IOMemoryDescriptor *md;   // an IOBufferMemoryDescriptor, or the caller's own pages (host, prepared)
        uint64_t size;
        uint32_t domain;
        uint32_t bits;
        uint8_t *kva;             // the kernel's view of the BO; NULL for host imports, which the kernel never reads
        bool host;
        uint32_t gen;             // creation generation: a reused handle never has the same pair (handle, gen)
    };
    struct Map {
        bool used;
        uint32_t handle;
        uint64_t va, size, off;
        uint32_t flags;
        uint64_t retireSeq; // nonzero: VA reserved, unavailable to new submits until unmap
    };
    uint32_t pendingUnmaps = 0;
    bool retireMappings(uint64_t retired);
    // Keep every VA extent in maps until both the fence and TLB invalidate succeed.
    // Only the descriptor moves here. A freed handle can immediately name a new BO.
    struct DeferredBo {
        bool used;
        bool host;
        IOMemoryDescriptor *md;
        uint64_t va, size, seq;
        uint64_t ts;              // park time, for the age in the dump
        uint32_t domain, bits;
        uint32_t vmid;
    };
    static constexpr uint32_t kMaxDeferredBos = 512;
    DeferredBo deferred[kMaxDeferredBos]{};
    uint32_t deferredCount = 0;
    void reclaimBeforeAllocation();
    void retireDeferred(uint64_t retired);

    IOReturn dispatchMethod(uint32_t selector, IOExternalMethodArguments *a);
    IOReturn doHello(IOExternalMethodArguments *a);
    IOReturn doQueryInfo(IOExternalMethodArguments *a);
    IOReturn doTopology(IOExternalMethodArguments *a);
    IOReturn doVideoQuery(IOExternalMethodArguments *a);
    IOReturn doVideoSubmit(IOExternalMethodArguments *a);
    IOReturn doVideoWait(IOExternalMethodArguments *a);
    IOReturn doVideoDrain(IOExternalMethodArguments *a);
    IOReturn doReadRegs(IOExternalMethodArguments *a);
    IOReturn doBoCreate(IOExternalMethodArguments *a);
    IOReturn doBoFree(IOExternalMethodArguments *a);
    IOReturn doBoImportHost(IOExternalMethodArguments *a);
    IOReturn doBoImportPhys(IOExternalMethodArguments *a);
    void boRelease(Bo &b);
    IOReturn doGemVa(IOExternalMethodArguments *a);
    IOReturn doCtx(IOExternalMethodArguments *a);
    IOReturn doSubmit(IOExternalMethodArguments *a);
    IOReturn doWaitSeq(IOExternalMethodArguments *a);
    IOReturn doSurfGpuMark(IOExternalMethodArguments *a);
    IOReturn doDbgSmu(IOExternalMethodArguments *a);
    IOReturn doDbgPspRing(IOExternalMethodArguments *a);
    IOReturn doDbgVramRead(IOExternalMethodArguments *a);
    IOReturn doDbgPspSubmit(IOExternalMethodArguments *a);
    IOReturn doDbgFwStage(IOExternalMethodArguments *a);
    IOReturn doDbgLoadIpFw(IOExternalMethodArguments *a);
    IOReturn doDbgPspCtl(IOExternalMethodArguments *a);
    IOReturn doDbgPspRaw(IOExternalMethodArguments *a);
    IOReturn doDbgWriteReg(IOExternalMethodArguments *a);
    IOReturn doDbgVramWrite(IOExternalMethodArguments *a);
    IOReturn doDbgDoorbell(IOExternalMethodArguments *a);
    IOReturn doDbgSysMem(IOExternalMethodArguments *a);
    IOReturn doDbgAdoptQueue(IOExternalMethodArguments *a);
    IOReturn doDbgClaim(IOExternalMethodArguments *a);
    void flushBos();
    Bo *findBo(uint32_t h);
    void snapshotIb(uint64_t seq, uint64_t va, uint32_t dw);
    bool readVa(uint64_t va, uint32_t *out, uint32_t n);
    void walkIb(uint64_t va, uint32_t cdw, int depth, char *buf, size_t cap, size_t *poff);
    bool ibCovered(uint64_t vaCanon, uint64_t bytes);
    void freeAll();

    PhxBringup *owner{nullptr};
    IOLock *lock{nullptr};
    bool privileged{false};
    bool hello{false};
    bool sessionClaimed{false};
    uint32_t vmid{0};        // this client's GPUVM context, taken on its first GPU mapping or submission
    uint64_t lastSeq{0};     // its newest submission: the context is released only once the GPU is past it
    bool ensureVmid() { return vmid || (vmid = owner->vmidAlloc()) != 0; }
    Bo *bos{nullptr};      // PHXN_MAX_BOS entries, index = handle
    Map *maps{nullptr};    // kMaxMaps entries
    bool ctx[PHXN_MAX_CTX + 1]{};
    uint64_t visUsed{0}, hiUsed{0}, gttUsed{0}, hostUsed{0};
    task_t task{nullptr};
    uint64_t emitted{0};
    PhxPendingFences pendingFences;
    void retireFences(uint64_t retired, bool publish = true);
};

OSDefineMetaClassAndStructors(IOAccelPhxNativeClient, IOUserClient)

// ---- service ---------------------------------------------------------------------------------------------

bool PhxBringup::start(IOService *provider) {
    int dummy = 0;
    if (PE_parse_boot_argn("-phxbringupoff", &dummy, sizeof(dummy)))
        return false;
    pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return false;
    lifecycleLock = IORWLockAlloc();
    if (!lifecycleLock) return false;
    smuLock = IOLockAlloc();
    gpuLock = IOLockAlloc();
    waitLock = IOLockAlloc();
    hangCall = thread_call_allocate(hangTick, this);
    // No PCI state changes, mappings or service publication until the worker
    // and both lock domains are available. free() owns lifecycleLock.
    if (!smuLock || !gpuLock || !waitLock || !hangCall || !IOService::start(provider)) {
        if (hangCall) { thread_call_free(hangCall); hangCall = nullptr; }
        if (smuLock) { IOLockFree(smuLock); smuLock = nullptr; }
        if (gpuLock) { IOLockFree(gpuLock); gpuLock = nullptr; }
        if (waitLock) { IOLockFree(waitLock); waitLock = nullptr; }
        pci = nullptr;
        return false;
    }
    pci->retain();
    {
        uint16_t v = pci->configRead16(0);
        uint16_t d = pci->configRead16(2);
        uint8_t rev = pci->configRead8(8);
        uint16_t sv = pci->configRead16(0x2c);
        uint16_t sd = pci->configRead16(0x2e);
        topology = phx_find_topology(v, d, rev, sv, sd);
        if (topology) {
            setProperty("phx-topology-cu", topology->cu_active_number, 32);
            setProperty("phx-topology-rb", topology->num_rb_pipes, 32);
            IOLog("PhxBringup: topology matched: %u active CUs, %u RBs for device 0x%04x:0x%04x\n",
                  topology->cu_active_number, topology->num_rb_pipes, v, d);
        }
    }
    PMinit();
    this->joinPMtree(provider);
    static IOPMPowerState pmStates[2] = {
        { 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, IOPMDeviceUsable, IOPMPowerOn, IOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
    };
    registerPowerDriver(this, pmStates, 2);
    {   // the GPU must be a bus master before it can DMA to/from system memory (page tables, user BOs)
        uint16_t cmd = pci->configRead16(kIOPCIConfigCommand);
        setProperty("phx-pci-cmd-before", cmd, 16);
        pci->setBusMasterEnable(true);
        pci->setMemoryEnable(true);
        setProperty("phx-pci-cmd-after", pci->configRead16(kIOPCIConfigCommand), 16);
    }
    mmio = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5);
    if (mmio) {
        mmioWindow = {reinterpret_cast<volatile uint8_t *>(mmio->getVirtualAddress()), mmio->getLength()};
        hardwareOps.abiVersion = 2;
        hardwareOps.backend = PhxHardwareBackendKind::Native;
        hardwareOps.context = this;
        hardwareOps.mmioBytes = mmio->getLength();
        hardwareOps.mmioRead32 = &PhxBringup::nativeMmioRead32;
        hardwareOps.mmioWrite32 = &PhxBringup::nativeMmioWrite32;
        hardwareOps.memoryAllocate = &PhxBringup::nativeMemoryAllocate;
        hardwareOps.memoryRelease = &PhxBringup::nativeMemoryRelease;
        hardwareOps.retiredRead = &PhxBringup::nativeRetiredRead;
        hardwareOps.vmMapRange = &PhxBringup::nativeVmMapRange;
        hardwareOps.vmUnmapRange = &PhxBringup::nativeVmUnmapRange;
        hardwareOps.submitIb = &PhxBringup::nativeSubmitIb;
        hardwareOps.fenceWaitRange = &PhxBringup::nativeFenceWaitRange;
        hardwareOps.firmwareLoad = &PhxBringup::nativeFirmwareLoad;
        hardwareOps.firmwareRelease = &PhxBringup::nativeFirmwareRelease;
    }
    fbAper = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (fbAper) {
        fbAperLen = fbAper->getLength();
        fbAperPhys = fbAper->getPhysicalAddress();
    }
    doorbellMap = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
    uint32_t dbg = 0;
    debug = PE_parse_boot_argn("phxdebug", &dbg, sizeof(dbg)) && dbg == 1;
    if (mmio) {
        readFbLayout();
        // HDP flush window: the NBIO remap register holds the BAR5 byte offset where writing 0 flushes the
        // host data path. Accept it only if it is a plausible dword offset inside our MMIO aperture.
        uint32_t remap = rreg(PHX_NBIO_REMAP_HDP_MEM_FLUSH_CNTL);
        if (remap && remap != 0xFFFFFFFFu && (remap & 3) == 0 && static_cast<uint64_t>(remap) + 4 <= mmio->getLength())
            hdpFlushDword = remap >> 2;
        setProperty("phx-hdp-flush-dword", hdpFlushDword, 32);
    }
    setProperty("phx-build", PHX_KEXT_BUILD, 32);
    setProperty("phx-stage", "E3");
    setProperty("phx-debug", debug);
    setProperty("phx-fb-aper-phys", fbAperPhys, 64);
    setProperty("phx-fb-aper-len", fbAperLen, 64);
    IOLog("PhxBringup: service up (mmio %s, bar0 %s %llu MiB, debug %d)\n", mmio ? "mapped" : "unmapped",
          fbAper ? "mapped" : "unmapped", (unsigned long long)(fbAperLen >> 20), debug);
    {
        uint64_t d;
        clock_interval_to_deadline(500, kMillisecondScale, &d);
        thread_call_enter_delayed(hangCall, d);
    }
    registerService();
    return true;
}

bool PhxBringup::beginAccess() {
    if (!lifecycleLock)
        return false;
    IORWLockRead(lifecycleLock);
    if (isStopped() || isSleeping) {
        IORWLockUnlock(lifecycleLock);
        return false;
    }
    return true;
}

void PhxBringup::endAccess() {
    IORWLockUnlock(lifecycleLock);
}

void PhxBringup::free() {
    if (lifecycleLock)
        IORWLockFree(lifecycleLock);
    IOService::free();
}

void PhxBringup::stop(IOService *provider) {
    if (!lifecycleLock) {
        IOService::stop(provider);
        return;
    }
    IORWLockWrite(lifecycleLock);
    if (isStopped()) {
        IORWLockUnlock(lifecycleLock);
        return;
    }
    __atomic_store_n(&stopped, true, __ATOMIC_RELEASE);
    if (ownsClaim && pci && pci->getProperty("nmxgpu-claimed") == kOSBooleanTrue)
        pci->removeProperty("nmxgpu-claimed");
    // Existing entry points have left before the writer lock is granted.
    const bool quarantine = gq[0].ready || gq[1].ready || sysBuf;
    if (quarantine)
        retain(); // DMA cannot be proven stopped: keep service, maps, locks and page tables alive until reboot.
    if (hangCall) {
        __atomic_store_n(&hangStop, true, __ATOMIC_RELEASE);
        thread_call_cancel_wait(hangCall);
        thread_call_cancel_wait(hangCall); // drain a successor queued by the running tick
        thread_call_free(hangCall);
        hangCall = nullptr;
    }
    if (ownsSysctls) {
        for (auto *oid : kBringupOids) sysctl_unregister_oid(oid);
        ownsSysctls = false;
        __atomic_store_n(&gSysctlUp, 0u, __ATOMIC_RELEASE);
    }
    if (quarantine) {
        IOLog("PhxBringup: stopped with DMA resources pinned; reboot required to unload safely\n");
        IORWLockUnlock(lifecycleLock);
        PMstop();
        IOService::stop(provider);
        return;
    }
    clearRing();
    if (fbAper) {
        fbAper->release();
        fbAper = nullptr;
    }
    if (sysBuf) {
        sysBuf->release();
        sysBuf = nullptr;
    }
    gq[0].ready = gq[1].ready = false;
    for (VmCtx &c : vm) {
        for (IOBufferMemoryDescriptor *b : c.chunk)
            if (b)
                b->release();
        c = VmCtx{};
    }
    for (HwVmid &h : hwv)
        h = HwVmid{};
    if (gpuLock) {
        IOLockFree(gpuLock);
        gpuLock = nullptr;
    }
    if (waitLock) {
        IOLockFree(waitLock);
        waitLock = nullptr;
    }
    if (doorbellMap) {
        doorbellMap->release();
        doorbellMap = nullptr;
    }
    releaseFirmwareImages();
    hardwareOps = PhxHardwareOps{};
    mmioWindow = PhxMmioWindow{};
    if (mmio) {
        mmio->release();
        mmio = nullptr;
    }
    if (pci) {
        pci->release();
        pci = nullptr;
    }
    if (smuLock) {
        IOLockFree(smuLock);
        smuLock = nullptr;
    }
    IORWLockUnlock(lifecycleLock);
    PMstop();
    IOService::stop(provider);
}

IOReturn PhxBringup::setPowerState(unsigned long ordinal, IOService *whichDevice) {
    if (ordinal == 0) {
        IOLog("PhxBringup: powerStateWillChange to sleep (state 0)\n");
        isSleeping = true;
    } else {
        IOLog("PhxBringup: powerStateDidChange from sleep (state 1)\n");
        isSleeping = false;
        if (hangCall && !__atomic_load_n(&hangStop, __ATOMIC_ACQUIRE)) {
            uint64_t d;
            clock_interval_to_deadline(500, kMillisecondScale, &d);
            thread_call_enter_delayed(hangCall, d);
        }
    }
    return IOPMAckImplied;
}

uint32_t PhxBringup::rreg(uint32_t reg) const {
    uint32_t value = UINT32_MAX;
    if (phxHardwareRead32(hardwareOps, PhxHardwareBackendKind::Native, (uint64_t)reg * sizeof(uint32_t), &value) !=
        PhxHardwareError::None)
        return UINT32_MAX;
    return value;
}

void PhxBringup::wreg(uint32_t reg, uint32_t value) const {
    (void)phxHardwareWrite32(hardwareOps, PhxHardwareBackendKind::Native,
                             (uint64_t)reg * sizeof(uint32_t), value);
}

// Native memory backend for PhxHardwareOps: the handle is the retained IOBufferMemoryDescriptor itself, so the
// caller keeps using the same descriptor API while the allocation still goes through the hardware contract.
bool PhxBringup::nativeMemoryAllocate(void *, uint64_t bytes, uint64_t alignment, uint64_t *handle) {
    if (!handle || !bytes || alignment < PAGE_SIZE || (alignment & (alignment - 1)))
        return false;
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, bytes, alignment);
    if (!md)
        return false;
    *handle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(md));
    return true;
}

bool PhxBringup::nativeMemoryRelease(void *, uint64_t handle) {
    if (!handle)
        return false;
    reinterpret_cast<IOBufferMemoryDescriptor *>(static_cast<uintptr_t>(handle))->release();
    return true;
}

// ABI 2: context is the driver itself, so MMIO and the retired sequence share one owner. The MMIO callbacks keep the
// bounds-checked PhxMmioWindow path; only the pointer they receive changes.
bool PhxBringup::nativeMmioRead32(void *context, uint64_t offset, uint32_t *value) {
    return phxMmioWindowRead32(&static_cast<PhxBringup *>(context)->mmioWindow, offset, value);
}

bool PhxBringup::nativeMmioWrite32(void *context, uint64_t offset, uint32_t value) {
    return phxMmioWindowWrite32(&static_cast<PhxBringup *>(context)->mmioWindow, offset, value);
}

bool PhxBringup::nativeRetiredRead(void *context, uint64_t *sequence) {
    if (!sequence)
        return false;
    *sequence = static_cast<PhxBringup *>(context)->gpuRetired();
    return true;
}

// ABI 2: offset-aware VM map/unmap. The backend code is the native IOReturn, preserved for the client path.
int32_t PhxBringup::nativeVmMapRange(void *context, uint8_t vmid, uint64_t handle, uint64_t offset, uint64_t va,
                                     uint64_t bytes, uint32_t) {
    IOMemoryDescriptor *md = reinterpret_cast<IOMemoryDescriptor *>(static_cast<uintptr_t>(handle));
    return static_cast<int32_t>(
        static_cast<PhxBringup *>(context)->vmMapNative(vmid, va, md, offset, bytes));
}

int32_t PhxBringup::nativeVmUnmapRange(void *context, uint8_t vmid, uint64_t va, uint64_t bytes) {
    return static_cast<int32_t>(static_cast<PhxBringup *>(context)->vmUnmapNative(vmid, va, bytes));
}

int32_t PhxBringup::nativeSubmitIb(void *context, uint8_t queue, uint32_t handle, const uint64_t *ibVa,
                                   const uint32_t *ibDw, uint32_t count, uint32_t cid, uint64_t *sequence) {
    return static_cast<int32_t>(static_cast<PhxBringup *>(context)->gpuSubmitNative(
        handle, queue == 1, ibVa, ibDw, count, sequence, cid));
}

// ABI 2: per-queue fence wait. The caller already holds gpuLock when this comes from the submit path, so no locking
// here; the same 50 us / 1 ms backoff as the client wait keeps latency low without starving the scheduler.
int32_t PhxBringup::nativeFenceWaitRange(void *context, uint8_t queue, uint64_t sequence, uint64_t timeoutNs) {
    auto *self = static_cast<PhxBringup *>(context);
    GpuQueue &q = self->gq[queue & 1u];
    uint64_t waited = 0;
    while (self->queueFence(q) < sequence) {
        if (waited >= timeoutNs)
            return static_cast<int32_t>(kIOReturnTimeout);
        if (waited < 1000000ull) {
            IODelay(50);
            waited += 50000ull;
        } else {
            IOSleep(1);
            waited += 1000000ull;
        }
    }
    return 0;
}

// ABI 2: firmware images the driver keeps after the userspace stage step. The bytes are copied out of fw_buf once and
// then served through the contract, so the load path no longer depends on the caller's copy staying alive.
bool PhxBringup::firmwareRemember(uint32_t imageId, uint32_t offset, uint32_t size) {
    if (!imageId || !fbAper || !fwBufSize || !size || static_cast<uint64_t>(offset) + size > fwBufSize)
        return false;
    uint8_t *copy = static_cast<uint8_t *>(IOMalloc(size));
    if (!copy)
        return false;
    IOLockLock(smuLock);
    const volatile uint8_t *src =
        reinterpret_cast<const volatile uint8_t *>(fbAper->getVirtualAddress()) + fwBufOff + offset;
    for (uint32_t i = 0; i < size; i++)
        copy[i] = src[i];
    __asm__ __volatile__("sfence" ::: "memory");
    int slot = -1, spare = -1;
    for (int i = 0; i < 4; i++) {
        if (fwImg[i].id == imageId) { slot = i; break; }
        if (!fwImg[i].id && spare < 0) spare = i;
    }
    if (slot < 0)
        slot = spare;
    IOLockUnlock(smuLock);
    if (slot < 0) {
        IOFree(copy, size);
        return false;
    }
    if (fwImg[slot].bytes)
        IOFree(fwImg[slot].bytes, fwImg[slot].len);
    fwImg[slot] = FwImg{imageId, copy, size};
    return true;
}

bool PhxBringup::nativeFirmwareLoad(void *context, uint32_t imageId, const void **bytes, uint64_t *length,
                                    uint32_t *version) {
    auto *self = static_cast<PhxBringup *>(context);
    if (!bytes || !length || !version)
        return false;
    for (const FwImg &img : self->fwImg) {
        if (img.id == imageId && img.bytes) {
            *bytes = img.bytes;
            *length = img.len;
            *version = 1;
            return true;
        }
    }
    return false;
}

void PhxBringup::nativeFirmwareRelease(void *context, const void *bytes, uint64_t) {
    auto *self = static_cast<PhxBringup *>(context);
    for (FwImg &img : self->fwImg) {
        if (img.bytes && img.bytes == bytes) {
            IOFree(img.bytes, img.len);
            img = FwImg{};
            return;
        }
    }
}

void PhxBringup::releaseFirmwareImages() {
    for (FwImg &img : fwImg) {
        if (img.bytes) {
            IOFree(img.bytes, img.len);
            img = FwImg{};
        }
    }
}

// FB location (MC, 16 MiB units, FB_BASE bits 23:0) and the system physical address of the carve-out (FB_OFFSET << 24).
void PhxBringup::readFbLayout() {
    uint32_t base = rreg(PHX_MMMC_VM_FB_LOCATION_BASE) & 0x00FFFFFF;
    uint32_t top = rreg(PHX_MMMC_VM_FB_LOCATION_TOP) & 0x00FFFFFF;
    fbMcBase = static_cast<uint64_t>(base) << 24;
    fbSize = top >= base ? (static_cast<uint64_t>(top - base) + 1) << 24 : 0;
    fbPhys = static_cast<uint64_t>(rreg(PHX_MMMC_VM_FB_OFFSET)) << 24;
    setProperty("phx-fb-mc-base", fbMcBase, 64);
    setProperty("phx-fb-size", fbSize, 64);
    setProperty("phx-fb-phys", fbPhys, 64);
    // Known ranges of the mesboot experiment, from the live H-07 read: boot framebuffer, the data at the old carve-out
    // start, GART page table, PSP TOC and TMR. Queue rings/WB/fences are added by adoptQueue below.
    vramPlan.reserve(0x0000000ull, 0x2000000ull, 1);   // boot framebuffer/console: FIRMWARE_RESERVED
    vramPlan.reserve(0x2000000ull, 0x400000ull, 0);    // live data at the old carve-out start: UNKNOWN (forbidden)
    vramPlan.reserve(0x2400000ull, 0x40000ull, 2);     // GART_PT: GPU_RESERVED
    vramPlan.reserve(0x4000000ull, 0x100000ull, 1);    // PSP TOC: FIRMWARE_RESERVED
    vramPlan.reserve(0x8000000ull, 0x1000000ull, 1);   // PSP TMR: FIRMWARE_RESERVED
    // Two 20 MiB slots followed by a cursor at +56 MiB. GPU-only on 83D3.
    constexpr uint64_t kDisplayArenaOff = 0x4100000ull, kDisplayArenaSize = 0x3f00000ull;
    if (!vramPlan.overlaps(kDisplayArenaOff, kDisplayArenaSize) &&
        vramPlan.reserve(kDisplayArenaOff, kDisplayArenaSize, 4) && publishVram(vramPlan)) {
        setProperty("phx-display-arena-off", kDisplayArenaOff, 64);
        setProperty("phx-display-arena-size", kDisplayArenaSize, 64);
        setProperty("phx-display-arena-state", 4, 32);
        IOLog("PhxBringup: display arena reserved at VRAM 0x%llx, %llu MiB (owner, SCANOUT_RESERVED)\n",
              (unsigned long long)kDisplayArenaOff, (unsigned long long)(kDisplayArenaSize >> 20));
    } else {
        IOLog("PhxBringup: display arena 0x%llx overlaps the VRAM plan, not published\n",
              (unsigned long long)kDisplayArenaOff);
    }
    // About This Mac / System Information name the GPU from the PCI device's "model" and size its memory from
    // "VRAM,totalMB"; without them the 780M read "Display, 15 MB" (the boot framebuffer)
    static const char kModel780[] = "AMD Radeon 780M";
    static const char kModel760[] = "AMD Radeon 760M";
    static const char kModel740[] = "AMD Radeon 740M";
    const char *model = kModel780;
    unsigned modelSize = sizeof(kModel780);
    if (topology) {
        if (topology->cu_active_number <= 4) {
            model = kModel740; modelSize = sizeof(kModel740);
        } else if (topology->cu_active_number <= 8) {
            model = kModel760; modelSize = sizeof(kModel760);
        }
    }
    if (OSData *m = OSData::withBytes(model, modelSize)) {
        pci->setProperty("model", m);
        m->release();
    }
    if (fbSize)
        pci->setProperty("VRAM,totalMB", fbSize >> 20, 32);
}

void PhxBringup::clearRing() {
    ringMc = ringOff = 0;
    cmdOff = cmdMc = fenceOff = fenceMc = 0;
    fenceCounter = 0;
    tmrOff = tmrMc = tmrSize = 0;
    fwBufOff = fwBufMc = fwBufSize = 0;
    tmrSetUp = false;
}

// Drain the host data path so the PSP sees our VRAM writes before we ring the doorbell (C2PMSG_67).
void PhxBringup::hdpFlush() const {
    if (hdpFlushDword)
        wreg(hdpFlushDword, 0);
    (void)rreg(0x0DE3);   // read-back barrier (GRBM_STATUS), as in the reference
}

// Read-only: count dwords from VRAM at byteOff, through the BAR0 aperture. Used by debug selector 102 to
// find the live console framebuffer and a free (all-zero) VRAM region for the PSP structures.
IOReturn PhxBringup::vramRead(uint32_t byteOff, uint32_t count, uint32_t *out) {
    if (!fbAper)
        return kIOReturnNotReady;
    if ((byteOff & 3) || (static_cast<uint64_t>(byteOff) + static_cast<uint64_t>(count) * 4) > fbAperLen)
        return kIOReturnBadArgument;
    volatile uint32_t *v = reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + byteOff);
    for (uint32_t i = 0; i < count; i++)
        out[i] = v[i];
    return kIOReturnSuccess;
}

// Write one MMIO dword (bring-up experimentation; root + phxdebug only). Returns the readback.
IOReturn PhxBringup::writeReg(uint32_t reg, uint32_t value, uint32_t *readback) {
    if (!mmio)
        return kIOReturnNotReady;
    if ((static_cast<uint64_t>(reg) + 1) * 4 > mmio->getLength())
        return kIOReturnBadArgument;
    wreg(reg, value);
    __asm__ __volatile__("mfence" ::: "memory");
    *readback = rreg(reg);
    return kIOReturnSuccess;
}

// Debug DMA storage: one allocation per boot; the raw register path has no verified reset protocol.
IOReturn PhxBringup::sysMem(uint64_t op, uint64_t a, uint64_t b, uint64_t *out0, uint64_t *out1) {
    *out0 = *out1 = 0;
    if (!gpuLock)
        return kIOReturnNotReady;
    IOLockLock(gpuLock);
    const IOReturn result = sysMemLocked(op, a, b, out0, out1);
    IOLockUnlock(gpuLock);
    return result;
}

IOReturn PhxBringup::sysMemLocked(uint64_t op, uint64_t a, uint64_t b, uint64_t *out0, uint64_t *out1) {
    if (op < 1 || op > 4)
        return kIOReturnBadArgument;
    if (op == 1) {
        if (a == 0 || a > (64ull << 20))
            return kIOReturnBadArgument;
        // shortcut: retain exposed debug DMA pages until reboot; replacement needs a proven GPU reset protocol.
        if (sysBuf)
            return kIOReturnBusy;
        IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, a, 0x00007FFFFFFFF000ull);
        if (!buffer)
            return kIOReturnNoMemory;
        bzero(buffer->getBytesNoCopy(), a);
        sysBuf = buffer;
        *out0 = sysBuf->getPhysicalAddress();
        *out1 = sysBuf->getLength();
        return kIOReturnSuccess;
    }
    if (!sysBuf)
        return kIOReturnNotReady;
    if (op == 4)
        return kIOReturnBusy;
    if ((a & 3) || !phxRangeFits(a, 4, sysBuf->getLength()))
        return kIOReturnBadArgument;
    volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(sysBuf->getBytesNoCopy()) + a);
    if (op == 2) {
        __asm__ __volatile__("clflush (%0)\n\tmfence" ::"r"(p) : "memory");
        *out1 = *p;
        *out0 = sysBuf->getPhysicalAddress();
        return kIOReturnSuccess;
    }
    *p = static_cast<uint32_t>(b);
    __asm__ __volatile__("clflush (%0)\n\tmfence" ::"r"(p) : "memory");
    return kIOReturnSuccess;
}

// ---- E8: GPU execution ------------------------------------------------------------------------------------
// Everything here reproduces what tools/phxctl/mesboot.c proved on the 780M: VMID 8 with a 4-level table in
// system memory (PDE = next|VALID|SYSTEM|SNOOPED, no BFS/TF since gmc_v11 has translate_further off), system-page
// PTEs with MTYPE 4, invalidation on engine 17, and an ACQUIRE/RELEASE_MEM GL2 writeback after each IB.
static constexpr uint32_t kFirstUserVmid = 8, kNumUserVmids = 8;   // VMIDs 8..15, lent to client contexts (vmBind)
static constexpr uint64_t kPteSysFlags = 0x77ull | (4ull << 48);  // VALID SYSTEM SNOOPED EXEC READ WRITE, MTYPE 4
static constexpr uint64_t kPtAddrMask = 0x0000FFFFFFFFF000ull;
// GC registers (absolute dword index, GC base 0x1260): context n = context 0 + n (CNTL) / + 2n (address pairs),
// invalidation engine 17
static constexpr uint32_t kRegCtx0Cntl = 0x28E8, kRegCtx0BaseLo = 0x2953, kRegCtx0StartLo = 0x2973, kRegCtx0EndLo = 0x2993;
static constexpr uint32_t kRegInvEng17Req = 0x291C, kRegInvEng17Ack = 0x292E;

static inline void flushLine(const volatile void *p) {
    __asm__ __volatile__("clflush (%0)" ::"r"(p) : "memory");
}

uint64_t *PhxBringup::ptTable(const VmCtx &c, uint64_t phys) const {
    for (uint32_t i = 0; i < kPtChunks && c.chunk[i]; i++)
        if (phys - c.chunkPhys[i] < kPtChunkBytes)
            return reinterpret_cast<uint64_t *>(static_cast<uint8_t *>(c.chunk[i]->getBytesNoCopy()) + (phys - c.chunkPhys[i]));
    return nullptr;
}

// The physical address of table i, allocating (zeroed, flushed) the chunk it lives in; 0 when that fails.
uint64_t PhxBringup::ptTablePhys(VmCtx &c, uint32_t i) {
    const uint32_t k = i / kPtChunkPages;
    if (k >= kPtChunks)
        return 0;
    if (!c.chunk[k]) {
        IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, kPtChunkBytes, kPtAddrMask);
        if (!b)
            return 0;
        uint8_t *p = static_cast<uint8_t *>(b->getBytesNoCopy());
        IOByteCount span = 0;
        const addr64_t phys = b->getPhysicalSegment(0, &span, kIOMemoryMapperNone);
        if (!p || b->getLength() < kPtChunkBytes || span < kPtChunkBytes ||
            !phys || (phys & 4095) || !phxRangeFits(phys, kPtChunkBytes, 1ull << 48)) {
            b->release();
            return 0;
        }
        bzero(p, kPtChunkBytes);
        for (uint32_t o = 0; o < kPtChunkBytes; o += 64)
            flushLine(p + o);
        OSAddAtomic64(1, &gPtAllocated);
        c.chunk[k] = b;
        c.chunkPhys[k] = phys;
    }
    return c.chunkPhys[k] + static_cast<uint64_t>(i % kPtChunkPages) * 4096;
}

bool PhxBringup::readPhysical64ReadOnly(uint64_t phys, uint64_t *value) const {
    if (!value || !phys || (phys & 7) || (phys & ~(kPtAddrMask | 4095ull)))
        return false;
    const uint64_t page = phys & ~4095ull;
    const uint64_t offset = phys & 4095ull;
    IODeviceMemory *memory = IODeviceMemory::withRange(static_cast<IOPhysicalAddress>(page), 4096);
    if (!memory)
        return false;
    IOMemoryMap *mapping = memory->map(kIOMapReadOnly);
    memory->release();
    if (!mapping)
        return false;
    const volatile uint64_t *entries = reinterpret_cast<const volatile uint64_t *>(mapping->getVirtualAddress());
    *value = entries[offset / sizeof(uint64_t)];
    mapping->release();
    return true;
}

void PhxBringup::hangPt0Range(uint64_t root, uint64_t va, uint64_t bytes, const char *label) {
    bool pageFailureLogged = false;
    auto reader = [this](uint64_t address, uint64_t *entry) { return readPhysical64ReadOnly(address, entry); };
    auto visitor = [&](uint64_t pageIndex, const PhxPtWalk &walk, PhxPtWalkError error) {
        if (error != PhxPtWalkError::None)
            pageFailureLogged = true;
        if (gHangRegsLen >= (int)sizeof gHangRegs - 420)
            return;
        const uint64_t pte = walk.entry[3];
        const bool readableExecutable = error == PhxPtWalkError::None && (pte & 0x31) == 0x31;
        const int n = snprintf(gHangRegs + gHangRegsLen, sizeof gHangRegs - (size_t)gHangRegsLen,
                               "pt0-walk label=%s page=%llu root=0x%llx va=0x%llx error=%s "
                               "e0@0x%llx=0x%llx e1@0x%llx=0x%llx e2@0x%llx=0x%llx "
                               "e3@0x%llx=0x%llx phys=0x%llx valid=%u system=%u snoop=%u exec=%u read=%u write=%u me-readable-executable=%u\n",
                               label, (unsigned long long)pageIndex, (unsigned long long)root,
                               (unsigned long long)walk.va, phxPtWalkErrorName(error),
                               (unsigned long long)walk.entryAddress[0], (unsigned long long)walk.entry[0],
                               (unsigned long long)walk.entryAddress[1], (unsigned long long)walk.entry[1],
                               (unsigned long long)walk.entryAddress[2], (unsigned long long)walk.entry[2],
                               (unsigned long long)walk.entryAddress[3], (unsigned long long)pte,
                               (unsigned long long)(walk.physical & ~4095ull), (unsigned)(pte & 1),
                               (unsigned)((pte >> 1) & 1), (unsigned)((pte >> 2) & 1),
                               (unsigned)((pte >> 4) & 1), (unsigned)((pte >> 5) & 1), (unsigned)((pte >> 6) & 1),
                               readableExecutable ? 1u : 0u);
        if (n > 0) gHangRegsLen += n < (int)sizeof gHangRegs - gHangRegsLen ? n : (int)sizeof gHangRegs - gHangRegsLen - 1;
    };
    const PhxPtWalkError error = phxPtWalkRange(root, va, bytes, reader, visitor, 256,
                                               PhxPtAccessRead | PhxPtAccessExecute);
    if (error != PhxPtWalkError::None && !pageFailureLogged) {
        if (gHangRegsLen < (int)sizeof gHangRegs - 200) {
            const int n = snprintf(gHangRegs + gHangRegsLen, sizeof gHangRegs - (size_t)gHangRegsLen,
                                   "pt0-walk label=%s va=0x%llx bytes=%llu error=%s (walk bounded to 256 pages)\n",
                                   label, (unsigned long long)va, (unsigned long long)bytes, phxPtWalkErrorName(error));
            if (n > 0) gHangRegsLen += n < (int)sizeof gHangRegs - gHangRegsLen ? n : (int)sizeof gHangRegs - gHangRegsLen - 1;
        }
    }
}

// gpuLock held. Only descend through directory levels. A leaf contains
// data addresses, never child tables. Keep the directory we are extending:
// its ancestors have at least one valid entry and cannot be selected.
uint64_t *PhxBringup::emptyTableLink(VmCtx &c, uint64_t table, uint64_t keep, unsigned depth) {
    uint64_t *dir = ptTable(c, table);
    if (!dir || !depth) return nullptr;
    for (unsigned i = 0; i < 512; ++i) {
        if (!(dir[i] & 1)) continue;
        const uint64_t phys = dir[i] & kPtAddrMask;
        if (phys == c.phys) continue;
        uint64_t *child = ptTable(c, phys);
        if (!child) continue;
        unsigned j = 0;
        while (j < 512 && !child[j]) ++j;
        if (j == 512) {
            if (phys != keep) return dir + i;
            continue;
        }
        if (depth > 1) {
            uint64_t *link = emptyTableLink(c, phys, keep, depth - 1);
            if (link) return link;
        }
    }
    return nullptr;
}

uint64_t *PhxBringup::vmPte(VmCtx &c, uint64_t va, bool alloc, IOReturn *error) {
    uint64_t tbl = c.phys;
    for (int shift = 39; shift >= 21; shift -= 9) {
        uint64_t *t = ptTable(c, tbl);
        if (!t)
            return nullptr;
        uint64_t *e = t + ((va >> shift) & 511);
        if (!(*e & 1)) {
            if (!alloc) return nullptr;
            uint64_t child = 0;
            if (c.spareCount) {
                child = c.spare[--c.spareCount];
                OSAddAtomic64(1, &gPtReused);
            } else if (c.used < c.pages) {
                child = ptTablePhys(c, c.used);
                if (child) ++c.used;
            }
            if (!child) {
                if (c.hw && (c.hw < kFirstUserVmid || c.hw >= kFirstUserVmid + kNumUserVmids ||
                             hwv[c.hw - kFirstUserVmid].lastSeq > gpuRetiredLocked())) {
                    OSAddAtomic64(1, &gPtBusy);
                    if (error) *error = kIOReturnBusy;
                    return nullptr;
                }
                uint64_t *old = emptyTableLink(c, c.phys, tbl, 3);
                if (!old) {
                    OSAddAtomic64(1, &gPtFull);
                    return nullptr;
                }
                child = *old & kPtAddrMask;
                *old = 0;
                flushLine(old);
                // Never alias two prefixes, even transiently. A failed
                // invalidate quarantines the context and the detached page.
                if (c.hw && !vmFlushTlb(c.hw)) {
                    if (error) *error = kIOReturnTimeout;
                    return nullptr;
                }
                OSAddAtomic64(1, &gPtReused);
            }
            *e = child | 7;
            flushLine(e);
        }
        tbl = *e & kPtAddrMask;
    }
    uint64_t *t = ptTable(c, tbl);
    return t ? t + ((va >> 12) & 511) : nullptr;
}

bool PhxBringup::vmFlushTlb(uint32_t vmid) {
    __asm__ __volatile__("mfence" ::: "memory");
    wreg(kRegInvEng17Req, 0x00F80000u | (1u << vmid) | 1u);
    for (int i = 0; i < 1000; i++) {
        const uint32_t ack = rreg(kRegInvEng17Ack);
        if (ack != 0xFFFFFFFFu && (ack & (1u << vmid))) {
            tlbFlushed = true;
            return true;
        }
        IODelay(1);
    }
    __atomic_store_n(&vmFaulted, true, __ATOMIC_RELEASE);
    IOLog("PhxBringup: VMID %u TLB invalidation failed; retaining GPU resources until reboot\n", vmid);
    return false;
}

// Takes a free context: empty tables (root only), no hardware VMID until its first submission. Returns its handle,
// 0 when all kMaxCtx are in use.
uint32_t PhxBringup::vmidAlloc() {
    if (!gpuReady() || !vmHealthy())
        return 0;
    IOLockLock(gpuLock);
    for (uint32_t i = 0; i < kMaxCtx; i++) {
        VmCtx &c = vm[i];
        if (c.busy)
            continue;
        if (!c.chunk[0]) {
            c.phys = ptTablePhys(c, 0);
            if (!c.phys)
                break;
            c.pages = kPtChunks * kPtChunkPages;
        }
        c.used = 1;
        c.spareCount = 0;
        c.busy = true;
        c.hw = 0;
        IOLockUnlock(gpuLock);
        return i + 1;
    }
    IOLockUnlock(gpuLock);
    return 0;
}

// Points a hardware VMID at the context's tables for a submission (gpuLock held): the one it already has, a free one,
// or the least recently used one whose submissions the GPU has all finished (waits for one, bounded ~2 s). 0 on timeout.
uint32_t PhxBringup::vmBind(uint32_t handle) {
    VmCtx &c = vm[handle - 1];
    const uint64_t now = ++hwTick;
    if (c.hw) {
        hwv[c.hw - kFirstUserVmid].lastUse = now;
        return c.hw;
    }
    int pick = -1;
    for (int spin = 0; pick < 0; spin++) {
        const uint64_t done = gpuRetiredLocked();
        uint64_t oldest = ~0ull;
        for (uint32_t i = 0; i < kNumUserVmids; i++) {
            if (!hwv[i].ctx) {
                pick = static_cast<int>(i);
                break;
            }
            if (hwv[i].lastSeq <= done && hwv[i].lastUse < oldest) {
                oldest = hwv[i].lastUse;
                pick = static_cast<int>(i);
            }
        }
        if (pick >= 0)
            break;
        if (spin > 40000)
            return 0;
        IODelay(50);
    }
    HwVmid &h = hwv[pick];
    if (h.ctx)
        vm[h.ctx - 1].hw = 0;
    h.ctx = handle;
    h.binding++;
    h.lastSeq = 0;
    h.lastUse = now;
    const uint32_t vmid = kFirstUserVmid + static_cast<uint32_t>(pick);
    c.hw = vmid;
    wreg(kRegCtx0BaseLo + 2 * vmid, static_cast<uint32_t>(c.phys | 3));
    wreg(kRegCtx0BaseLo + 2 * vmid + 1, static_cast<uint32_t>(c.phys >> 32));
    wreg(kRegCtx0Cntl + vmid, 0x01fffe07);
    wreg(kRegCtx0StartLo + 2 * vmid, 0);
    wreg(kRegCtx0StartLo + 2 * vmid + 1, 0);
    wreg(kRegCtx0EndLo + 2 * vmid, 0xffffffff);
    wreg(kRegCtx0EndLo + 2 * vmid + 1, 0xf);
    if (!vmFlushTlb(vmid))
        return 0;
    return vmid;
}

// A timeout never licenses teardown: callers retain all resources until this succeeds.
bool PhxBringup::vmidFree(uint32_t handle, uint64_t lastSeq) {
    IOLockLock(gpuLock);
    if (isStopped() || !vmHealthy() || gpuRetiredLocked() < lastSeq) {
        IOLockUnlock(gpuLock);
        return false;
    }
    if (!vmCtx(handle)) {
        IOLockUnlock(gpuLock);
        return true;
    }
    VmCtx &c = vm[handle - 1];
    for (uint32_t k = 0; k < kPtChunks && c.chunk[k] && k * kPtChunkPages < c.used; k++) {
        const uint32_t n = c.used - k * kPtChunkPages < kPtChunkPages ? c.used - k * kPtChunkPages : kPtChunkPages;
        uint8_t *p = static_cast<uint8_t *>(c.chunk[k]->getBytesNoCopy());
        bzero(p, static_cast<size_t>(n) * 4096);
        for (uint32_t o = 0; o < n * 4096u; o += 64)
            flushLine(p + o);
    }
    if (c.hw) {
        if (!vmFlushTlb(c.hw)) {
            IOLockUnlock(gpuLock);
            return false;
        }
        hwv[c.hw - kFirstUserVmid].ctx = 0;
        c.hw = 0;
    }
    trimTables(c, true);
    c.used = 1;
    c.busy = false;
    IOLockUnlock(gpuLock);
    return true;
}

IOReturn PhxBringup::adoptQueue(const uint64_t in[6]) {
    if (!fbAper || !doorbellMap || !mmio || !fbMcBase || !gpuLock || !hangCall || !vmHealthy())
        return kIOReturnNotReady;
    // in[5] = fence offset | queue index (0 compute, 1 gfx): the fence is 8-byte aligned, so bit 0 is free
    const uint64_t ringOff = in[0], ringDw = in[1], wbOff = in[2], dbByte = in[3], wptr = in[4], fenceOff = in[5] & ~1ull;
    const uint32_t qi = static_cast<uint32_t>(in[5] & 1);
    if (ringDw < 256 || ringDw > 65536 || (ringDw & (ringDw - 1)) || (ringOff & 0xFF) ||
        !phxRangeFits(ringOff, ringDw * 4, fbAperLen) || (wbOff & 7) || !phxRangeFits(wbOff, 32, fbAperLen) || (fenceOff & 7) ||
        !phxRangeFits(fenceOff, 8, fbAperLen) || (dbByte & 7) || !phxRangeFits(dbByte, 8, doorbellMap->getLength()))
        return kIOReturnBadArgument;
    IOLockLock(gpuLock);
    GpuQueue &q = gq[qi];
    uint32_t oldest;
    if (q.ready && phxQueueOldest(q, queueFence(q), oldest)) {
        IOLockUnlock(gpuLock);
        return kIOReturnBusy;
    }
    // Serialize ownership with queue activation. Exact re-adoption is idempotent.
    // Reject a conflict before touching the ring, the fence or the old queue.
    PhxVramRegistry next = vramPlan;
    auto reserve = [&](uint64_t off, uint64_t size, uint64_t oldOff, uint64_t oldSize) {
        if (next.overlaps(off, size))
            return q.ready && off == oldOff && size == oldSize;
        return next.reserve(off, size, 2);
    };
    if (phxRangesOverlap(ringOff, ringDw * 4, wbOff, 32) ||
        phxRangesOverlap(ringOff, ringDw * 4, fenceOff, 8) ||
        phxRangesOverlap(wbOff, 32, fenceOff, 8) ||
        !reserve(ringOff, ringDw * 4, q.ringOff, (uint64_t)q.ringDw * 4) ||
        !reserve(wbOff, 32, q.wbOff, 32) || !reserve(fenceOff, 8, q.fenceOff, 8) ||
        (next.count != vramPlan.count && !publishVram(next))) {
        IOLockUnlock(gpuLock);
        return kIOReturnBusy;
    }
    vramPlan = next;
    bzero(&q, sizeof(q));
    q.gfx = qi == 1;
    q.ringOff = static_cast<uint32_t>(ringOff);
    q.ringDw = static_cast<uint32_t>(ringDw);
    q.wbOff = static_cast<uint32_t>(wbOff);
    q.fenceOff = static_cast<uint32_t>(fenceOff);
    q.dbByte = dbByte;
    q.wptr = q.doneEnd = wptr;
    const uint64_t adoptedSeq = gSeq;
    phxQueueAdoptEpoch(q, adoptedSeq, mach_absolute_time());
    volatile uint32_t *fence = reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + fenceOff);
    fence[0] = static_cast<uint32_t>(adoptedSeq);
    fence[1] = static_cast<uint32_t>(adoptedSeq >> 32);
    hdpFlush();
    q.ready = true;
    IOLockUnlock(gpuLock);
    IOLog("PhxBringup: adopted %s queue ring=+0x%llx (%llu dw) wptr=%llu doorbell=+0x%llx\n",
          qi ? "gfx" : "compute", ringOff, ringDw, wptr, dbByte);
    return kIOReturnSuccess;
}

// PhxAccel (the NullMoth accelerator in its AMD configuration) starts only on a GPU marked as driven; matching is
// re-run so the accelerator personality, refused at boot, is offered the device again.
IOReturn PhxBringup::claimAccel() {
    auto stage = [](SInt32 value, const char *name) {
        __atomic_store_n(&gClaimStage, value, __ATOMIC_RELEASE);
        IOLog("PhxBringup: claim stage %d: %s\n", value, name);
    };
    stage(1, "entered");
    if (!pci || !gpuReady()) {
        stage(8, "not ready (PCI or adopted GPU queue missing)");
        return kIOReturnNotReady;
    }
    stage(2, "GPU ready");
    stage(3, "setProperty nmxgpu-claimed begin");
    if (pci->getProperty("nmxgpu-claimed") != kOSBooleanTrue) {
        if (!pci->setProperty("nmxgpu-claimed", kOSBooleanTrue)) {
            stage(9, "claim property rejected");
            return kIOReturnError;
        }
        __atomic_store_n(&ownsClaim, true, __ATOMIC_RELEASE);
    }
    stage(4, "setProperty nmxgpu-claimed returned");
    stage(5, "pci registerService begin");
    pci->registerService();
    stage(6, "pci registerService returned");
    IOLog("PhxBringup: GPU claimed for PhxAccel, matching requested\n");
    stage(7, "claimAccel returning success");
    return kIOReturnSuccess;
}

// E1's debug/test submit shares the service epoch with E8. The queue-adopt path seeds its fence from gSeq, so a client
// can keep waiting on a sequence it received before the real queue was adopted.
IOReturn PhxBringup::nextMockSequence(uint64_t *seqOut) {
    if (!seqOut || !gpuLock)
        return kIOReturnNotReady;
    IOLockLock(gpuLock);
    if (gq[0].ready || gq[1].ready) {
        IOLockUnlock(gpuLock);
        return kIOReturnNotReady;
    }
    uint64_t seq = 0;
    if (!phxSequenceNext(gSeq, seq)) {
        IOLockUnlock(gpuLock);
        return kIOReturnNoResources;
    }
    *seqOut = seq;
    IOLockUnlock(gpuLock);
    return kIOReturnSuccess;
}

// ABI 2 wrappers: the client path goes through PhxHardwareOps, the native implementations below stay private. The
// backend error code is mapped back to the caller's IOReturn so diagnostics keep kIOReturnNoMemory/kIOReturnVMError.
IOReturn PhxBringup::vmMap(uint32_t vmid, uint64_t va, IOMemoryDescriptor *md, uint64_t off, uint64_t size) {
    if (!md || !vmid || vmid > kMaxCtx)
        return kIOReturnBadArgument;
    if (hardwareOps.vmMapRange) {
        int32_t error = 0;
        if (phxHardwareMapRange(hardwareOps, PhxHardwareBackendKind::Native, static_cast<uint8_t>(vmid),
                                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(md)), off, va, size, 0,
                                &error) == PhxHardwareError::None)
            return kIOReturnSuccess;
        return error ? static_cast<IOReturn>(error) : kIOReturnError;
    }
    return vmMapNative(vmid, va, md, off, size);
}

IOReturn PhxBringup::vmUnmap(uint32_t vmid, uint64_t va, uint64_t size) {
    if (!vmid || vmid > kMaxCtx) return kIOReturnBadArgument;
    if (hardwareOps.vmUnmapRange) {
        int32_t error = 0;
        if (phxHardwareUnmapRange(hardwareOps, PhxHardwareBackendKind::Native, static_cast<uint8_t>(vmid), va, size,
                                  &error) == PhxHardwareError::None)
            return kIOReturnSuccess;
        return error ? static_cast<IOReturn>(error) : kIOReturnError;
    }
    return vmUnmapNative(vmid, va, size);
}

IOReturn PhxBringup::vmMapNative(uint32_t handle, uint64_t va, IOMemoryDescriptor *md, uint64_t off, uint64_t size) {
    if (!md || !size || ((va | off | size) & 4095) ||
        !phxRangeFits(off, size, md->getLength()) || !phxRangeFits(va, size, 1ull << 48))
        return kIOReturnBadArgument;
    IOLockLock(gpuLock);
    if (!vmHealthy() || !vmCtx(handle)) {
        IOLockUnlock(gpuLock);
        return kIOReturnNotReady;
    }
    VmCtx &c = vm[handle - 1];
    IOReturn r = kIOReturnSuccess;
    uint64_t mapped = 0;
    for (; mapped < size; mapped += 4096) {
        IOByteCount segLen = 0;
        const addr64_t pa = md->getPhysicalSegment(off + mapped, &segLen, kIOMemoryMapperNone);
        if (!pa || (pa & ~kPtAddrMask) || segLen < 4096) {
            r = kIOReturnVMError;
            break;
        }
        IOReturn ptError = kIOReturnNoMemory;
        uint64_t *pte = vmPte(c, va + mapped, true, &ptError);
        if (!pte) {
            r = ptError;
            break;
        }
        // Rollback clears only entries installed by this call.
        if (*pte & 1) {
            r = kIOReturnBusy;
            break;
        }
        *pte = pa | kPteSysFlags;
        flushLine(pte);
    }
    if (r != kIOReturnSuccess) {
        OSAddAtomic64(1, &gVmMapFailed);
        // The caller publishes no Map on failure, so no PTE from this attempt may survive.
        for (uint64_t p = 0; p < mapped; p += 4096) {
            uint64_t *pte = vmPte(c, va + p, false);
            if (pte) {
                *pte = 0;
                flushLine(pte);
            }
        }
    }
    if (c.hw && (r == kIOReturnTimeout || !vmFlushTlb(c.hw))) {
        OSAddAtomic64(1, &gVmFlushFailed);
        r = kIOReturnTimeout;
    }
    IOLockUnlock(gpuLock);
    return r;
}

// Keep the root: the inactive VMID can still point at it. A zero page alone
// is not proof of detachment, so only trim pages explicitly retired after TLB flush.
void PhxBringup::trimTables(VmCtx &c, bool retiring) {
    if (retiring) c.spareCount = 0;
    while (c.used > kPtChunkPages) {
        const unsigned k = (c.used - 1) / kPtChunkPages;
        const unsigned first = k * kPtChunkPages;
        if (!retiring) {
            if (c.spareCount < kPtChunkPages) break;
            uint32_t mask = 0;
            for (unsigned i = 0; i < c.spareCount; ++i) {
                uint64_t delta = c.spare[i] - c.chunkPhys[k];
                if (delta < kPtChunkBytes) mask |= 1u << (delta / 4096);
            }
            if (mask != (1u << (c.used - first)) - 1u) break;
            unsigned n = 0;
            for (unsigned i = 0; i < c.spareCount; ++i)
                if (c.spare[i] - c.chunkPhys[k] >= kPtChunkBytes)
                    c.spare[n++] = c.spare[i];
            c.spareCount = n;
        }
        c.used = first;
        c.chunk[k]->release();
        c.chunk[k] = nullptr;
        c.chunkPhys[k] = 0;
        OSAddAtomic64(1, &gPtReturned);
    }
}

// gpuLock is held. Publish detached tables only after the invalidate succeeds.
bool PhxBringup::finishUnmap(VmCtx &c, uint64_t va, uint64_t size) {
    unsigned n = c.spareCount;
    constexpr unsigned capacity = sizeof(c.spare) / sizeof(c.spare[0]);
    constexpr uint64_t span = 1ULL << 21;
    if ((c.used >= 512 || c.used >= c.pages / 2) && n < capacity &&
        (!c.hw || (c.hw >= kFirstUserVmid && c.hw < kFirstUserVmid + kNumUserVmids &&
                   hwv[c.hw - kFirstUserVmid].lastSeq <= gpuRetiredLocked()))) {
        for (uint64_t a = va & ~(span - 1); a < va + size && n < capacity; a += span) {
            uint64_t *dir = ptTable(c, c.phys);
            for (int shift = 39; dir && shift > 21; shift -= 9) {
                const uint64_t e = dir[(a >> shift) & 511];
                dir = (e & 1) ? ptTable(c, e & kPtAddrMask) : nullptr;
            }
            if (!dir) continue;
            uint64_t *link = dir + ((a >> 21) & 511);
            if (!(*link & 1)) continue;
            uint64_t phys = *link & kPtAddrMask;
            uint64_t *leaf = ptTable(c, phys);
            if (!leaf || phys == c.phys) continue;
            unsigned j = 0;
            while (j < 512 && !leaf[j]) ++j;
            if (j != 512) continue;
            *link = 0;
            flushLine(link);
            c.spare[n++] = phys;
        }
    }
    if (c.hw && !vmFlushTlb(c.hw)) return false;
    c.spareCount = n;
    trimTables(c, false);
    return true;
}

IOReturn PhxBringup::vmUnmapNative(uint32_t handle, uint64_t va, uint64_t size) {
    if (!size || ((va | size) & 4095) || !phxRangeFits(va, size, 1ull << 48))
        return kIOReturnBadArgument;
    IOLockLock(gpuLock);
    if (!vmHealthy() || !vmCtx(handle)) {
        IOLockUnlock(gpuLock);
        return kIOReturnNotReady;
    }
    VmCtx &c = vm[handle - 1];
    for (uint64_t p = 0; p < size; p += 4096) {
        uint64_t *pte = vmPte(c, va + p, false);
        if (pte) {
            *pte = 0;
            flushLine(pte);
        }
    }
    const bool flushed = finishUnmap(c, va, size);
    if (!flushed)
        OSAddAtomic64(1, &gVmFlushFailed);
    IOLockUnlock(gpuLock);
    return flushed ? kIOReturnSuccess : kIOReturnTimeout;
}

void PhxBringup::ringPut(GpuQueue &q, uint32_t idx, uint32_t value) {
    const uint64_t slot = (q.wptr + idx) & (q.ringDw - 1);
    *reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + q.ringOff + slot * 4) = value;
}

uint64_t PhxBringup::queueFence(const GpuQueue &q) const {
    const volatile uint32_t *f = reinterpret_cast<const volatile uint32_t *>(fbAper->getVirtualAddress() + q.fenceOff);
    return static_cast<uint64_t>(f[0]) | (static_cast<uint64_t>(f[1]) << 32);
}

// Everything up to the returned sequence has finished: the oldest submission still running on any queue, minus one.
uint64_t PhxBringup::gpuRetired() const {
    IOLockLock(gpuLock);
    const uint64_t r = gpuRetiredLocked();
    IOLockUnlock(gpuLock);
    return r;
}

uint64_t PhxBringup::gpuRetiredLocked() const {
    uint64_t r = gSeq;
    for (const GpuQueue &q : gq) {
        if (!q.ready || q.head == q.tail)
            continue;
        const uint64_t done = queueFence(q);
        uint32_t oldest;
        if (phxQueueOldest(q, done, oldest) && q.fseq[oldest] - 1 < r)
            r = q.fseq[oldest] - 1;
    }
    return r;
}

// ABI 2 facade: queue submission through PhxHardwareOps, with the native path as a fallback. The backend IOReturn is
// preserved so a caller still sees kIOReturnBadArgument/kIOReturnBusy instead of a generic failure.
IOReturn PhxBringup::gpuSubmit(uint32_t handle, bool gfx, const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n,
                               uint64_t *seqOut, uint32_t cid) {
    if (hardwareOps.submitIb) {
        int32_t error = 0;
        if (phxHardwareSubmitIb(hardwareOps, PhxHardwareBackendKind::Native, gfx ? 1 : 0, handle, ibVa, ibDw, n, cid,
                                seqOut, &error) == PhxHardwareError::None)
            return kIOReturnSuccess;
        return error ? static_cast<IOReturn>(error) : kIOReturnError;
    }
    return gpuSubmitNative(handle, gfx, ibVa, ibDw, n, seqOut, cid);
}

IOReturn PhxBringup::gpuSubmitNative(uint32_t handle, bool gfx, const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n, uint64_t *seqOut,
                                uint32_t cid) {
    if (!ibVa || !ibDw || !seqOut || n == 0 || n > PHXN_MAX_IBS)
        return kIOReturnBadArgument;
    for (uint32_t i = 0; i < n; i++)
        if (!ibDw[i] || ibDw[i] > 0xFFFFFu || ibVa[i] > kVaMask || (ibVa[i] & 3))
            return kIOReturnBadArgument;
    if (!gpuLock)
        return kIOReturnNotReady;
    IOLockLock(gpuLock);
    // GPU-02: a submission carries one execution type. Mixed GFX/MEC IBs used to be routed by the first one, so the
    // ABI reported success for work it could not execute as requested.
    GpuQueue *qp = gfx ? &gq[1] : &gq[0];
    if (!vmHealthy() || !qp->ready || !vmCtx(handle)) {
        IOLockUnlock(gpuLock);
        return kIOReturnNotReady;
    }
    GpuQueue &q = *qp;
    // Two dwords are always reserved for a possible PFP_SYNC_ME: vmBind below may perform the first flush of a new
    // context, and the flag is read after it.
    const uint32_t need = n * 4 + 8 + 2;
    if (need + 16 > q.ringDw) {
        IOLockUnlock(gpuLock);
        return kIOReturnBadArgument;
    }
    // Ring space and the 64-entry history: retire finished entries, wait for the oldest one if needed (bounded, ~2 s).
    for (int spin = 0;; spin++) {
        const uint64_t done = queueFence(q);
        while (q.head != q.tail && q.fseq[q.head & 63] <= done) {
            q.doneEnd = q.fend[q.head & 63];
            q.head++;
        }
        if (q.tail - q.head < 63 && q.wptr + need - q.doneEnd <= q.ringDw - 16)
            break;
        if (spin > 40000) {
            IOLockUnlock(gpuLock);
            return kIOReturnBusy;
        }
        // ABI 2: wait on the oldest pending fence of this queue; the next iteration re-checks ring space.
        if (q.head != q.tail && hardwareOps.fenceWaitRange) {
            int32_t fenceError = 0;
            (void)phxHardwareFenceWait(hardwareOps, PhxHardwareBackendKind::Native, q.gfx ? 1 : 0,
                                       q.fseq[q.head & 63], 50000, &fenceError);
        } else {
            IODelay(50);
        }
    }
    const bool wasIdle = q.head == q.tail;
    const uint32_t vmid = vmBind(handle);
    if (!vmid) {
        const IOReturn result = vmHealthy() ? kIOReturnBusy : kIOReturnTimeout;
        IOLockUnlock(gpuLock);
        return result;
    }
    const bool syncPfp = q.gfx && tlbFlushed;
    uint32_t k = 0;
    if (syncPfp) {
        ringPut(q, k++, 0xC0004200);   // PKT3_PFP_SYNC_ME, count 0 (sid.h: PKT3_PFP_SYNC_ME = 0x42)
        ringPut(q, k++, 0);
        tlbFlushed = false;
        OSAddAtomic64(1, &gPfpSyncCount);
    }
    for (uint32_t i = 0; i < n; i++) {
        ringPut(q, k++, 0xC0023F00);                               // INDIRECT_BUFFER
        // the CP wants the canonical (sign-extended) address: an upper-half IB (bit 47, where RADV puts them) with a
        // bare 16-bit high word silently wedges the queue
        const uint64_t cva = (ibVa[i] & (1ull << 47)) ? (ibVa[i] | 0xFFFF000000000000ull) : ibVa[i];
        ringPut(q, k++, static_cast<uint32_t>(cva) & ~3u);
        ringPut(q, k++, static_cast<uint32_t>(cva >> 32));
        // size | VMID, plus VALID on compute (gfx_v11_0_ring_emit_ib_compute; the gfx variant has no VALID bit)
        ringPut(q, k++, ibDw[i] | (q.gfx ? 0u : (1u << 23)) | (vmid << 24));
    }
    uint64_t seq = 0;
    if (!phxSequenceNext(gSeq, seq)) {
        IOLockUnlock(gpuLock);
        return kIOReturnNoResources;
    }
    hwv[vmid - kFirstUserVmid].lastSeq = seq;
    const uint64_t fenceMc = fbMcBase + q.fenceOff;
    ringPut(q, k++, 0xC0064900);                                   // RELEASE_MEM, as gfx_v11_0_ring_emit_fence
    ringPut(q, k++, 0x06603514);                                   // GCR SEQ|GL2_WB|GLM_INV|GLM_WB, CP 3, CACHE_FLUSH_AND_INV_TS, idx 5
    ringPut(q, k++, 0x40000000);                                   // DATA_SEL 2 (64-bit), no interrupt
    ringPut(q, k++, static_cast<uint32_t>(fenceMc));
    ringPut(q, k++, static_cast<uint32_t>(fenceMc >> 32));
    ringPut(q, k++, static_cast<uint32_t>(seq));
    ringPut(q, k++, static_cast<uint32_t>(seq >> 32));
    ringPut(q, k++, 0);
    q.wptr += k;
    q.fseq[q.tail & 63] = seq;
    q.fend[q.tail & 63] = q.wptr;
    q.fvmid[q.tail & 63] = vmid;
    q.fbinding[q.tail & 63] = hwv[vmid - kFirstUserVmid].binding;
    q.tail = q.tail + 1;
    phxQueueStartTracking(q, wasIdle, queueFence(q), mach_absolute_time());
    {
        PhxSubmitRec &h = gSubmitHist[gSubmitHistIdx++ % kSubmitHistN];
        h.seq = seq;
        h.va = ibVa[0];
        h.fence = fenceMc;
        h.cid = cid;
        h.vmid = vmid;
        h.binding = hwv[vmid - kFirstUserVmid].binding;
        h.gfx = q.gfx ? 1 : 0;
    }
    // BAR0 is write-combined: drain the WC buffers so the packets are in VRAM before the CP is told about them
    __asm__ __volatile__("sfence" ::: "memory");
    (void)*reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + q.ringOff);
    hdpFlush();
    volatile uint32_t *wb = reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + q.wbOff + 16);
    wb[0] = static_cast<uint32_t>(q.wptr);
    wb[1] = static_cast<uint32_t>(q.wptr >> 32);
    __asm__ __volatile__("sfence" ::: "memory");
    (void)wb[0];
    hdpFlush();
    __asm__ __volatile__("mfence" ::: "memory");
    *reinterpret_cast<volatile uint64_t *>(doorbellMap->getVirtualAddress() + q.dbByte) = q.wptr;
    IOLockUnlock(gpuLock);
    *seqOut = seq;
    return kIOReturnSuccess;
}

// Every 500 ms: a queue with unfinished work whose fence has not moved for debug.phx_hang_ms has the waves of its oldest
// unfinished submission killed, the CP then finishes that submission as if it had ended and the queue moves on.
void PhxBringup::hangTick(thread_call_param_t self, thread_call_param_t) {
    PhxBringup *me = static_cast<PhxBringup *>(self);
    if (__atomic_load_n(&me->hangStop, __ATOMIC_ACQUIRE)) return;
    if (me->isSleeping) return;
    me->hangCheck();
    me->reapClients();
    if (__atomic_load_n(&me->hangStop, __ATOMIC_ACQUIRE))
        return;
    uint64_t d;
    clock_interval_to_deadline(500, kMillisecondScale, &d);
    thread_call_enter_delayed(me->hangCall, d);
}

void PhxBringup::hangRegsLocked(const char *tag) {
    if (!gq[0].ready || !gq[1].ready) return;
    if (gHangRegsLen >= (int)sizeof gHangRegs - 400)
        return;
    const int n = snprintf(gHangRegs + gHangRegsLen, sizeof gHangRegs - (size_t)gHangRegsLen,
        "%s ts=%llu grbm=0x%08x grbm2=0x%08x se0=0x%08x cp_stat=0x%08x cp_busy=0x%08x "
        "stalled1=0x%08x stalled2=0x%08x stalled3=0x%08x pfp_hdr=0x%08x me_hdr=0x%08x rb_rptr=0x%08x "
        "hqd_active=%u hqd_vmid=%u hqd_rptr=0x%08x csmd_rptr=0x%08x wptr=0x%08x wptr_hi=0x%08x "
        "hqd_cntl=0x%08x hqd_status0=0x%08x gcvm_fault=0x%08x fault_addr=0x%08x%08x "
        "utcl1=0x%08x/0x%08x/0x%08x ib1_0=0x%08x%08x/%u ib1_1=0x%08x%08x/%u inv17=0x%08x/0x%08x\n",
        tag, (unsigned long long)mach_absolute_time(),
        rreg(kRegGrbmStatus), rreg(kRegGrbmStatus2), rreg(kRegGrbmStatusSe0),
        rreg(kRegCpStat), rreg(kRegCpBusyStat),
        rreg(kRegCpStalled1), rreg(kRegCpStalled2), rreg(kRegCpStalled3),
        rreg(kRegCpPfpHeader), rreg(kRegCpMeHeader), rreg(kRegCpRbRptr),
        rreg(kRegGfxHqdActive), rreg(kRegGfxHqdVmid), rreg(kRegGfxHqdRptr),
        rreg(kRegGfxHqdCsmdRptr), rreg(kRegGfxHqdWptr), rreg(kRegGfxHqdWptrHi),
        rreg(kRegGfxHqdCntl), rreg(kRegGfxHqdStatus0), rreg(kRegGcvmFaultStatus),
        rreg(kRegGcvmFaultAddrHi), rreg(kRegGcvmFaultAddrLo),
        rreg(kRegCpfUtcl1Status), rreg(kRegCpcUtcl1Status), rreg(kRegCpgUtcl1Status),
        rreg(kRegCpIb1BaseLo0 + 1), rreg(kRegCpIb1BaseLo0), rreg(kRegCpIb1BaseLo0 + 2),
        rreg(kRegCpIb1BaseLo1 + 1), rreg(kRegCpIb1BaseLo1), rreg(kRegCpIb1BaseLo1 + 2),
        rreg(kRegInvEng17Req), rreg(kRegInvEng17Ack));
    if (n > 0)
        gHangRegsLen += n < (int)sizeof gHangRegs - gHangRegsLen ? n : (int)sizeof gHangRegs - gHangRegsLen - 1;
}

// Reads the page-table entry for every VA that a recent submission or the ge_rings preamble referred to. A present
// PTE whose physical page was already released is the lifetime defect this dump exists to prove.
void PhxBringup::hangPtesLocked() {
    if (gHangRegsLen >= (int)sizeof gHangRegs - 400)
        return;
    for (int i = 0; i < kSubmitHistN; i++) {
        const PhxSubmitRec &h = gSubmitHist[(gSubmitHistIdx + (uint32_t)i) % kSubmitHistN];
        if (!h.seq || h.vmid < kFirstUserVmid || h.vmid >= kFirstUserVmid + kNumUserVmids)
            continue;
        const HwVmid &hw = hwv[h.vmid - kFirstUserVmid];
        if (!hw.ctx || hw.ctx > kMaxCtx)
            continue;
        VmCtx &c = vm[hw.ctx - 1];
        if (!c.busy || c.hw != h.vmid)
            continue;
        const uint64_t *pte = vmPte(c, h.va, false);
        const uint64_t v = pte ? *pte : 0;
        const int n = snprintf(gHangRegs + gHangRegsLen, sizeof gHangRegs - (size_t)gHangRegsLen,
                               "pte seq=%llu vmid=%u va=0x%llx -> 0x%llx%s\n",
                               (unsigned long long)h.seq, h.vmid, (unsigned long long)h.va,
                               (unsigned long long)v, (v & 1) ? "" : " NOT-PRESENT");
        if (n > 0) gHangRegsLen += n < (int)sizeof gHangRegs - gHangRegsLen ? n : (int)sizeof gHangRegs - gHangRegsLen - 1;
    }
    {
        // The gfx HQD reports VMID 0 (CP_GFX_HQD_VMID), while every client page table is 8..15. If VMID 0 points at
        // its own table, the CP resolves the IB through a table that was never filled, which stops ME on the first
        // INDIRECT_BUFFER with no fault and no progress. Print PT0 next to every client base to compare.
        const uint64_t pt0 = ((uint64_t)rreg(kRegCtx0BaseLo + 1) << 32) | (rreg(kRegCtx0BaseLo) & ~3ull);
        const int k = snprintf(gHangRegs + gHangRegsLen, sizeof gHangRegs - (size_t)gHangRegsLen,
                               "pt0=0x%llx (GCVM_CONTEXT0 base)\n", (unsigned long long)pt0);
        if (k > 0) gHangRegsLen += k < (int)sizeof gHangRegs - gHangRegsLen ? k : (int)sizeof gHangRegs - gHangRegsLen - 1;
        const int hqdVmid = (int)(rreg(kRegGfxHqdVmid) & 0xF);
        const int walkHeader = snprintf(gHangRegs + gHangRegsLen, sizeof gHangRegs - (size_t)gHangRegsLen,
                                        "pt0-owner hqd-vmid=%d\n", hqdVmid);
        if (walkHeader > 0) gHangRegsLen += walkHeader < (int)sizeof gHangRegs - gHangRegsLen ? walkHeader : (int)sizeof gHangRegs - gHangRegsLen - 1;
        const PhxSubmitRec *target = nullptr;
        for (int i = 0; i < kSubmitHistN; i++) {
            const PhxSubmitRec &h = gSubmitHist[(gSubmitHistIdx + (uint32_t)i) % kSubmitHistN];
            if (hqdVmid == 0 && h.seq == gHangSeq && h.gfx && h.vmid >= kFirstUserVmid &&
                h.vmid < kFirstUserVmid + kNumUserVmids) {
                target = &h;
                break;
            }
        }
        if (target) {
            const int slot = (int)(target->seq % kIbSnapSlots);
            if (gIbSeq[slot] == target->seq && gIbVa[slot] == target->va && gIbDw[slot])
                hangPt0Range(pt0, target->va, (uint64_t)gIbDw[slot] * sizeof(uint32_t), "stuck-submit-ib");
            if (gIbSeq[slot] == target->seq) {
                for (uint32_t i = 0; i < gIbNestedCount[slot]; i++) {
                    const uint64_t nestedVa = gIbNestedVa[slot][i];
                    const uint32_t nestedDw = gIbNestedDw[slot][i];
                    hangPt0Range(pt0, nestedVa, (uint64_t)nestedDw * sizeof(uint32_t), "stuck-nested-ib");
                }
                for (uint32_t i = 0; i < gIbNestedCount[slot]; i++) {
                    for (uint32_t v = 0; v < kNumUserVmids; v++) {
                        const HwVmid &hw = hwv[v];
                        if (!hw.ctx || hw.ctx > kMaxCtx) continue;
                        VmCtx &c = vm[hw.ctx - 1];
                        if (!c.busy) continue;
                        const uint64_t *pte = vmPte(c, gIbNestedVa[slot][i], false);
                        const uint64_t pteValue = pte ? *pte : 0;
                        const int n = snprintf(gHangRegs + gHangRegsLen, sizeof gHangRegs - (size_t)gHangRegsLen,
                                               "pte nested[%u] seq=%llu vmid=%u va=0x%llx -> 0x%llx%s\n", i,
                                               (unsigned long long)target->seq, kFirstUserVmid + v,
                                               (unsigned long long)gIbNestedVa[slot][i], (unsigned long long)pteValue,
                                               (pteValue & 1) ? "" : " NOT-PRESENT");
                        if (n > 0) gHangRegsLen += n < (int)sizeof gHangRegs - gHangRegsLen ? n : (int)sizeof gHangRegs - gHangRegsLen - 1;
                    }
                }
            }
        } else if (hqdVmid != 0) {
            const int n = snprintf(gHangRegs + gHangRegsLen, sizeof gHangRegs - (size_t)gHangRegsLen,
                                   "pt0-walk skipped: gfx HQD VMID is %d, not 0\n", hqdVmid);
            if (n > 0) gHangRegsLen += n < (int)sizeof gHangRegs - gHangRegsLen ? n : (int)sizeof gHangRegs - gHangRegsLen - 1;
        } else {
            const int n = snprintf(gHangRegs + gHangRegsLen, sizeof gHangRegs - (size_t)gHangRegsLen,
                                   "pt0-walk skipped: no matching gfx submit for hang seq=%llu\n", (unsigned long long)gHangSeq);
            if (n > 0) gHangRegsLen += n < (int)sizeof gHangRegs - gHangRegsLen ? n : (int)sizeof gHangRegs - gHangRegsLen - 1;
        }
        for (uint32_t i = 0; i < kNumUserVmids; i++) {
            const HwVmid &hw = hwv[i];
            if (!hw.ctx || hw.ctx > kMaxCtx)
                continue;
            VmCtx &c = vm[hw.ctx - 1];
            if (!c.busy)
                continue;
            const int m = snprintf(gHangRegs + gHangRegsLen, sizeof gHangRegs - (size_t)gHangRegsLen,
                                   "pt vmid=%u base=0x%llx\n", kFirstUserVmid + i, (unsigned long long)c.phys);
            if (m > 0) gHangRegsLen += m < (int)sizeof gHangRegs - gHangRegsLen ? m : (int)sizeof gHangRegs - gHangRegsLen - 1;
        }
    }
    const uint64_t fault = ((uint64_t)rreg(kRegGcvmFaultAddrHi) << 32) | rreg(kRegGcvmFaultAddrLo);
    if (fault) {
        for (uint32_t i = 0; i < kNumUserVmids; i++) {
            const HwVmid &hw = hwv[i];
            if (!hw.ctx || hw.ctx > kMaxCtx)
                continue;
            VmCtx &c = vm[hw.ctx - 1];
            if (!c.busy)
                continue;
            const uint64_t *pte = vmPte(c, fault << 12, false);
            const uint64_t v = pte ? *pte : 0;
            const int k = snprintf(gHangRegs + gHangRegsLen, sizeof gHangRegs - (size_t)gHangRegsLen,
                                   "pte fault vmid=%u va=0x%llx -> 0x%llx%s\n", kFirstUserVmid + i,
                                   (unsigned long long)(fault << 12), (unsigned long long)v,
                                   (v & 1) ? "" : " NOT-PRESENT");
            if (k > 0) gHangRegsLen += k < (int)sizeof gHangRegs - gHangRegsLen ? k : (int)sizeof gHangRegs - gHangRegsLen - 1;
        }
    }
    if (gLastAttrRingVa) {
        for (uint32_t i = 0; i < kNumUserVmids; i++) {
            const HwVmid &hw = hwv[i];
            if (!hw.ctx || hw.ctx > kMaxCtx)
                continue;
            VmCtx &c = vm[hw.ctx - 1];
            if (!c.busy)
                continue;
            const uint64_t *pte = vmPte(c, gLastAttrRingVa, false);
            const uint64_t v = pte ? *pte : 0;
            const int n = snprintf(gHangRegs + gHangRegsLen, sizeof gHangRegs - (size_t)gHangRegsLen,
                                   "pte attr vmid=%u va=0x%llx -> 0x%llx%s\n", kFirstUserVmid + i,
                                   (unsigned long long)gLastAttrRingVa, (unsigned long long)v,
                                   (v & 1) ? "" : " NOT-PRESENT");
            if (n > 0) gHangRegsLen += n < (int)sizeof gHangRegs - gHangRegsLen ? n : (int)sizeof gHangRegs - gHangRegsLen - 1;
        }
    }
}

void PhxBringup::hangCheck() {
    const int limitMs = gHangMs;
    if (limitMs <= 0 || !mmio || !gpuLock)
        return;
    uint64_t limit;
    nanoseconds_to_absolutetime(static_cast<uint64_t>(limitMs) * 1000000ull, &limit);
    IOLockLock(gpuLock);
    const uint64_t now = mach_absolute_time();
    // lastDone is the last watchdog sample, not the current fence. Even
    // completed work can look pending after the GPU has gone idle. Poll
    // fence memory only; reserve GC register reads for hang recovery.
    for (GpuQueue &q : gq) {
        if (!phxQueueNeedsPoll(q))
            continue;
        const uint64_t done = queueFence(q);
        if (phxQueueTakeLateSample(q, done)) hangRegsLocked("late");
        uint32_t oldest = 0;
        const PhxHangAction action = phxQueueHangAction(q, done, now, limit, oldest);
        if (action == PhxHangAction::None)
            continue;
        gHangSeq = q.fseq[oldest];
        {
            const int sn = snprintf(gQueueSnap, sizeof gQueueSnap,
                "q=%s done=%llu wptr=%llu head=%u tail=%u oldestSlot=%u fseq=%llu fend=%llu killed=%llu all=%d\n",
                q.gfx ? "gfx" : "compute", (unsigned long long)done, (unsigned long long)q.wptr,
                q.head, q.tail, oldest, (unsigned long long)q.fseq[oldest],
                (unsigned long long)q.fend[oldest], (unsigned long long)q.killedSeq, q.killedAll ? 1 : 0);
            if (sn > 0) gQueueSnapLen = sn < (int)sizeof gQueueSnap ? sn : (int)sizeof gQueueSnap - 1;
        }
        const uint32_t vmid = q.fvmid[oldest];
        if (vmid < kFirstUserVmid || vmid >= kFirstUserVmid + kNumUserVmids)
            continue;
        const HwVmid &h = hwv[vmid - kFirstUserVmid];
        // The GPU can finish during the check; VMID ownership cannot change until after killWaves.
        if (!phxQueueKillValid(q, oldest, queueFence(q), h.ctx, h.binding) ||
            h.ctx > kMaxCtx || !vm[h.ctx - 1].busy || vm[h.ctx - 1].hw != vmid)
            continue;
        if (action == PhxHangAction::Vmid) {
            gLastHangTs = now;
            gHangRegsLen = 0;
            snapshotTraceAtHang();
            snapshotIbTreeAtHang();
            phxTrace(TR_HANG, q.gfx ? 1 : 2, vmid, oldest, done, q.fseq[oldest], 1);
            hangRegsLocked("before");
            hangPtesLocked();
            killWaves(vmid, false);
            q.killedSeq = q.fseq[oldest];
            q.killedAll = false;
            q.lastProgress = now;
            phxTrace(TR_HANG, q.gfx ? 1 : 2, vmid, oldest, queueFence(q), q.fseq[oldest], 2);
            hangRegsLocked("after");
            q.lateSampleSeq = q.fseq[oldest];
            IOLog("PhxBringup: %s queue stuck %d ms at seq %llu: killed the waves of VMID %u\n", q.gfx ? "gfx" : "compute",
                  limitMs, static_cast<unsigned long long>(q.fseq[oldest]), q.fvmid[oldest]);
        } else {
            gLastHangTs = now;
            phxTrace(TR_HANG, q.gfx ? 1 : 2, 0, oldest, done, q.fseq[oldest], 3);
            snapshotTraceAtHang();
            snapshotIbTreeAtHang();
            hangRegsLocked("all-before");
            killWaves(0, true);
            q.killedAll = true;
            phxTrace(TR_HANG, q.gfx ? 1 : 2, 0, oldest, queueFence(q), q.fseq[oldest], 4);
            hangRegsLocked("all-after");
            q.lateSampleSeq = q.fseq[oldest];
            IOLog("PhxBringup: %s queue still stuck at seq %llu: killed every wave\n", q.gfx ? "gfx" : "compute",
                  static_cast<unsigned long long>(q.fseq[oldest]));
        }
    }
    IOLockUnlock(gpuLock);
}

// gfx_v11_0_ring_soft_recovery: SQ_CMD kill (CMD 3) broadcast (MODE 1), limited to one VMID unless `all`, inside RLC
// safe mode
void PhxBringup::killWaves(uint32_t vmid, bool all) {
    wreg(kRegRlcSafeMode, 0x3);                        // CMD | MESSAGE 1: enter
    for (int i = 0; i < 1000 && (rreg(kRegRlcSafeMode) & 1); i++)
        IODelay(1);
    wreg(kRegSqCmd, 0x13u | (all ? 0u : (0x80u | (vmid & 0xfu) << 28)));
    wreg(kRegRlcSafeMode, 0x1);                        // CMD, MESSAGE 0: exit
    OSIncrementAtomic(&gHangKills);
}

IOReturn PhxBringup::doorbellWrite(uint64_t byteOff, uint64_t value) {
    if (!doorbellMap)
        return kIOReturnNotReady;
    if ((byteOff & 7) || !phxRangeFits(byteOff, 8, doorbellMap->getLength()))
        return kIOReturnBadArgument;
    *reinterpret_cast<volatile uint64_t *>(doorbellMap->getVirtualAddress() + byteOff) = value;
    return kIOReturnSuccess;
}

IOReturn PhxBringup::vramWrite(uint32_t byteOff, uint32_t value) {
    if (!fbAper)
        return kIOReturnNotReady;
    if ((byteOff & 3) || static_cast<uint64_t>(byteOff) + 4 > fbAperLen)
        return kIOReturnBadArgument;
    *reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + byteOff) = value;
    __asm__ __volatile__("sfence" ::: "memory");
    return kIOReturnSuccess;
}

// psp_wait_for(C2PMSG_64, MBOX_TOS_RESP_FLAG, MBOX_TOS_RESP_MASK): response flag set and status 0.
bool PhxBringup::pspWaitTos(uint32_t timeoutMs) const {
    for (uint32_t i = 0; i < timeoutMs * 10; i++) {
        if ((rreg(PHX_PSP_C2PMSG_64) & PHX_MBOX_TOS_MASK) == PHX_MBOX_TOS_READY)
            return true;
        IODelay(100);
    }
    return false;
}

// Debug selector 101: create / destroy the PSP 13.0.4 KM ring the way Linux psp_v13_0_ring_create / _stop and
// Cobalt64 psp_v14_0.cpp do. The ring lives in VRAM at carveOffset; the CPU writes it through the BAR0
// framebuffer aperture, which is MMIO above system RAM — so the PSP sees the bytes and the macOS heap is never
// touched. The MC address handed to the PSP is fbMcBase + carveOffset.
IOReturn PhxBringup::pspRing(uint32_t op, uint64_t carveOffset, uint64_t out[4]) {
    if (!mmio || !fbAper || !fbMcBase)
        return kIOReturnNotReady;
    IOReturn r = kIOReturnSuccess;
    IOLockLock(smuLock);
    if (op == 1) {
        if (ringMc) {
            r = kIOReturnExclusiveAccess;   // a ring is already live; destroy it first
        } else if ((carveOffset & 0xFFF) || !phxRangeFits(carveOffset, PHX_PSP_FENCE_REL + 0x1000, PHX_VRAM_TMR_OFF) ||
                   PHX_VRAM_FWBUF_OFF + PHX_VRAM_FWBUF_SIZE > fbAperLen) {
            r = kIOReturnBadArgument;        // ring+cmd+fence must sit below the TMR; fw_buf must fit the aperture
        } else {
            volatile uint32_t *ring = reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + carveOffset);
            uint32_t nonzero = 0;
            for (uint32_t i = 0; i < PHX_PSP_RING_BUF_SIZE / 4; i++)
                nonzero |= ring[i];
            out[2] = nonzero == 0;           // report whether the VRAM region was already clear (informational)
            for (uint32_t i = 0; i < PHX_PSP_RING_BUF_SIZE / 4; i++)
                ring[i] = 0;                 // zero the ring buffer (Linux memsets ring_mem; safe via BAR0)
            if (!pspWaitTos(2000)) {
                r = kIOReturnNotReady;       // SOS not ready to accept the ring
            } else {
                ringMc = fbMcBase + carveOffset;
                wreg(PHX_PSP_C2PMSG_69, static_cast<uint32_t>(ringMc));
                wreg(PHX_PSP_C2PMSG_70, static_cast<uint32_t>(ringMc >> 32));
                wreg(PHX_PSP_C2PMSG_71, PHX_PSP_RING_SIZE);
                wreg(PHX_PSP_C2PMSG_64, PHX_PSP_RING_TYPE_KM << 16);
                IOSleep(20);
                if (!pspWaitTos(2000)) {
                    r = kIOReturnTimeout;    // raw C2PMSG_64 (with PSP status in bits 15:0) returned in out[0]
                    ringMc = 0;              // not established: allow destroy + retry
                } else {
                    // Ring is live. Lay the GPCOM command + fence buffers just above it and zero them,
                    // then reset the doorbell so wptr agrees with our slot 0 (Linux psp_v13_0_ring_create).
                    ringOff = carveOffset;
                    cmdOff = carveOffset + PHX_PSP_CMD_REL;
                    fenceOff = carveOffset + PHX_PSP_FENCE_REL;
                    cmdMc = fbMcBase + cmdOff;
                    fenceMc = fbMcBase + fenceOff;
                    fenceCounter = 0;
                    tmrOff = PHX_VRAM_TMR_OFF;
                    tmrMc = fbMcBase + tmrOff;
                    tmrSize = 0;
                    tmrSetUp = false;
                    fwBufOff = PHX_VRAM_FWBUF_OFF;
                    fwBufMc = fbMcBase + fwBufOff;
                    fwBufSize = PHX_VRAM_FWBUF_SIZE;
                    volatile uint32_t *cmd = reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + cmdOff);
                    volatile uint32_t *fen = reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + fenceOff);
                    for (uint32_t i = 0; i < 0x1000 / 4; i++) {
                        cmd[i] = 0;
                        fen[i] = 0;
                    }
                    wreg(PHX_PSP_C2PMSG_67, 0);
                }
            }
        }
    } else if (op == 2) {
        wreg(PHX_PSP_C2PMSG_64, PHX_GFX_CTRL_CMD_ID_DESTROY_RINGS);
        IOSleep(20);
        if (!pspWaitTos(2000))
            r = kIOReturnTimeout;
        clearRing();
    } else if (op != 3) {
        r = kIOReturnBadArgument;
    }
    out[0] = rreg(PHX_PSP_C2PMSG_64);
    out[1] = ringMc;
    out[3] = rreg(PHX_PSP_C2PMSG_67);
    IOLockUnlock(smuLock);
    return r;
}

// Core GPCOM submit (caller holds smuLock and a ring exists): write a prepared command — cmd_id plus up to
// nWords union dwords at +28 — into the VRAM command buffer, ring the doorbell, wait for the PSP's fence and
// read the response. Ports Linux psp_cmd_submit_buf / Cobalt64 psp_ring_cmd_submit.
IOReturn PhxBringup::pspRunCmd(uint32_t cmdId, const uint32_t *unionWords, uint32_t nWords, uint64_t out[4]) {
    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(fbAper->getVirtualAddress());
    volatile uint32_t *cmd = reinterpret_cast<volatile uint32_t *>(base + cmdOff);
    volatile uint32_t *fen = reinterpret_cast<volatile uint32_t *>(base + fenceOff);

    // Command buffer: zero it, set cmd_id (buf_size/buf_version stay 0, as upstream does), then the union.
    for (uint32_t i = 0; i < PHX_PSP_CMD_BUF_SIZE / 4; i++)
        cmd[i] = 0;
    cmd[PHX_PSP_CMD_HDR_CMD_ID_OFFSET / 4] = cmdId;
    for (uint32_t i = 0; i < nWords && i < 14; i++)
        cmd[PHX_PSP_GFX_CMD_UNION_OFFSET / 4 + i] = unionWords[i];

    uint32_t fence = ++fenceCounter;
    fen[0] = 0;

    // Ring frame at the slot the current wptr points to.
    uint32_t wptr = rreg(PHX_PSP_C2PMSG_67);
    const uint32_t ringSizeDw = PHX_PSP_RING_SIZE / 4;         // 1024
    const uint32_t frameSizeDw = PHX_PSP_GFX_FRAME_SIZE / 4;   // 16
    uint32_t slot = (wptr % ringSizeDw == 0) ? 0 : wptr / frameSizeDw;
    if (slot >= PHX_PSP_RING_SIZE / PHX_PSP_GFX_FRAME_SIZE)
        return kIOReturnInternalError;
    PhxGfxRbFrame frame;
    bzero(&frame, sizeof(frame));
    frame.cmd_buf_addr_lo = static_cast<uint32_t>(cmdMc);
    frame.cmd_buf_addr_hi = static_cast<uint32_t>(cmdMc >> 32);
    frame.fence_addr_lo = static_cast<uint32_t>(fenceMc);
    frame.fence_addr_hi = static_cast<uint32_t>(fenceMc >> 32);
    frame.fence_value = fence;
    volatile uint32_t *slotp =
        reinterpret_cast<volatile uint32_t *>(base + ringOff + static_cast<uint64_t>(slot) * PHX_PSP_GFX_FRAME_SIZE);
    const uint32_t *src = reinterpret_cast<const uint32_t *>(&frame);
    for (uint32_t i = 0; i < PHX_PSP_GFX_FRAME_SIZE / 4; i++)
        slotp[i] = src[i];

    // Drain CPU write buffers, flush the host data path, then ring the doorbell.
    __asm__ __volatile__("sfence" ::: "memory");
    hdpFlush();
    wptr = (wptr + frameSizeDw) % ringSizeDw;
    wreg(PHX_PSP_C2PMSG_67, wptr);

    // Wait for the PSP to write the fence value into VRAM (BAR0 read bypasses the CPU cache).
    uint32_t observed = 0, us = 0;
    const uint32_t budgetUs = 5000000;
    while (us < budgetUs) {
        observed = fen[0];
        if (observed == fence)
            break;
        IOSleep(1);
        us += 1000;
    }
    uint32_t status = cmd[PHX_PSP_GFX_RESP_OFFSET / 4];
    // Always succeed at the transport level so IOKit delivers the outputs; the PSP result is in out[].
    // out[1] = elapsed us (≈budget on a fence timeout), so userspace distinguishes timeout from a status code.
    out[0] = (observed == fence) ? status : 0xFFFFFFFFu;  // 0xFFFFFFFF = fence never arrived
    out[1] = us;
    out[2] = cmd[(PHX_PSP_GFX_RESP_OFFSET + 8) / 4];   // resp.fw_addr_lo / session_id
    out[3] = cmd[(PHX_PSP_GFX_RESP_OFFSET + 12) / 4];  // resp.fw_addr_hi
    return kIOReturnSuccess;
}

// Selector 103: no-payload query command (FB_FW_RESERV_ADDR/EXT only) — validates the ring without touching GPU power.
IOReturn PhxBringup::pspSubmit(uint32_t cmdId, uint64_t out[4]) {
    if (!mmio || !fbAper)
        return kIOReturnNotReady;
    if (cmdId != PHX_PSP_GFX_CMD_FB_FW_RESERV_ADDR && cmdId != PHX_PSP_GFX_CMD_FB_FW_RESERV_EXT_ADDR)
        return kIOReturnNotPermitted;
    IOLockLock(smuLock);
    IOReturn r = ringMc ? pspRunCmd(cmdId, nullptr, 0, out) : kIOReturnNotReady;
    IOLockUnlock(smuLock);
    return r;
}

// Selector 104: stage a chunk of firmware bytes into the VRAM fw_buf through BAR0 (no submit).
IOReturn PhxBringup::fwStage(uint32_t dstOffset, const void *bytes, uint32_t len) {
    if (!fbAper || !fwBufSize)
        return kIOReturnNotReady;
    if ((dstOffset & 3) || static_cast<uint64_t>(dstOffset) + len > fwBufSize)
        return kIOReturnBadArgument;
    IOLockLock(smuLock);
    volatile uint8_t *dst = reinterpret_cast<volatile uint8_t *>(fbAper->getVirtualAddress() + fwBufOff + dstOffset);
    const uint8_t *s = static_cast<const uint8_t *>(bytes);
    uint32_t i = 0;
    for (; i + 4 <= len; i += 4) {
        uint32_t v;
        memcpy(&v, s + i, 4);
        *reinterpret_cast<volatile uint32_t *>(dst + i) = v;
    }
    if (i < len) {
        uint32_t v = 0;
        memcpy(&v, s + i, len - i);
        *reinterpret_cast<volatile uint32_t *>(dst + i) = v;
    }
    __asm__ __volatile__("sfence" ::: "memory");
    IOLockUnlock(smuLock);
    return kIOReturnSuccess;
}

// Selector 105: submit GFX_CMD_ID_LOAD_IP_FW for the firmware already staged in fw_buf at fwBufOffset.
IOReturn PhxBringup::loadIpFw(uint32_t fwType, uint32_t fwBufOffset, uint32_t size, uint64_t out[4]) {
    if (!mmio || !fbAper)
        return kIOReturnNotReady;
    if ((fwBufOffset & 3) || size == 0 || static_cast<uint64_t>(fwBufOffset) + size > fwBufSize)
        return kIOReturnBadArgument;
    // The driver keeps its own copy of the staged image and reads it back through the contract before submitting.
    (void)firmwareRemember(fwType, fwBufOffset, size);
    {
        const void *img = nullptr;
        uint64_t imgLen = 0;
        uint32_t imgVersion = 0;
        if (phxHardwareLoadFirmware(hardwareOps, PhxHardwareBackendKind::Native, fwType, &img, &imgLen, &imgVersion) ==
                PhxHardwareError::None && img && imgLen == size)
            OSAddAtomic64(1, &gFwVerified);
        else
            OSAddAtomic64(1, &gFwMismatch);
    }
    IOLockLock(smuLock);
    IOReturn r;
    if (!ringMc) {
        r = kIOReturnNotReady;
    } else {
        uint64_t mc = fwBufMc + fwBufOffset;
        uint32_t u[4] = {static_cast<uint32_t>(mc), static_cast<uint32_t>(mc >> 32), size, fwType};
        r = pspRunCmd(PHX_PSP_GFX_CMD_LOAD_IP_FW, u, 4, out);
    }
    IOLockUnlock(smuLock);
    return r;
}

// Selector 106: op 1 = SETUP_TMR (driver-managed TMR, Phoenix psp_13_0_4 is not in psp_skip_tmr), op 2 = AUTOLOAD_RLC.
IOReturn PhxBringup::pspCtl(uint32_t op, uint32_t arg, uint64_t out[4]) {
    if (!mmio || !fbAper)
        return kIOReturnNotReady;
    IOLockLock(smuLock);
    IOReturn r;
    if (!ringMc) {
        r = kIOReturnNotReady;
    } else if (op == 1) {
        uint32_t size = arg ? arg : 0x400000u;
        if (size > PHX_VRAM_TMR_CAP)
            size = PHX_VRAM_TMR_CAP;
        tmrSize = size;
        // psp_gfx_cmd_setup_tmr (Linux psp_prep_tmr_cmd_buf): buf_phy_addr = TMR MC address, buf_size,
        // bitfield(virt_phy_addr=1 => 0x2), system_phy_addr = the REAL system-physical address of the TMR
        // (amdgpu_gmc_vram_pa = mc - vram_start + vram_base_offset = fbPhys + tmrOff on this UMA part).
        uint64_t tmrPa = fbPhys + tmrOff;
        uint32_t u[6] = {static_cast<uint32_t>(tmrMc), static_cast<uint32_t>(tmrMc >> 32), size, 0x2u,
                         static_cast<uint32_t>(tmrPa), static_cast<uint32_t>(tmrPa >> 32)};
        r = pspRunCmd(PHX_PSP_GFX_CMD_SETUP_TMR, u, 6, out);
        if (r == kIOReturnSuccess)
            tmrSetUp = true;
    } else if (op == 2) {
        r = pspRunCmd(PHX_PSP_GFX_CMD_AUTOLOAD_RLC, nullptr, 0, out);
    } else {
        r = kIOReturnBadArgument;
    }
    IOLockUnlock(smuLock);
    return r;
}

// Selector 107: submit an arbitrary GPCOM command with six caller-supplied union dwords. For bring-up
// experiments (SETUP_TMR / LOAD_TOC parameter sweeps) without rebuilding the kext.
IOReturn PhxBringup::pspRaw(uint32_t cmdId, const uint32_t words[6], uint64_t out[4]) {
    if (!mmio || !fbAper)
        return kIOReturnNotReady;
    IOLockLock(smuLock);
    IOReturn r = ringMc ? pspRunCmd(cmdId, words, 6, out) : kIOReturnNotReady;
    IOLockUnlock(smuLock);
    return r;
}

// Polls the SMU response register for up to 2 s (Linux: usec_timeout * 20); 0 means no answer.
uint32_t PhxBringup::smuPoll() const {
    for (uint32_t i = 0; i < 200000; i++) {
        uint32_t r = rreg(PHX_SMU_RESP_REG);
        if (r)
            return r;
        IODelay(10);
    }
    return 0;
}

// One SMU 13.0.4 mailbox transaction, the sequence of Linux smu_msg_v1_send_msg().
IOReturn PhxBringup::smuMessage(uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *argAfter) {
    if (!mmio || !smuLock)
        return kIOReturnNotReady;
    IOLockLock(smuLock);
    // The first message of the boot skips the pre-poll (Linux SMU_FW_INIT): nothing may have been sent yet.
    if (smuUsed && smuPoll() == 0) {
        IOLockUnlock(smuLock);
        return kIOReturnBusy;
    }
    smuUsed = true;
    wreg(PHX_SMU_RESP_REG, 0);
    wreg(PHX_SMU_ARG_REG, arg);
    wreg(PHX_SMU_MSG_REG, msg);
    uint32_t r = smuPoll();
    *resp = r;
    *argAfter = rreg(PHX_SMU_ARG_REG);
    IOLockUnlock(smuLock);
    return r ? kIOReturnSuccess : kIOReturnTimeout;
}

bool PhxBringup::claimSession() { return OSCompareAndSwap(0, 1, &sessionOpen); }

void PhxBringup::releaseSession() { OSCompareAndSwap(1, 0, &sessionOpen); }

IOReturn PhxBringup::readRegs(uint32_t first, uint32_t count, uint32_t *out) {
    if (!mmio)
        return kIOReturnNotReady;
    uint64_t len = mmio->getLength();
    if ((static_cast<uint64_t>(first) + count) * 4 > len)
        return kIOReturnBadArgument;
    volatile uint32_t *r = reinterpret_cast<volatile uint32_t *>(mmio->getVirtualAddress());
    for (uint32_t i = 0; i < count; i++)
        out[i] = r[first + i];
    return kIOReturnSuccess;
}

IOReturn PhxBringup::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) {
    // the sysctls go up with the first client, from user space, rather than in start(): the bootloader injects this
    // kext into the boot collection, and it starts long before the rest of BSD
    if (type != PHXN_UC_TYPE)
        return kIOReturnBadArgument;
    if (!beginAccess()) return kIOReturnNotReady;
    if (OSCompareAndSwap(0, 1, &gSysctlUp)) {
        for (auto *oid : kBringupOids) sysctl_register_oid(oid);
        ownsSysctls = true;
    }
    endAccess();
    IOAccelPhxNativeClient *client = OSTypeAlloc(IOAccelPhxNativeClient);
    if (!client)
        return kIOReturnNoMemory;
    if (!client->initWithTask(owningTask, securityID, type) || !client->attach(this)) {
        client->release();
        return kIOReturnNoMemory;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnExclusiveAccess;
    }
    *handler = client;
    return kIOReturnSuccess;
}

// ---- user client ----------------------------------------------------------------------------------------

bool IOAccelPhxNativeClient::initWithTask(task_t owningTask, void *securityID, UInt32 type) {
    if (!IOUserClient::initWithTask(owningTask, securityID, type))
        return false;
    privileged = clientHasPrivilege(owningTask, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
    task = owningTask;
    lock = IOLockAlloc();
    bos = static_cast<Bo *>(IOMallocZero(sizeof(Bo) * PHXN_MAX_BOS));
    maps = static_cast<Map *>(IOMallocZero(sizeof(Map) * kMaxMaps));
    return lock && bos && maps;
}

bool IOAccelPhxNativeClient::start(IOService *provider) {
    owner = OSDynamicCast(PhxBringup, provider);
    if (!owner)
        return false;
    cid = __atomic_add_fetch(&gClientSeq, 1, __ATOMIC_RELAXED);
    // E9: several processes at once, each in its own GPUVM context (vmidAlloc); the first one still marks the session
    if (owner->claimSession())
        sessionClaimed = true;
    owner->retain();
    return IOUserClient::start(provider);
}

bool IOAccelPhxNativeClient::retireMappings(uint64_t retired) {
    if (!pendingUnmaps) return true;
    for (int i = 0; i < kMaxMaps && pendingUnmaps; ++i) {
        Map &m = maps[i];
        if (!m.used || !m.retireSeq || m.retireSeq > retired) continue;
        // releaseResources clears vmid only after vmidFree invalidated the entire PT.
        if (vmid && owner->vmUnmap(vmid, m.va, m.size) != kIOReturnSuccess) {
            OSAddAtomic64(1, &gUnmapHeld);
            return false;
        }
        m = Map{};
        --pendingUnmaps;
        OSAddAtomic64(-1, &gMapSlotsUsed);
    }
    return true;
}

void IOAccelPhxNativeClient::retireDeferred(uint64_t retired) {
    if (!retireMappings(retired)) return; // never release backing after a failed invalidate
    for (uint32_t i = 0; i < kMaxDeferredBos; i++) {
        DeferredBo &d = deferred[i];
        if (!d.used || d.seq > retired)
            continue;
        // No vmUnmap here: RADV frees the BO's VA as soon as doBoFree returned and can hand the same range to the
        // next BO before this fence passes. Unmapping the saved VA then wiped the NEW BO's page-table entries, the
        // GPU faulted and its fence stopped moving — WindowServer's main thread sat in commitAndWaitUntilSubmitted
        // until the 40 s watchdog (2026-12-08 22:31). The entries are rewritten by the next doGemVa MAP or cleared by
        // vmidFree; the memory itself is safe to release because the GPU is past d.seq.
        if (d.md) {
            if (d.host) {
                hostUsed -= d.size;
                OSAddAtomic64(-(SInt64)d.size, &gHostUsedTotal);
            } else if (d.domain == 2) {
                gttUsed -= d.size;
                OSAddAtomic64(-(SInt64)d.size, &gGttUsedTotal);
            }
            else if (d.bits & PHXN_PLACED_HI_POOL) {
                hiUsed -= d.size;
                OSAddAtomic64(-(SInt64)d.size, &gHiUsedTotal);
            }
            else {
                visUsed -= d.size;
                OSAddAtomic64(-(SInt64)d.size, &gVisUsedTotal);
            }
            if (d.host)
                d.md->complete();
            owner->releaseMemory(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(d.md)));
        }
        OSAddAtomic64(-(SInt64)d.size, &gDeferredBytes);
        OSAddAtomic64(-1, &gDeferredSlotsUsed);
        phxTrace(TR_DESTROY, cid, 0, 0, d.size, d.domain, 0);
        d = DeferredBo{};
        --deferredCount;
    }
}

void IOAccelPhxNativeClient::retireFences(uint64_t retired, bool publish) {
    while (PhxPendingFence *f = pendingFences.take(retired)) {
        if (publish)
            bcopy(&f->seq, f->destination, sizeof(f->seq));
        f->memory->release();
        IOFree(f, sizeof(*f));
    }
    retireDeferred(retired);
}

void IOAccelPhxNativeClient::freeAll() {
    retireFences(~0ull, false);
    if (maps) {
        for (int i = 0; i < kMaxMaps; i++) {
            if (maps[i].used) {
                // vmidFree has already cleared the page tables and invalidated the TLB.
                maps[i].used = false;
                OSAddAtomic64(-1, &gMapSlotsUsed);
            }
        }
    }
    if (!bos)
        return;
    for (uint32_t h = 1; h < PHXN_MAX_BOS; h++)
        if (bos[h].md) {
            // Mirror doBoCreate's charge. boRelease used to run here without it, so every client teardown (Safari
            // quitting, WindowServer dying) freed the memory but left its bytes in gttUsed and gGttUsedTotal — the
            // phantom growth that ended in "GTT full" at 2.09 GiB against a 2 GiB cap (2026-12-10 22:57).
            Bo &b = bos[h];
            if (b.host) {
                hostUsed -= b.size;
                OSAddAtomic64(-(SInt64)b.size, &gHostUsedTotal);
            } else if (b.domain == 2) {
                gttUsed -= b.size;
                OSAddAtomic64(-(SInt64)b.size, &gGttUsedTotal);
            }
            else if (b.bits & PHXN_PLACED_HI_POOL) {
                hiUsed -= b.size;
                OSAddAtomic64(-(SInt64)b.size, &gHiUsedTotal);
            }
            else {
                visUsed -= b.size;
                OSAddAtomic64(-(SInt64)b.size, &gVisUsedTotal);
            }
            boRelease(b);
            OSAddAtomic64(-1, &gLiveBos);
        }
}

// The client lock excludes new submissions throughout teardown or retirement handoff.
bool IOAccelPhxNativeClient::releaseResources() {
    if (vmid && owner && !owner->vmidFree(vmid, lastSeq))
        return false;
    vmid = 0;
    freeAll();
    if (sessionClaimed && owner) {
        owner->releaseSession();
        sessionClaimed = false;
    }
    return true;
}

void PhxBringup::deferClient(IOAccelPhxNativeClient *client) {
    client->retain();
    IOLockLock(gpuLock);
    client->retiringNext = retiringClients;
    retiringClients = client;
    IOLockUnlock(gpuLock);
}

void PhxBringup::reapClients() {
    if (!gpuLock)
        return;
    IOAccelPhxNativeClient *ready = nullptr;
    IOLockLock(gpuLock);
    if (!retiringClients) {
        IOLockUnlock(gpuLock);
        return;
    }
    const uint64_t retired = gpuRetiredLocked();
    IOAccelPhxNativeClient **link = &retiringClients;
    while (*link) {
        IOAccelPhxNativeClient *client = *link;
        if (client->lastSeq > retired) {
            link = &client->retiringNext;
            continue;
        }
        *link = client->retiringNext;
        client->retiringNext = ready;
        ready = client;
    }
    IOLockUnlock(gpuLock);
    // Never acquire a client lock while holding gpuLock (submit takes them in the opposite order).
    while (ready) {
        IOAccelPhxNativeClient *client = ready;
        ready = client->retiringNext;
        IOLockLock(client->lock);
        const bool released = client->releaseResources();
        IOLockUnlock(client->lock);
        if (!released)
            deferClient(client);
        client->release();
    }
}

IOReturn IOAccelPhxNativeClient::clientClose() {
    IOLockLock(lock);
    if (!closing) {
        closing = true;
        if (!releaseResources())
            owner->deferClient(this);
    }
    IOLockUnlock(lock);
    terminate();
    return kIOReturnSuccess;
}

void IOAccelPhxNativeClient::free() {
    // clientClose/clientDied retains an unfinished client in the provider's retirement list.
    // Failed initialization has no submissions and can be released immediately.
    if (!releaseResources())
        IOLog("PhxBringup: unexpected free of unfinished client; keeping its GPU resources pinned\n");
    if (bos)
        IOFree(bos, sizeof(Bo) * PHXN_MAX_BOS);
    if (maps)
        IOFree(maps, sizeof(Map) * kMaxMaps);
    if (lock)
        IOLockFree(lock);
    if (owner)
        owner->release();
    IOUserClient::free();
}

// Copy the head of a submitted IB while the BO is still mapped: after a wedge the ring only tells the sequence, and the
// PM4 packets are what identify the operation the CP is sitting on.
static void ibTreeAppend(char *buf, size_t cap, size_t *poff, const char *fmt, ...) {
    if (*poff + 1 >= cap)
        return;
    va_list ap;
    va_start(ap, fmt);
    const int k = vsnprintf(buf + *poff, cap - *poff, fmt, ap);
    va_end(ap);
    if (k > 0) {
        const size_t room = cap - *poff - 1;
        *poff += (size_t)k < room ? (size_t)k : room;
    }
}

// Reads dwords of a VA through the map table. A BO's kernel view (kva) is the only place the kext can see what the CP
// will fetch; host imports have no kva, so an IB there reads as unreadable rather than as zeros.
bool IOAccelPhxNativeClient::readVa(uint64_t va, uint32_t *out, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        // RADV writes canonical (sign-extended) VAs into an IB while the kext stores the linear 48-bit form; the map
        // table is keyed by the linear form, exactly as doGemVa normalises it.
        const uint64_t a = (va + 4ull * i) & kVaMask;
        bool found = false;
        for (int m = 0; m < kMaxMaps; m++) {
            const Map &mp = maps[m];
            if (!mp.used || mp.retireSeq || a < mp.va || a >= mp.va + mp.size)
                continue;
            Bo *bo = findBo(mp.handle);
            if (!bo || !bo->kva)
                return false;
            const uint64_t off = mp.off + (a - mp.va);
            if (off >= bo->size)
                return false;
            uint64_t can = (mp.va + mp.size - a) / 4;
            if ((bo->size - off) / 4 < can) can = (bo->size - off) / 4;
            if ((uint64_t)(n - i) < can) can = n - i;
            if (!can)
                return false;
            const uint32_t *src = reinterpret_cast<const uint32_t *>(bo->kva + off);
            for (uint32_t k = 0; k < can; k++) out[i + k] = src[k];
            i += (uint32_t)can;
            found = true;
            break;
        }
        if (!found)
            return false;
    }
    return true;
}

// Walks one IB and every INDIRECT_BUFFER it chains to, naming the packet that could hold the CP: the second agent's
// point that ROQ_INDIRECT1_BUSY is only "the queue is occupied" stands — the position comes from these pointers.
void IOAccelPhxNativeClient::walkIb(uint64_t va, uint32_t cdw, int depth, char *buf, size_t cap, size_t *poff) {
    if (depth > 2)
        return;
    if (depth > 0 && gNestedIbN < kNestedIbMax) {
        gNestedIbVa[gNestedIbN] = va;
        gNestedIbDw[gNestedIbN++] = cdw;
    }
    // 512 dwords cover every IB radv emits here (240 in the observed one) without a 16 KiB kernel-stack copy.
    static uint32_t dw[512];
    const uint32_t n = cdw < 512 ? cdw : 512;
    const bool covered = n && ibCovered(va, 4ull * n);
    if (!n || !readVa(va, dw, n)) {
        ibTreeAppend(buf, cap, poff, "IB%d va=0x%llx dw=%u unreadable (covered=%d)\n", depth,
                     (unsigned long long)va, cdw, covered ? 1 : 0);
        return;
    }
    ibTreeAppend(buf, cap, poff, "IB%d va=0x%llx dw=%u covered=%d\n", depth, (unsigned long long)va, cdw,
                 covered ? 1 : 0);
    uint32_t i = 0;
    int shown = 0;
    while (i + 1 < n && shown < 90) {
        const uint32_t h = dw[i];
        if ((h >> 30) != 3) { i++; continue; }
        const uint32_t cnt = (h >> 16) & 0x3fff;
        const uint32_t op = (h >> 8) & 0xff;
        const uint32_t total = cnt + 2;   // count field = data dwords - 1 (PKT3)
        if (i + total > n) {
            ibTreeAppend(buf, cap, poff, "  +0x%03x truncated: packet needs %u, %u left\n", i, total, n - i);
            break;
        }
        if (op == 0x3f && total >= 4) {
            const uint64_t iva = ((uint64_t)dw[i + 2] << 32) | dw[i + 1];
            const uint32_t idw = dw[i + 3] & 0xfffff;
            ibTreeAppend(buf, cap, poff,
                         "  +0x%03x INDIRECT_BUFFER h=0x%08x lo=0x%08x hi=0x%08x ctl=0x%08x vmid=%u va=0x%llx dw=%u\n",
                         i, h, dw[i + 1], dw[i + 2], dw[i + 3], (dw[i + 3] >> 24) & 0xf,
                         (unsigned long long)iva, idw);
            walkIb(iva, idw, depth + 1, buf, cap, poff);
        } else if (op == 0x49 && total >= 7) {
            const uint64_t addr = ((uint64_t)dw[i + 3] << 32) | dw[i + 2];
            const uint64_t data = ((uint64_t)dw[i + 5] << 32) | dw[i + 4];
            ibTreeAppend(buf, cap, poff, "  +0x%03x RELEASE_MEM ev=0x%08x addr=0x%llx data=0x%llx\n", i, dw[i + 1],
                         (unsigned long long)addr, (unsigned long long)data);
        } else if (op == 0x58 && total >= 7) {
            ibTreeAppend(buf, cap, poff, "  +0x%03x ACQUIRE_MEM dw1=0x%08x gcr=0x%08x base=0x%08x%08x\n", i,
                         dw[i + 1], dw[i + 6], dw[i + 4], dw[i + 3]);
        } else if (op == 0x79 && dw[i + 1] == 0x444 && total >= 5) {
            gLastAttrRingVa = (uint64_t)dw[i + 4] << 16;
            ibTreeAppend(buf, cap, poff, "  +0x%03x SET_UCONFIG_REG reg=0x444 attr_ring_va=0x%llx\n", i,
                         (unsigned long long)gLastAttrRingVa);
        } else if ((op == 0x76 || op == 0x79 || op == 0x69) && total >= 3) {
            // SET_SH_REG / SET_UCONFIG_REG / SET_CONTEXT_REG: the register offset plus the first two values. The
            // ge_rings preamble is identified here by offset 0x444 (SPI_GS_THROTTLE_CNTL1) and value 0x12355123.
            const uint32_t reg = dw[i + 1];
            ibTreeAppend(buf, cap, poff, "  +0x%03x %s reg=0x%x v0=0x%08x v1=0x%08x\n", i,
                         op == 0x76 ? "SET_SH_REG" : op == 0x79 ? "SET_UCONFIG_REG" : "SET_CONTEXT_REG", reg,
                         dw[i + 2], total > 3 ? dw[i + 3] : 0);
        } else {
            ibTreeAppend(buf, cap, poff, "  +0x%03x op=0x%02x n=%u h=0x%08x\n", i, op, total, h);
        }
        i += total;
        shown++;
    }
    if (i < n)
        ibTreeAppend(buf, cap, poff, "  ... %u dwords left\n", n - i);
}

void IOAccelPhxNativeClient::snapshotIb(uint64_t seq, uint64_t va, uint32_t dw) {
    const int slot = (int)(seq % kIbSnapSlots);
    gIbSeq[slot] = seq;
    gIbVa[slot] = va;
    gIbDw[slot] = dw;
    uint32_t *dst = gIbSnap[slot];
    const uint32_t n = dw < kIbSnapDwords ? dw : kIbSnapDwords;
    for (uint32_t i = 0; i < n; i++) dst[i] = 0;
    readVa(va, dst, n);
    size_t off = 0;
    gIbTree[slot][0] = 0;
    gIbTreeSeq[slot] = seq;
    gNestedIbN = 0;
    gIbNestedCount[slot] = 0;
    walkIb(va, dw, 0, gIbTree[slot], sizeof gIbTree[slot], &off);
    gIbNestedCount[slot] = (uint8_t)gNestedIbN;
    for (int i = 0; i < gNestedIbN; i++) {
        gIbNestedVa[slot][i] = gNestedIbVa[i];
        gIbNestedDw[slot][i] = gNestedIbDw[i];
    }
}

IOAccelPhxNativeClient::Bo *IOAccelPhxNativeClient::findBo(uint32_t h) {
    if (h == 0 || h >= PHXN_MAX_BOS || !bos[h].md)
        return nullptr;
    return &bos[h];
}

IOReturn IOAccelPhxNativeClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
    IOLockLock(lock);
    if (closing || owner->isStopped()) {
        IOLockUnlock(lock);
        phxTrace(TR_CMAP, cid, type, 0, 0, 0, kIOReturnNotOpen);
        return kIOReturnNotOpen;
    }
    Bo *b = findBo(type);
    if (!b) {
        IOLockUnlock(lock);
        phxTrace(TR_CMAP, cid, type, 0, 0, 0, kIOReturnNotFound);
        IOLog("PhxBringup: clientMemoryForType(%u) not found: cid %u closing %d stopped %d\n",
              type, cid, closing ? 1 : 0, owner->isStopped() ? 1 : 0);
        return kIOReturnNotFound;
    }
    b->md->retain();
    *memory = b->md;
    *options = 0;
    phxTrace(TR_CMAP, cid, type, b->gen, b->size, b->domain, 0);
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

// Exact shape check, as in the contract: scalar counts and struct sizes must match.
static bool shape(const IOExternalMethodArguments *a, uint32_t sin, uint32_t sout, uint32_t stin, uint32_t stout) {
    return a->scalarInputCount == sin && a->scalarOutputCount == sout && a->structureInputSize == stin &&
           a->structureOutputSize == stout && !a->structureInputDescriptor && !a->structureOutputDescriptor;
}

IOReturn IOAccelPhxNativeClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                                                IOExternalMethodDispatch *, OSObject *, void *) {
    if (!owner || !owner->beginAccess())
        return kIOReturnNotReady;
    const IOReturn result = dispatchMethod(selector, a);
    owner->endAccess();
    return result;
}

// Called under the client lock. Completed BOs can still count against
// the pool limits when an allocation follows an idle interval.
void IOAccelPhxNativeClient::reclaimBeforeAllocation() {
    if (deferredCount) retireFences(owner->gpuRetired());
}

IOReturn IOAccelPhxNativeClient::dispatchMethod(uint32_t selector, IOExternalMethodArguments *a) {
    if (selector == PHXN_SEL_WAITSEQ)
        return doWaitSeq(a);
    if (selector == PHXN_SEL_TOPOLOGY)
        return doTopology(a);
    if (selector == PHXN_SEL_SURF_GPU_MARK)   // no client state: a ready mark must not wait behind a submission
        return doSurfGpuMark(a);

    IOLockLock(lock);
    IOReturn r;
    if (closing) {
        r = kIOReturnNotOpen;
    } else if (selector != PHXN_SEL_HELLO && !hello) {
        r = kIOReturnNotReady;
    } else {
        if (selector == PHXN_SEL_BOCREATE || selector == PHXN_SEL_BOIMPORTHOST ||
            selector == PHXN_SEL_BOIMPORTPHYS)
            reclaimBeforeAllocation();
        switch (selector) {
        case PHXN_SEL_HELLO:     r = doHello(a); break;
        case PHXN_SEL_QUERYINFO: r = doQueryInfo(a); break;
        case PHXN_SEL_READREGS:  r = doReadRegs(a); break;
        case PHXN_SEL_BOCREATE:  r = doBoCreate(a); break;
        case PHXN_SEL_BOFREE:    r = doBoFree(a); break;
        case PHXN_SEL_BOIMPORTHOST: r = doBoImportHost(a); break;
        case PHXN_SEL_BOIMPORTPHYS: r = doBoImportPhys(a); break;
        case PHXN_SEL_GEMVA:     r = doGemVa(a); break;
        case PHXN_SEL_CTX:       r = doCtx(a); break;
        case PHXN_SEL_SUBMIT:    r = doSubmit(a); break;
        case PHXN_SEL_VIDEO_CAPS:   r = doVideoQuery(a); break;
        case PHXN_SEL_VIDEO_SUBMIT: r = doVideoSubmit(a); break;
        case PHXN_SEL_VIDEO_WAIT:   r = doVideoWait(a); break;
        case PHXN_SEL_VIDEO_DRAIN:  r = doVideoDrain(a); break;
        case PHXN_SEL_DBG_SMU:   r = doDbgSmu(a); break;
        case PHXN_SEL_DBG_PSP_RING: r = doDbgPspRing(a); break;
        case PHXN_SEL_DBG_VRAM_READ: r = doDbgVramRead(a); break;
        case PHXN_SEL_DBG_PSP_SUBMIT: r = doDbgPspSubmit(a); break;
        case PHXN_SEL_DBG_FW_STAGE: r = doDbgFwStage(a); break;
        case PHXN_SEL_DBG_PSP_LOADIPFW: r = doDbgLoadIpFw(a); break;
        case PHXN_SEL_DBG_PSP_CTL: r = doDbgPspCtl(a); break;
        case PHXN_SEL_DBG_PSP_RAW: r = doDbgPspRaw(a); break;
        case PHXN_SEL_DBG_WRITE_REG: r = doDbgWriteReg(a); break;
        case PHXN_SEL_DBG_VRAM_WRITE: r = doDbgVramWrite(a); break;
        case PHXN_SEL_DBG_DOORBELL: r = doDbgDoorbell(a); break;
        case PHXN_SEL_DBG_SYSMEM: r = doDbgSysMem(a); break;
        case PHXN_SEL_DBG_ADOPTQ: r = doDbgAdoptQueue(a); break;
        case PHXN_SEL_DBG_CLAIM: r = doDbgClaim(a); break;
        default:                 r = kIOReturnBadArgument; break;
        }
    }
    IOLockUnlock(lock);
    return r;
}

IOReturn IOAccelPhxNativeClient::doHello(IOExternalMethodArguments *a) {
    if (!shape(a, 2, 4, 0, 0))
        return kIOReturnBadArgument;
    if (a->scalarInput[1] != 0 && a->scalarInput[1] != PHXN_HELLO_F_MINOR)
        return kIOReturnBadArgument;
    if (a->scalarInput[0] != PHXN_ABI_VERSION)
        return kIOReturnUnsupported;
    hello = true;
    a->scalarOutput[0] = PHXN_ABI_VERSION | (a->scalarInput[1] ? static_cast<uint64_t>(PHXN_ABI_MINOR) << 16 : 0);
    a->scalarOutput[1] = PHX_KEXT_BUILD;
    a->scalarOutput[2] = PHXN_MAX_IBS;
    a->scalarOutput[3] = PHXN_VMID;
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doQueryInfo(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 0, 0, sizeof(phxn_info)))
        return kIOReturnBadArgument;
    phxn_info inf;
    bzero(&inf, sizeof(inf));
    inf.abi_version = PHXN_ABI_VERSION;
    inf.kext_build = PHX_KEXT_BUILD;
    inf.reserved[2] = PHXN_ABI_MINOR;
    inf.flags = PHXN_INFO_S1B_POSITIVE | PHXN_INFO_NATIVE_BOOT;
    inf.vmid = PHXN_VMID;
    inf.gb_addr_config = kGbAddrConfig;
    inf.gc_version = kGcVersion;
    inf.ring_size_dw = 4096;
    inf.max_ibs = PHXN_MAX_IBS;
    inf.vram_vis_total = kVisTotal;
    inf.vram_vis_free = kVisTotal - visUsed;
    inf.vram_hi_total = kHiTotal;
    inf.vram_hi_free = kHiTotal - hiUsed;
    inf.gtt_cap = kGttCap;
    inf.gtt_used = gttUsed;
    inf.gtt_max_bo = kGttMaxBo;
    inf.seq_emitted = emitted;
    inf.seq_retired = owner->gpuReady() ? owner->gpuRetired() : emitted;
    inf.va_low_first = 0x10000;
    inf.va_low_last = 0x7FFFFFFFFFFFull;
    inf.va_high_first = 0xFFFF800000000000ull;
    inf.va_high_last = 0xFFFFFFFFFFFFFFFFull;
    inf.max_bos = PHXN_MAX_BOS;
    inf.fence_slots = PHXN_FENCE_SLOTS;
    bcopy(&inf, a->structureOutput, sizeof(inf));
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doTopology(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 0, 0, sizeof(phx_topology)))
        return kIOReturnBadArgument;
    const phx_topology *p = owner->capturedTopology();
    if (!p)
        return kIOReturnUnsupported;
    bcopy(p, a->structureOutput, sizeof(*p));
    return kIOReturnSuccess;
}

// ---- 780M-Audit V3: versioned VCN video exchange ----------------------------------------------------------------
// The VCN engine is not wired into the bring-up hardware path yet (it has not passed its self-test), so the
// capability record is explicit and empty, PHXN_INFO_VIDEO stays clear, and every other video selector refuses
// before touching a ring or a BO. Old clients never see a changed struct size.
IOReturn IOAccelPhxNativeClient::doVideoQuery(IOExternalMethodArguments *a) {
    if (a->scalarInputCount != 0 || a->scalarOutputCount != 0 || a->structureInputDescriptor ||
        a->structureOutputDescriptor || a->structureInputSize != sizeof(phxn_video_caps) ||
        a->structureOutputSize != sizeof(phxn_video_caps))
        return kIOReturnBadArgument;
    phxn_video_caps in;
    bcopy(a->structureInput, &in, sizeof(in));
    if (in.abi_version != PHXN_VIDEO_ABI_VERSION || in.size != sizeof(in))
        return kIOReturnBadArgument;
    phxn_video_caps caps;
    bzero(&caps, sizeof(caps));
    caps.abi_version = PHXN_VIDEO_ABI_VERSION;
    caps.size = sizeof(caps);
    // generation 0, ready 0, no profile/direction/codec/format bits: nothing is advertised before the self-test.
    bcopy(&caps, a->structureOutput, sizeof(caps));
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doVideoSubmit(IOExternalMethodArguments *a) {
    if (a->scalarInputCount != 0 || a->scalarOutputCount != 1 || a->structureOutputSize != 0 ||
        a->structureInputDescriptor || a->structureOutputDescriptor ||
        a->structureInputSize != sizeof(phxn_video_submit_in))
        return kIOReturnBadArgument;
    phxn_video_submit_in in;
    bcopy(a->structureInput, &in, sizeof(in));
    if (in.abi != PHXN_VIDEO_ABI_VERSION || in.size != sizeof(in) || in.generation == 0 || in.ctx_id == 0 ||
        in.instance != 0 || in.session_id == 0 ||
        (in.direction != PHXN_VIDEO_DIR_DECODE && in.direction != PHXN_VIDEO_DIR_ENCODE) ||
        in.codec != PHXN_VIDEO_CODEC_H264 || in.num_ibs < 1 || in.num_ibs > PHXN_VIDEO_MAX_IBS ||
        in.num_bos < 1 || in.num_bos > PHXN_VIDEO_MAX_BOS)
        return kIOReturnBadArgument;
    for (uint32_t i = 0; i < 4; i++)
        if (in.reserved[i]) return kIOReturnBadArgument;
    for (uint32_t i = 0; i < in.num_ibs; i++)
        if (in.ibs[i].bytes == 0 || (in.ibs[i].bytes & 3) || in.ibs[i].flags != 0)
            return kIOReturnBadArgument;
    for (uint32_t i = 0; i < in.num_bos; i++) {
        const phxn_video_bo &b = in.bos[i];
        const uint32_t dir = b.flags & (PHXN_VIDEO_BO_READ | PHXN_VIDEO_BO_WRITE);
        if (!b.handle || !dir || (b.flags & ~(PHXN_VIDEO_BO_READ | PHXN_VIDEO_BO_WRITE)) || b.size == 0 ||
            b.offset + b.size < b.offset)
            return kIOReturnBadArgument;
    }
    // QueryVideoCaps.ready is 0: refuse before any ring write or BO pin.
    return kIOReturnUnsupported;
}

IOReturn IOAccelPhxNativeClient::doVideoWait(IOExternalMethodArguments *a) {
    if (!shape(a, 4, 0, 0, sizeof(phxn_video_ticket)))
        return kIOReturnBadArgument;
    if (a->scalarInput[0] == 0 || a->scalarInput[1] != 0 || (a->scalarInput[2] != 0 && a->scalarInput[2] != 1) ||
        a->scalarInput[3] == 0)
        return kIOReturnBadArgument;
    return kIOReturnUnsupported;
}

IOReturn IOAccelPhxNativeClient::doVideoDrain(IOExternalMethodArguments *a) {
    if (!shape(a, 4, 2, 0, 0))
        return kIOReturnBadArgument;
    if (a->scalarInput[0] == 0 || a->scalarInput[1] != 0 || a->scalarInput[2] == 0 || a->scalarInput[3] != 0)
        return kIOReturnBadArgument;
    return kIOReturnUnsupported;
}


static constexpr uint64_t kGoldenTscUpper = 0x16a2d;
IOReturn IOAccelPhxNativeClient::doReadRegs(IOExternalMethodArguments *a) {
    if (a->scalarInputCount != 3 || a->scalarOutputCount != 0 || a->structureInputSize != 0)
        return kIOReturnBadArgument;
    uint64_t count = a->scalarInput[1];
    if (count < 1 || count > 16 || a->scalarInput[2] != 0xFFFFFFFFull || a->structureOutputSize != count * 4 ||
        a->scalarInput[0] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    // SMUIO's GOLDEN_TSC (upper 0x16a2d, lower 0x16a2e on Phoenix, SMUIO 13.0.7 base 0x16a00) is the 100 MHz counter the
    // CP stamps command buffers with: every client may read it (Mesa's AMDGPU_INFO_TIMESTAMP, which calibrates GPU
    // times against the host's; without it Metal's GPUStartTime/GPUEndTime were 0 in every app).
    const uint64_t first = a->scalarInput[0];
    const bool tsc = first >= kGoldenTscUpper && first + count <= kGoldenTscUpper + 2;
    if (!privileged && !tsc)
        return kIOReturnNotPrivileged;
    return owner->readRegs(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(count),
                           static_cast<uint32_t *>(a->structureOutput));
}

IOReturn IOAccelPhxNativeClient::doBoCreate(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 4, sizeof(phxn_gem_create_in), 0))
        return kIOReturnBadArgument;
    const phxn_gem_create_in *in = static_cast<const phxn_gem_create_in *>(a->structureInput);
    uint64_t size = in->bo_size;
    if (size == 0 || size > ~0ull - 4095)
        return kIOReturnBadArgument;
    size = (size + 4095) & ~4095ull;
    uint64_t align = in->alignment;
    if (align && ((align & (align - 1)) || align > (2ull << 20)))
        return kIOReturnBadArgument;
    if (align < 4096)
        align = 4096;
    const uint64_t d = in->domains, f = in->domain_flags;
    if (d == 0 || (d & ~static_cast<uint64_t>(PHX_AMDGPU_GEM_DOMAIN_GTT | PHX_AMDGPU_GEM_DOMAIN_VRAM)))
        return kIOReturnUnsupported;
    if (f & (PHX_AMDGPU_GEM_CREATE_ENCRYPTED | PHX_AMDGPU_GEM_CREATE_CP_MQD_GFX9 | PHX_AMDGPU_GEM_CREATE_PREEMPTIBLE))
        return kIOReturnUnsupported;

    uint32_t domain, bits;
    uint64_t *pool;
    const int pid = proc_selfpid();
    if (d & PHX_AMDGPU_GEM_DOMAIN_VRAM) {
        // RADV exposes the VRAM heaps separately: NO_CPU_ACCESS allocations belong to the large high pool and the
        // 256 MiB visible pool exists for CPU-mappable BOs (buffers, descriptor pools, staging). Charging GPU-only
        // images to the visible pool first filled it (vis_refused 974, vkCreateDescriptorPool OOM) while the high
        // pool stayed half empty; place NO_CPU_ACCESS in the high pool first, visible as the spillover.
        if ((f & PHX_AMDGPU_GEM_CREATE_NO_CPU_ACCESS) && !(f & PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED) &&
            phxRangeFits(hiUsed, size, kHiTotal)) {
            domain = 4;
            bits = PHXN_PLACED_HI_POOL | PHXN_PLACED_ZEROED;
            pool = &hiUsed;
        } else if (phxRangeFits(visUsed, size, kVisTotal)) {
            domain = 4;
            bits = PHXN_PLACED_CPU_MAPPABLE | PHXN_PLACED_ZEROED;
            pool = &visUsed;
        } else if (!(f & PHX_AMDGPU_GEM_CREATE_NO_CPU_ACCESS) || (f & PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED)) {
            // Visible pool is the blocker: either it is full or the flags do not allow the high pool.
            OSAddAtomic64(1, &gVisRefused);
            IOLog("PhxBringup: BO refused in visible VRAM: pid %d wants %llu bytes, used %llu of %llu, flags 0x%llx\n",
                  pid, (unsigned long long)size, (unsigned long long)visUsed,
                  (unsigned long long)kVisTotal, (unsigned long long)f);
            return kIOReturnNoMemory;
        } else {
            OSAddAtomic64(1, &gHiRefused);
            IOLog("PhxBringup: BO refused in high VRAM: pid %d wants %llu bytes, used %llu of %llu, flags 0x%llx\n",
                  pid, (unsigned long long)size, (unsigned long long)hiUsed,
                  (unsigned long long)kHiTotal, (unsigned long long)f);
            return kIOReturnNoMemory;
        }
    } else {
        if (size > kGttMaxBo) {
            OSAddAtomic64(1, &gGttMaxBoRefused);
            IOLog("PhxBringup: GTT BO refused: pid %d wants %llu bytes, over kGttMaxBo %llu\n",
                  pid, (unsigned long long)size, (unsigned long long)kGttMaxBo);
            return kIOReturnNoMemory;
        }
        if (!phxRangeFits(gttUsed, size, kGttCap)) {
            OSAddAtomic64(1, &gGttRefused);
            IOLog("PhxBringup: GTT refused %llu bytes (used %llu of %llu) — RADV will report -2, pid %d flags 0x%llx\n",
                  (unsigned long long)size, (unsigned long long)gttUsed, (unsigned long long)kGttCap, pid,
                  (unsigned long long)f);
            return kIOReturnNoMemory;
        }
        domain = 2;
        bits = PHXN_PLACED_ZEROED;
        pool = &gttUsed;
    }

    uint32_t h = 1;
    while (h < PHXN_MAX_BOS && bos[h].md)
        h++;
    if (h >= PHXN_MAX_BOS) {
        OSAddAtomic64(1, &gBoSlotsFull);
        IOLog("PhxBringup: BO handle table full (%u slots): pid %d wants %llu bytes, domain 0x%llx\n",
              PHXN_MAX_BOS, pid, (unsigned long long)size, (unsigned long long)d);
        return kIOReturnNoResources;
    }

    // Page alignment only: the GPU maps BOs page by page, and the client picks the VA (GEMVA) with its own alignment.
    // Handed to IOBufferMemoryDescriptor, RADV's 64 KiB..2 MiB alignment made every allocation PHYSICALLY CONTIGUOUS
    // (XNU allocates an alignment above the page size with kmem_alloc_contig): once memory was fragmented, every
    // buffer of 8 MiB or more failed after a 400 ms search, and each Metal app spent ~0.8 s at launch (2026-10-21).
    (void)align;
    uint64_t mdHandle = 0;
    if (!owner->allocateMemory(size, PAGE_SIZE, &mdHandle)) {
        OSAddAtomic64(1, &gMdAllocFailed);
        IOLog("PhxBringup: IOBufferMemoryDescriptor failed: pid %d wants %llu bytes, domain 0x%llx flags 0x%llx\n",
              pid, (unsigned long long)size, (unsigned long long)d, (unsigned long long)f);
        return kIOReturnNoMemory;
    }
    IOBufferMemoryDescriptor *md =
        reinterpret_cast<IOBufferMemoryDescriptor *>(static_cast<uintptr_t>(mdHandle));
    auto *kva = static_cast<uint8_t *>(md->getBytesNoCopy());
    if (!kva || md->getLength() < size) {
        owner->releaseMemory(mdHandle);
        return kIOReturnNoMemory;
    }
    bzero(kva, size);
    const uint32_t gen = __atomic_add_fetch(&gGenSeq, 1, __ATOMIC_RELAXED);
    *pool += size;
    if (pool == &visUsed) {
        OSAddAtomic64((SInt64)size, &gVisUsedTotal);
        OSAddAtomic64(1, &gVisAllocCount);
        if ((SInt64)size > gVisAllocMax) gVisAllocMax = (SInt64)size;
        const SInt64 vis = (SInt64)visUsed;
        if (vis > gVisHwm) gVisHwm = vis;
    }
    else if (pool == &hiUsed) OSAddAtomic64((SInt64)size, &gHiUsedTotal);
    else OSAddAtomic64((SInt64)size, &gGttUsedTotal);
    bos[h] = Bo{md, size, domain, bits, kva, false, gen};
    {
        const SInt64 live = OSAddAtomic64(1, &gLiveBos) + 1;
        if (live > gBoHwm) gBoHwm = live;
    }
    phxTrace(TR_BO_CREATE, cid, h, gen, size, domain, 0);
    a->scalarOutput[0] = h;
    a->scalarOutput[1] = size;
    a->scalarOutput[2] = domain;
    a->scalarOutput[3] = bits;
    return kIOReturnSuccess;
}

// Called under the client lock, so no later submission can race resource teardown.
IOReturn IOAccelPhxNativeClient::doBoFree(IOExternalMethodArguments *a) {
    if (!shape(a, 1, 0, 0, 0))
        return kIOReturnBadArgument;
    uint32_t h = static_cast<uint32_t>(a->scalarInput[0]);
    Bo *b = findBo(h);
    if (!b)
        return kIOReturnNotFound;
    const uint64_t retired = owner->gpuRetired();
    retireFences(retired);
    if (lastSeq > retired) {
        bool mapped = false;
        for (int i = 0; i < kMaxMaps; i++)
            if (maps[i].used && maps[i].handle == h) { mapped = true; break; }
        if (mapped) {
            // The VA is still mapped (UNMAP was deferred) and the GPU may still touch the memory. Refuse the free so
            // RADV's MEM-1 pending list keeps the BO wrapper AND its VA reservation; a retry after the fence retires
            // releases the mapping in retireMappings() and the BO below. Returning success here freed the VA range
            // at once: the next BO reused it while maps[] still held retireSeq, every MAP got Busy and BO_CREATE
            // failed under load (VK_ERROR_OUT_OF_DEVICE_MEMORY -> missing WebKit command buffers -> black tiles).
            phxTrace(TR_FREE_REQUEST, cid, h, b->gen, b->size, b->domain, kIOReturnBusy);
            return kIOReturnBusy;
        }
        // No mapping refers to this BO: the GPU cannot reach it, so it is safe to release immediately.
    }
    for (int i = 0; i < kMaxMaps; i++)
        if (maps[i].used && maps[i].handle == h) {
            if (maps[i].retireSeq) return kIOReturnBusy;
            IOReturn r = kIOReturnSuccess;
            if (vmid && owner)
                r = owner->vmUnmap(vmid, maps[i].va, maps[i].size);
            if (r == kIOReturnSuccess) {
                maps[i].used = false;                 // PTEs zeroed and the TLB flush completed
                OSAddAtomic64(-1, &gMapSlotsUsed);
            } else if (r == kIOReturnNotReady && owner && owner->vmCtxGone(vmid)) {
                // vmidFree bzeroes the whole page table and only then clears busy (it returns false when the flush
                // fails), so a freed VMID proves this VA has no live PTEs left. Safe to release.
                maps[i].used = false;
                OSAddAtomic64(-1, &gMapSlotsUsed);
                OSAddAtomic64(1, &gUnmapFreedCtx);
            } else {
                // kIOReturnTimeout: vmUnmap zeroed the PTEs but the TLB flush failed, so the GPU can still translate
                // through a stale entry. vmFaulted / live VMID with NotReady: the tables are not proven empty.
                // Releasing the memory here would be a GPU use-after-free, so keep the BO and let RADV retry the free.
                OSAddAtomic64(1, &gUnmapHeld);
                phxTrace(TR_FREE_REQUEST, cid, h, b->gen, b->size, b->domain, r);
                IOLog("PhxBringup: BO handle %u kept: vmUnmap -> 0x%x (vmid %u), not proven unmapped\n",
                      h, r, vmid);
                return kIOReturnBusy;
            }
        }
    if (b->host) {
        hostUsed -= b->size;
        OSAddAtomic64(-(SInt64)b->size, &gHostUsedTotal);
    } else if (b->domain == 2) {
        gttUsed -= b->size;
        OSAddAtomic64(-(SInt64)b->size, &gGttUsedTotal);
    }
    else if (b->bits & PHXN_PLACED_HI_POOL) {
        hiUsed -= b->size;
        OSAddAtomic64(-(SInt64)b->size, &gHiUsedTotal);
    }
    else {
        visUsed -= b->size;
        OSAddAtomic64(-(SInt64)b->size, &gVisUsedTotal);
    }
    const uint32_t freedGen = b->gen;
    const uint64_t freedSize = b->size;
    const uint32_t freedDomain = b->domain;
    boRelease(*b);
    OSAddAtomic64(-1, &gLiveBos);
    phxTrace(TR_FREE_REQUEST, cid, h, freedGen, freedSize, freedDomain, 0);
    return kIOReturnSuccess;
}

void IOAccelPhxNativeClient::boRelease(Bo &b) {
    if (b.host)
        b.md->complete();
    owner->releaseMemory(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b.md)));
    b = Bo{};
}

// PHXN_SEL_BOIMPORTHOST (ABI 1.9, VK_EXT_external_memory_host): a BO over the caller's own pages, wired for as long as
// it lives, GPU-mapped later through GemVa like any other. The kext reported ABI 1.12 without it, so every import
// RADV made (no-copy buffers, IOSurface textures over their surfaces' pages) failed and fell back to copies
// (2026-10-20). in: [0] host VA [1] size (both page-aligned) [2] flags 0 [3] GPU VA 0; out: [0] handle [1] size
// [2] GPU VA 0 [3] placement bits.
IOReturn IOAccelPhxNativeClient::doBoImportHost(IOExternalMethodArguments *a) {
    if (!shape(a, 4, 4, 0, 0))
        return kIOReturnBadArgument;
    const uint64_t va = a->scalarInput[0], size = a->scalarInput[1];
    if (!va || !size || (va & 4095) || (size & 4095) || a->scalarInput[2] || a->scalarInput[3] || !task ||
        !phxRangeFits(va, size, ~0ull))
        return kIOReturnBadArgument;
    const int pid = proc_selfpid();
    if (size > kHostMaxBo || !phxRangeFits(hostUsed, size, kHostCap)) {
        OSAddAtomic64(1, &gHostRefused);
        IOLog("PhxBringup: host import refused: pid %d wants %llu bytes, used %llu of %llu, max one %llu\n",
              pid, (unsigned long long)size, (unsigned long long)hostUsed,
              (unsigned long long)kHostCap, (unsigned long long)kHostMaxBo);
        return kIOReturnNoMemory;
    }
    uint32_t h = 1;
    while (h < PHXN_MAX_BOS && bos[h].md)
        h++;
    if (h >= PHXN_MAX_BOS) {
        OSAddAtomic64(1, &gBoSlotsFull);
        IOLog("PhxBringup: BO handle table full (%u slots): pid %d wants a host import of %llu bytes\n",
              PHXN_MAX_BOS, pid, (unsigned long long)size);
        return kIOReturnNoResources;
    }
    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(va, size, kIODirectionInOut, task);
    if (!md) {
        OSAddAtomic64(1, &gMdAllocFailed);
        IOLog("PhxBringup: host import descriptor failed: pid %d, %llu bytes at 0x%llx\n",
              pid, (unsigned long long)size, (unsigned long long)va);
        return kIOReturnNoMemory;
    }
    const IOReturn r = md->prepare();
    if (r != kIOReturnSuccess) {
        OSAddAtomic64(1, &gMdPrepareFailed);
        IOLog("PhxBringup: host import prepare -> 0x%x: pid %d, %llu bytes at 0x%llx\n",
              r, pid, (unsigned long long)size, (unsigned long long)va);
        md->release();
        return r;
    }
    hostUsed += size;
    OSAddAtomic64((SInt64)size, &gHostUsedTotal);
    const uint32_t gen = __atomic_add_fetch(&gGenSeq, 1, __ATOMIC_RELAXED);
    bos[h] = Bo{md, size, 2, 0, nullptr, true, gen};
    {
        const SInt64 live = OSAddAtomic64(1, &gLiveBos) + 1;
        if (live > gBoHwm) gBoHwm = live;
    }
    phxTrace(TR_BO_CREATE, cid, h, gen, size, 2, 0);
    a->scalarOutput[0] = h;
    a->scalarOutput[1] = size;
    a->scalarOutput[2] = 0;
    a->scalarOutput[3] = 0;
    return kIOReturnSuccess;
}

// PHXN_SEL_BOIMPORTPHYS (ABI 1.13): the same kind of BO as the host import, but over pages named by physical address.
// This is what the scan-out carve-out needs: its CPU mapping is a BAR window (phys 0x782000000 is reached at BAR
// 0x8b2000000), so vmMap() built from a host import pointed the GPU at the BAR address instead of the memory DCN
// scans, and every "successful" copy landed nowhere. in: [0] phys [1] size (page aligned) [2] flags 0 [3] GPU VA 0;
// out: [0] handle [1] size [2] 0 [3] bits.
// BOIMPORTPHYS must not be a window into arbitrary physical memory. PhxAMDFB advertises the two carve-out buffers it
// owns (phx-carve-phys-0/1 + phx-carve-size) while debug.phxfb_carveout is on; only a range inside one of them may be
// imported. Without those properties the selector refuses.
static bool phxCarveHit(OSNumber *n, uint64_t phys, uint64_t size, uint64_t total) {
    // The client imports a page-rounded span; carve-out size is fRowBytes*fHeight, not page aligned, so round the
    // allowed length up instead of rejecting the last two kilobytes.
    const uint64_t cap = (total + 4095) & ~4095ull;
    if (!n || !cap || size > cap) return false;
    const uint64_t base = n->unsigned64BitValue();
    return phys >= base && (phys - base) <= cap - size;
}

static bool phxCarveRangeAllowed(uint64_t phys, uint64_t size) {
    OSDictionary *m = IOService::serviceMatching("PhxAMDFB");
    if (!m) return false;
    OSIterator *it = IOService::getMatchingServices(m);
    m->release();
    if (!it) return false;
    bool ok = false;
    if (IOService *fb = OSDynamicCast(IOService, it->getNextObject())) {
        OSNumber *total = OSDynamicCast(OSNumber, fb->getProperty("phx-carve-size"));
        const uint64_t n = total ? total->unsigned64BitValue() : 0;
        ok = phxCarveHit(OSDynamicCast(OSNumber, fb->getProperty("phx-carve-phys-0")), phys, size, n) ||
             phxCarveHit(OSDynamicCast(OSNumber, fb->getProperty("phx-carve-phys-1")), phys, size, n);
    }
    it->release();
    return ok;
}

IOReturn IOAccelPhxNativeClient::doBoImportPhys(IOExternalMethodArguments *a) {
    if (!shape(a, 4, 4, 0, 0))
        return kIOReturnBadArgument;
    const uint64_t phys = a->scalarInput[0], size = a->scalarInput[1];
    if (!phys || !size || (phys & 4095) || (size & 4095) || a->scalarInput[2] || a->scalarInput[3] ||
        !phxRangeFits(phys, size, ~0ull))
        return kIOReturnBadArgument;
    if (!phxCarveRangeAllowed(phys, size))
        return kIOReturnNotPermitted;
    const int pid = proc_selfpid();
    if (size > kHostMaxBo || !phxRangeFits(hostUsed, size, kHostCap)) {
        OSAddAtomic64(1, &gHostRefused);
        IOLog("PhxBringup: carve-out import refused: pid %d wants %llu bytes, used %llu of %llu, max one %llu\n",
              pid, (unsigned long long)size, (unsigned long long)hostUsed,
              (unsigned long long)kHostCap, (unsigned long long)kHostMaxBo);
        return kIOReturnNoMemory;
    }
    uint32_t h = 1;
    while (h < PHXN_MAX_BOS && bos[h].md)
        h++;
    if (h >= PHXN_MAX_BOS) {
        OSAddAtomic64(1, &gBoSlotsFull);
        IOLog("PhxBringup: BO handle table full (%u slots): pid %d wants a carve-out import of %llu bytes\n",
              PHXN_MAX_BOS, pid, (unsigned long long)size);
        return kIOReturnNoResources;
    }
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
    if (!md) {
        OSAddAtomic64(1, &gMdAllocFailed);
        IOLog("PhxBringup: carve-out descriptor failed: pid %d, %llu bytes at phys 0x%llx\n",
              pid, (unsigned long long)size, (unsigned long long)phys);
        return kIOReturnNoMemory;
    }
    const IOReturn r = md->prepare();
    if (r != kIOReturnSuccess) {
        OSAddAtomic64(1, &gMdPrepareFailed);
        IOLog("PhxBringup: carve-out prepare -> 0x%x: pid %d, %llu bytes at phys 0x%llx\n",
              r, pid, (unsigned long long)size, (unsigned long long)phys);
        md->release();
        return r;
    }
    hostUsed += size;
    OSAddAtomic64((SInt64)size, &gHostUsedTotal);
    const uint32_t gen = __atomic_add_fetch(&gGenSeq, 1, __ATOMIC_RELAXED);
    bos[h] = Bo{md, size, 2, 0, nullptr, true, gen};
    {
        const SInt64 live = OSAddAtomic64(1, &gLiveBos) + 1;
        if (live > gBoHwm) gBoHwm = live;
    }
    phxTrace(TR_BO_CREATE, cid, h, gen, size, 2, 0);
    a->scalarOutput[0] = h;
    a->scalarOutput[1] = size;
    a->scalarOutput[2] = 0;
    a->scalarOutput[3] = 0;
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doGemVa(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 0, sizeof(phxn_gem_va), 0))
        return kIOReturnBadArgument;
    const phxn_gem_va *v = static_cast<const phxn_gem_va *>(a->structureInput);
    if (v->_pad || v->vm_timeline_point || v->vm_timeline_syncobj_out || v->num_syncobj_handles ||
        v->input_fence_syncobj_handles)
        return kIOReturnBadArgument;
    if (v->handle == 0 || (v->flags & PHX_AMDGPU_VM_PAGE_PRT))
        return kIOReturnUnsupported;
    if (v->operation == PHX_AMDGPU_VA_OP_CLEAR || v->operation == PHX_AMDGPU_VA_OP_REPLACE)
        return kIOReturnUnsupported;
    if (v->operation != PHX_AMDGPU_VA_OP_MAP && v->operation != PHX_AMDGPU_VA_OP_UNMAP)
        return kIOReturnBadArgument;
    Bo *b = findBo(v->handle);
    if (!b)
        return kIOReturnNotFound;
    if (!vaCanonical(v->va_address))
        return kIOReturnBadArgument;
    const uint64_t va = v->va_address & kVaMask;
    if (((v->va_address | v->offset_in_bo | v->map_size) & 4095) || v->map_size == 0)
        return kIOReturnBadArgument;
    if (va < 0x10000 || !phxRangeFits(va, v->map_size, 1ull << 48))
        return kIOReturnBadArgument;
    if (!phxRangeFits(v->offset_in_bo, v->map_size, b->size))
        return kIOReturnBadArgument;

    if (v->operation == PHX_AMDGPU_VA_OP_MAP) {
        const bool hardware = owner->gpuReady();
        if (!hardware && (vmid || !owner->debugEnabled())) return kIOReturnNotReady;
        // Retire deferred unmaps opportunistically; they must block only a MAP that lands on their own VA (the
        // overlap check below returns Busy for that range). Blocking every MAP until the GPU retires the fence made
        // every BO_CREATE fail while a frame ran longer than the retry window (WebKit.GPU / iconservicesagent:
        // VK_ERROR_OUT_OF_DEVICE_MEMORY -> failed command buffers -> black tiles in Safari).
        if (pendingUnmaps) retireMappings(owner->gpuRetired());
        int freei = -1;
        for (int i = 0; i < kMaxMaps; i++) {
            if (!maps[i].used) {
                if (freei < 0)
                    freei = i;
                continue;
            }
            // A pre-adoption mock mapping has no PTE. Require unmap/remap.
            if (hardware && !vmid) return kIOReturnNotReady;
            if (va < maps[i].va + maps[i].size && maps[i].va < va + v->map_size)
                return maps[i].retireSeq ? kIOReturnBusy : kIOReturnBadArgument;
        }
        if (freei < 0) {
            OSAddAtomic64(1, &gMapSlotsFull);
            IOLog("PhxBringup: GPUVM map table full (%d slots): pid %d wants %llu bytes at 0x%llx\n",
                  kMaxMaps, proc_selfpid(), (unsigned long long)v->map_size, (unsigned long long)va);
            return kIOReturnNoMemory;
        }
        maps[freei] = Map{true, v->handle, va, v->map_size, v->offset_in_bo, v->flags, 0};
        {
            const SInt64 n = OSAddAtomic64(1, &gMapSlotsUsed) + 1;
            if (n > gMapHwm) gMapHwm = n;
        }
        if (hardware) {
            const IOReturn r = ensureVmid() ? owner->vmMap(vmid, va, b->md, v->offset_in_bo, v->map_size) : kIOReturnNoResources;
            if (r != kIOReturnSuccess) {
                if (r != kIOReturnTimeout) {
                    maps[freei].used = false;
                    OSAddAtomic64(-1, &gMapSlotsUsed);
                }
                phxTrace(TR_BO_MAP, cid, v->handle, b->gen, v->map_size, b->domain, r, va);
                return r;
            }
        }
        phxTrace(TR_BO_MAP, cid, v->handle, b->gen, v->map_size, b->domain, 0, va);
        return kIOReturnSuccess;
    }
    for (int i = 0; i < kMaxMaps; i++) {
        if (maps[i].used && maps[i].handle == v->handle && maps[i].va == va && maps[i].size == v->map_size) {
            if (maps[i].retireSeq) return kIOReturnSuccess;
            if (lastSeq && owner->gpuRetired() < lastSeq) {
                maps[i].retireSeq = lastSeq;
                ++pendingUnmaps;
                phxTrace(TR_DEFERRED, cid, v->handle, b->gen, v->map_size, b->domain, (int32_t)lastSeq, va);
                return kIOReturnSuccess;
            }
            if (vmid) {
                const IOReturn r = owner->vmUnmap(vmid, va, v->map_size);
                if (r != kIOReturnSuccess) {
                    phxTrace(TR_BO_UNMAP, cid, v->handle, b->gen, v->map_size, b->domain, r);
                    return r;
                }
            }
            maps[i].used = false;
            OSAddAtomic64(-1, &gMapSlotsUsed);
            phxTrace(TR_BO_UNMAP, cid, v->handle, b->gen, v->map_size, b->domain, 0);
            return kIOReturnSuccess;
        }
    }
    return kIOReturnBadArgument;
}

IOReturn IOAccelPhxNativeClient::doCtx(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 0, sizeof(phxn_ctx), sizeof(phxn_ctx)))
        return kIOReturnBadArgument;
    phxn_ctx in, out;
    bcopy(a->structureInput, &in, sizeof(in));
    bzero(&out, sizeof(out));
    if (in.op == PHX_AMDGPU_CTX_OP_ALLOC_CTX) {
        uint32_t id = 1;
        while (id <= PHXN_MAX_CTX && ctx[id])
            id++;
        if (id > PHXN_MAX_CTX)
            return kIOReturnNoResources;
        ctx[id] = true;
        out.op = id;
    } else if (in.op == PHX_AMDGPU_CTX_OP_FREE_CTX) {
        if (in.ctx_id == 0 || in.ctx_id > PHXN_MAX_CTX || !ctx[in.ctx_id])
            return kIOReturnNotFound;
        ctx[in.ctx_id] = false;
    } else if (in.op != PHX_AMDGPU_CTX_OP_QUERY_STATE2) {
        return kIOReturnBadArgument;
    }
    bcopy(&out, a->structureOutput, sizeof(out));
    return kIOReturnSuccess;
}

bool IOAccelPhxNativeClient::ibCovered(uint64_t vaCanon, uint64_t bytes) {
    uint64_t cur = vaCanon & kVaMask;
    const uint64_t end = cur + bytes;
    while (cur < end) {
        bool ok = false;
        for (int i = 0; i < kMaxMaps; i++) {
            const Map &mp = maps[i];
            if (mp.used && !mp.retireSeq && (mp.flags & PHX_AMDGPU_VM_PAGE_EXECUTABLE) && cur >= mp.va && cur < mp.va + mp.size) {
                cur = mp.va + mp.size < end ? mp.va + mp.size : end;
                ok = true;
                break;
            }
        }
        if (!ok)
            return false;
    }
    return true;
}

IOReturn IOAccelPhxNativeClient::doSubmit(IOExternalMethodArguments *a) {
    if (a->scalarInputCount != 0 || a->scalarOutputCount != 1 || a->structureOutputSize != 0 ||
        a->structureInputDescriptor || a->structureInputSize < 64 ||
        a->structureInputSize > 32 + 32 * PHXN_MAX_IBS)
        return kIOReturnBadArgument;
    const uint8_t *in = static_cast<const uint8_t *>(a->structureInput);
    phxn_cs_in h;
    bcopy(in, &h, sizeof(h));
    if (h.abi != PHXN_ABI_VERSION || h.num_ibs < 1 || h.num_ibs > PHXN_MAX_IBS ||
        a->structureInputSize != sizeof(h) + h.num_ibs * sizeof(phxn_cs_ib) || h.reserved != 0 ||
        (h.flags & ~PHXN_CS_HAS_FENCE))
        return kIOReturnBadArgument;
    if (h.ctx_id == 0 || h.ctx_id > PHXN_MAX_CTX || !ctx[h.ctx_id])
        return kIOReturnNotFound;

    uint32_t ipType = 0;
    for (uint32_t i = 0; i < h.num_ibs; i++) {
        phxn_cs_ib ib;
        bcopy(in + sizeof(h) + i * sizeof(ib), &ib, sizeof(ib));
        if (ib.ip_type == PHX_AMDGPU_HW_IP_VCN_DEC || ib.ip_type == PHX_AMDGPU_HW_IP_VCN_ENC)
            return kIOReturnUnsupported;   // 780M-Audit V3: video has its own route (selector 41), never GFX/COMPUTE
        if (ib._pad || (ib.ip_type != PHX_AMDGPU_HW_IP_GFX && ib.ip_type != PHX_AMDGPU_HW_IP_COMPUTE) || ib.ip_instance != 0 || ib.ring != 0)
            return kIOReturnBadArgument;
        if (i == 0) ipType = ib.ip_type;
        else if (ib.ip_type != ipType)
            return kIOReturnBadArgument;   // GPU-02: one type per submission, no rerouting by the first IB
        if (ib.ib_bytes == 0 || (ib.ib_bytes & 3) || ib.ib_bytes > 0xFFFFFu * 4)
            return kIOReturnBadArgument;
        if (!vaCanonical(ib.va_start) || (ib.va_start & 3))
            return kIOReturnBadArgument;
        if (ib.flags & (PHX_AMDGPU_IB_FLAG_CE | PHX_AMDGPU_IB_FLAG_RESET_GDS_MAX_WAVE_ID | PHX_AMDGPU_IB_FLAGS_SECURE |
                        PHX_AMDGPU_IB_FLAG_EMIT_MEM_SYNC))
            return kIOReturnUnsupported;
        if (ib.flags & ~static_cast<uint32_t>(PHX_AMDGPU_IB_FLAG_PREAMBLE | PHX_AMDGPU_IB_FLAG_PREEMPT |
                                              PHX_AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE))
            return kIOReturnBadArgument;
        if (!ibCovered(ib.va_start, ib.ib_bytes))
            return kIOReturnBadArgument;
    }

    Bo *fb = nullptr;
    if (h.flags & PHXN_CS_HAS_FENCE) {
        fb = findBo(h.fence_handle);
        if (!fb)
            return kIOReturnNotFound;
        if (!fb->kva || (h.fence_offset & 7) || static_cast<uint64_t>(h.fence_offset) + 8 > fb->size)
            return kIOReturnBadArgument;   // the kernel writes the fence: not into a host import
    } else if (h.fence_handle || h.fence_offset) {
        return kIOReturnBadArgument;
    }

    if (owner->gpuReady()) {
        // Real mappings already allocated the context. Never bind empty
        // tables for an IB covered only by mock bookkeeping.
        if (!vmid) return kIOReturnNotReady;
        uint64_t va[PHXN_MAX_IBS];
        uint32_t dw[PHXN_MAX_IBS];
        for (uint32_t i = 0; i < h.num_ibs; i++) {
            phxn_cs_ib ib;
            bcopy(in + sizeof(h) + i * sizeof(ib), &ib, sizeof(ib));
            va[i] = ib.va_start & kVaMask;
            dw[i] = ib.ib_bytes / 4;
        }
        // log the IBs RADV sends (first 96 dwords each) for bring-up: a client's first submissions only, as every
        // WindowServer frame dumped its IBs and the log held nothing else (2026-10-20)
        if (owner->debugEnabled() && emitted < 4) {
            for (uint32_t i = 0; i < h.num_ibs; i++) {
                for (int m = 0; m < kMaxMaps; m++) {
                    if (!maps[m].used || maps[m].retireSeq || va[i] < maps[m].va || va[i] >= maps[m].va + maps[m].size)
                        continue;
                    Bo *bo = findBo(maps[m].handle);
                    if (!bo || !bo->kva)
                        break;
                    const uint32_t *d = reinterpret_cast<const uint32_t *>(bo->kva + maps[m].off + (va[i] - maps[m].va));
                    const uint64_t delta = va[i] - maps[m].va;
                    const uint64_t remaining = (maps[m].size - delta) / sizeof(uint32_t);
                    uint32_t cnt = dw[i] < 96 ? dw[i] : 96;
                    if (remaining < cnt) cnt = static_cast<uint32_t>(remaining);
                    for (uint32_t j = 0; j < cnt; j += 8)
                        IOLog("PhxIB %u.%u +%02x: %08x %08x %08x %08x %08x %08x %08x %08x\n", (unsigned)(emitted + 1), i, j,
                              d[j], j + 1 < cnt ? d[j + 1] : 0, j + 2 < cnt ? d[j + 2] : 0, j + 3 < cnt ? d[j + 3] : 0,
                              j + 4 < cnt ? d[j + 4] : 0, j + 5 < cnt ? d[j + 5] : 0, j + 6 < cnt ? d[j + 6] : 0,
                              j + 7 < cnt ? d[j + 7] : 0);
                    break;
                }
            }
        }
        flushBos();
        uint64_t seq = 0;
        phxn_cs_ib ib0;
        bcopy(in + sizeof(h), &ib0, sizeof(ib0));
        retireFences(owner->gpuRetired());
        PhxPendingFence *pending = fb ? static_cast<PhxPendingFence *>(IOMallocZero(sizeof(PhxPendingFence))) : nullptr;
        if (fb && !pending)
            return kIOReturnNoMemory;
        const IOReturn r = owner->gpuSubmit(vmid, ipType == PHX_AMDGPU_HW_IP_GFX, va, dw, h.num_ibs, &seq, cid);
        if (r != kIOReturnSuccess) {
            if (pending)
                IOFree(pending, sizeof(*pending));
            return r;
        }
        lastSeq = seq;
        emitted = seq;   // externalMethod already holds `lock`
        snapshotIb(seq, va[0], dw[0]);
        phxTrace(TR_SUBMIT, cid, 0, 0, seq, ipType == PHX_AMDGPU_HW_IP_GFX ? 1 : 2, (int32_t)dw[0]);
        if (fb) {
            fb->md->retain();
            *pending = PhxPendingFence{seq, fb->kva + h.fence_offset, fb->md, nullptr};
            pendingFences.append(pending);
        }
        a->scalarOutput[0] = seq;
        return kIOReturnSuccess;
    }
    // E1: no GPU behind the call. GPU-05: only an explicit debug/test mode may report a simulated success; a real
    // client must see not-ready instead of a fence that no engine will ever signal.
    if (!owner->debugEnabled())
        return kIOReturnNotReady;
    uint64_t seq = 0;
    const IOReturn next = owner->nextMockSequence(&seq);
    if (next != kIOReturnSuccess)
        return next;
    emitted = seq;
    if (fb)
        bcopy(&seq, fb->kva + h.fence_offset, sizeof(seq));
    a->scalarOutput[0] = seq;
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doDbgSmu(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 2, 2, 0, 0) || a->scalarInput[1] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    switch (a->scalarInput[0]) {
    case PHX_PPSMC_TestMessage:
    case PHX_PPSMC_GetPmfwVersion:
    case PHX_PPSMC_GetDriverIfVersion:
    case PHX_PPSMC_GetEnabledSmuFeatures:
    case PHX_PPSMC_AllowGfxOff:
    case PHX_PPSMC_DisallowGfxOff:
    case PHX_PPSMC_EnableGfxImu:
    case PHX_PPSMC_GetGfxclkFrequency:
    case PHX_PPSMC_GetFclkFrequency:
    case PHX_PPSMC_SetHardMinGfxClk:
    case PHX_PPSMC_SetSoftMaxGfxClk:
    case PHX_PPSMC_SetHardMinFclkByFreq:
    case PHX_PPSMC_SetSoftMaxFclkByFreq:
    case PHX_PPSMC_SetHardMinSocclkByFreq:
    case PHX_PPSMC_SetSoftMaxSocclkByFreq:
        break;
    default:
        return kIOReturnNotPermitted;
    }
    uint32_t resp = 0, after = 0;
    IOReturn r = owner->smuMessage(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]),
                                   &resp, &after);
    a->scalarOutput[0] = resp;
    a->scalarOutput[1] = after;
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgPspRing(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 2, 4, 0, 0))
        return kIOReturnBadArgument;
    uint64_t out[4] = {0, 0, 0, 0};
    IOReturn r = owner->pspRing(static_cast<uint32_t>(a->scalarInput[0]), a->scalarInput[1], out);
    for (int i = 0; i < 4; i++)
        a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgVramRead(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (a->scalarInputCount != 2 || a->scalarOutputCount != 0 || a->structureInputSize != 0)
        return kIOReturnBadArgument;
    uint64_t off = a->scalarInput[0], count = a->scalarInput[1];
    if (count < 1 || count > 256 || off > 0xFFFFFFFFull || a->structureOutputSize != count * 4)
        return kIOReturnBadArgument;
    return owner->vramRead(static_cast<uint32_t>(off), static_cast<uint32_t>(count),
                           static_cast<uint32_t *>(a->structureOutput));
}

IOReturn IOAccelPhxNativeClient::doDbgPspSubmit(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 1, 4, 0, 0) || a->scalarInput[0] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    uint64_t out[4] = {0, 0, 0, 0};
    IOReturn r = owner->pspSubmit(static_cast<uint32_t>(a->scalarInput[0]), out);
    for (int i = 0; i < 4; i++)
        a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgFwStage(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (a->scalarInputCount != 1 || a->scalarOutputCount != 0 || a->structureOutputSize != 0)
        return kIOReturnBadArgument;
    if (a->structureInputDescriptor || !a->structureInput || a->structureInputSize == 0 ||
        a->structureInputSize > 4096 || a->scalarInput[0] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    return owner->fwStage(static_cast<uint32_t>(a->scalarInput[0]), a->structureInput, a->structureInputSize);
}

IOReturn IOAccelPhxNativeClient::doDbgLoadIpFw(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 3, 4, 0, 0) || a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull ||
        a->scalarInput[2] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    uint64_t out[4] = {0, 0, 0, 0};
    IOReturn r = owner->loadIpFw(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]),
                                 static_cast<uint32_t>(a->scalarInput[2]), out);
    for (int i = 0; i < 4; i++)
        a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgPspCtl(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 2, 4, 0, 0) || a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    uint64_t out[4] = {0, 0, 0, 0};
    IOReturn r = owner->pspCtl(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]), out);
    for (int i = 0; i < 4; i++)
        a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgPspRaw(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 7, 4, 0, 0))
        return kIOReturnBadArgument;
    uint32_t w[6];
    for (int i = 0; i < 6; i++)
        w[i] = static_cast<uint32_t>(a->scalarInput[i + 1]);
    uint64_t out[4] = {0, 0, 0, 0};
    IOReturn r = owner->pspRaw(static_cast<uint32_t>(a->scalarInput[0]), w, out);
    for (int i = 0; i < 4; i++)
        a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgWriteReg(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 2, 1, 0, 0) || a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    uint32_t rb = 0;
    IOReturn r = owner->writeReg(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]), &rb);
    a->scalarOutput[0] = rb;
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgVramWrite(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 2, 0, 0, 0) || a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    return owner->vramWrite(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]));
}

IOReturn IOAccelPhxNativeClient::doDbgDoorbell(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 3, 0, 0, 0))
        return kIOReturnBadArgument;
    return owner->doorbellWrite(a->scalarInput[0], a->scalarInput[1] | (a->scalarInput[2] << 32));
}

IOReturn IOAccelPhxNativeClient::doDbgSysMem(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 3, 2, 0, 0))
        return kIOReturnBadArgument;
    return owner->sysMem(a->scalarInput[0], a->scalarInput[1], a->scalarInput[2], &a->scalarOutput[0], &a->scalarOutput[1]);
}

IOReturn IOAccelPhxNativeClient::doDbgAdoptQueue(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 6, 0, 0, 0))
        return kIOReturnBadArgument;
    return owner->adoptQueue(a->scalarInput);
}

IOReturn IOAccelPhxNativeClient::doDbgClaim(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 1, 0, 0, 0) || a->scalarInput[0] != 1)
        return kIOReturnBadArgument;
    return owner->claimAccel();
}

// Write back and invalidate the CPU caches over every BO: CPU-written data must be in memory before the GPU reads
// it, and the CPU must not read stale lines after the GPU wrote. Coarse: WindowServer's BOs (full-screen surfaces
// among them) made this its hottest loop, hence debug.phxbos_flush.
void IOAccelPhxNativeClient::flushBos() {
    const int mode = gBosFlush;
    if (!mode)
        return;
    uint64_t bytes = 0;
    for (uint32_t h = 1; h < PHXN_MAX_BOS; h++) {
        if (!bos[h].kva)   // host imports: the CPU's own pages, which the GPU reads and writes snooped
            continue;
        const uint8_t *p = bos[h].kva;
        if (mode == 1) {
            for (uint64_t o = 0; o < bos[h].size; o += 64)
                __asm__ __volatile__("clflushopt (%0)" ::"r"(p + o) : "memory");
        } else {
            for (uint64_t o = 0; o < bos[h].size; o += 64)
                __asm__ __volatile__("clflush (%0)" ::"r"(p + o) : "memory");
        }
        bytes += bos[h].size;
    }
    __asm__ __volatile__("mfence" ::: "memory");
    OSAddAtomic64((SInt64)bytes, &gBosFlushBytes);
}

// WindowServer's composite marks for PhxAccel: the swap of a surface marked pending waits in NMXAccel until it is marked
// ready (nvSurfWaitReady), so WindowServer need not wait for each composite itself (commitAndWaitUntilSubmitted held
// its main thread ~1.7 ms a frame, 2026-10-26). They reached NMXAccel through NVIDIA's RM escape before; here the
// accelerator's own entry (callPlatformFunction "nvSurfVram", NVRM_ESC_SURF_DIRTY with the GPU-mark plane bit) takes
// them. The accelerator checks the caller is WindowServer.
struct PhxSurfShareEsc {   // NVRMSurfShareEsc, src/phxaccel/nvrm_surfshare_abi.h (version 2)
    uint32_t version, surfaceID, plane, hClient, hSrcClient, hSrcMemory, status, pad;
    uint64_t size;
};
static_assert(sizeof(PhxSurfShareEsc) == 40, "NVRMSurfShareEsc layout");
IOReturn IOAccelPhxNativeClient::doSurfGpuMark(IOExternalMethodArguments *a) {
    if (!shape(a, 2, 1, 0, 0))
        return kIOReturnBadArgument;
    static IOService *accel;
    static const OSSymbol *fn;
    if (!accel || accel->isInactive()) {
        if (accel) {
            accel->release();
            accel = nullptr;
        }
        IOService *s = IOService::copyMatchingService(IOService::serviceMatching("NMXAccel"));
        if (s && !OSCompareAndSwapPtr(nullptr, s, (void *volatile *)&accel))
            s->release();
        if (!accel)
            return kIOReturnNotFound;
    }
    if (!fn) {
        const OSSymbol *f = OSSymbol::withCStringNoCopy("nvSurfVram");
        if (f && !OSCompareAndSwapPtr(nullptr, (void *)f, (void *volatile *)&fn))
            f->release();
        if (!fn)
            return kIOReturnNoMemory;
    }
    PhxSurfShareEsc e{};
    e.version = 2;
    e.surfaceID = static_cast<uint32_t>(a->scalarInput[0]);
    e.plane = 0x80000000u | (a->scalarInput[1] ? 1u : 0u);   // NVRM_SS_PLANE_GPU_MARK | pending
    e.status = 0x80000002u;                                    // NVRM_SS_OFF unless the accelerator answers
    const IOReturn r = accel->callPlatformFunction(fn, false, &e, task, reinterpret_cast<void *>(0xE3), nullptr);   // NVRM_ESC_SURF_DIRTY
    a->scalarOutput[0] = r == kIOReturnSuccess ? e.status : 0x80000002u;
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doWaitSeq(IOExternalMethodArguments *a) {
    if (!hello)
        return kIOReturnNotReady;
    if (!shape(a, 3, 3, 0, 0))
        return kIOReturnBadArgument;
    IOLockLock(lock);
    if (closing) {
        IOLockUnlock(lock);
        return kIOReturnNotOpen;
    }
    uint64_t target = a->scalarInput[0];
    const uint64_t em = emitted;
    IOLockUnlock(lock);
    if (target == PHXN_SEQ_LAST)
        target = em;
    if (target > em)
        return kIOReturnBadArgument;
    if (owner->gpuReady()) {
        // E8: poll the RELEASE_MEM fence the adopted queue writes after each submission
        uint64_t timeout = a->scalarInput[1];
        if (timeout > PHXN_WAIT_CAP_NS)
            timeout = PHXN_WAIT_CAP_NS;
        uint64_t retired = 0;
        if (!owner->readRetired(&retired))
            retired = owner->gpuRetired();
        for (uint64_t waited = 0; retired < target && waited < timeout; ) {
            if (waited < 100000ull) {
                // Short wait (< 100 us): fast poll keeps sub-100-us completions low latency.
                IODelay(50);
                waited += 50000ull;
            } else if (waited < 2000000ull) {
                // Longer waits sleep in 200 us slices (IOLockSleepDeadline, same mechanism as the flip wait in
                // PhxAccel): the old 1 ms busy-spin burned up to 1 ms of CPU per fence wait on every caller
                // (WindowServer 31% sys, WebKit.GPU 52% sys with hundreds of waits per second).
                uint64_t step = 200000ull;
                if (step > timeout - waited) step = timeout - waited;
                owner->fenceWaitSleep(step);
                waited += step;
            } else {
                IOSleep(1);
                waited += 1000000ull;
            }
            if (!owner->readRetired(&retired))
                retired = owner->gpuRetired();
        }
        if (retired >= target) {
            // drop CPU cache lines so the CPU sees what the GPU wrote; under the lock, as another thread of the same
            // client (WindowServer) freed a BO mid-flush and the walk dereferenced its NULL descriptor (panic 2026-10-20)
            IOLockLock(lock);
            flushBos();
            retireFences(retired);
            IOLockUnlock(lock);
        }
        a->scalarOutput[0] = retired < target;
        a->scalarOutput[1] = retired;
        a->scalarOutput[2] = em;
        return kIOReturnSuccess;
    }
    a->scalarOutput[0] = 0;   // not busy: E1 retires every submission at once
    a->scalarOutput[1] = em;
    a->scalarOutput[2] = em;
    return kIOReturnSuccess;
}
