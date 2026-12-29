/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#include "../nvrm_off.h"
#include "../../amd/phx_platform.h"
#ifdef NMX_ACCEL
// NMXAccel: this accelerator built for the AMD and Intel GPUs that NMXGPU drives (see nmx_accel_names.h)
#include "nmx_accel_names.h"
#endif
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <pexpert/pexpert.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IORangeAllocator.h>
#include "../phxcommon/PhxHardwareOps.h"
#include "IOAccelerator.h"
#include "IOGraphicsAccelerator2.h"
#include "IOAccelEventMachineFast2.h"
#include "IOAccelLegacyDisplayMachine.h"
#include "IOAccelTask.h"
#include "IOAccelMemoryMap.h"
#include "../nvrm_gpuva_abi.h"
#include "../../phxcommon/PhxSurfaceTracker.h"

// defined in phxfb.cpp: the scan-out side, reachable from this accelerator's proxy even when WindowServer's sandbox
// refuses to open the framebuffer itself
extern "C" int phxGpuCopyWanted();
extern "C" bool phxPublishGpuSurface(IOService *, uint32_t, uint64_t, uint64_t, uint64_t, uint32_t);
extern "C" bool phxSetScanPixelFormat(uint32_t pixelFormat);
extern "C" void phxSetScanSurface(uint32_t id);
extern "C" int  phxUcScanoutInfo(void *out, size_t sz);
extern "C" int  phxUcFlipNow();
extern "C" int  phxUcFlipNowFormat(uint32_t pixelFormat);
extern "C" int  phxUcScanSurfaces(uint64_t *out, size_t count);
extern "C" IOReturn phxUcSetDmaBusy(int buf, int busy, uint32_t source);
extern "C" IOReturn phxUcSetGpuReady(int ready);
extern "C" uint32_t phxScanSurface();
extern "C" uint32_t phxPrevScanSurface();
extern "C" IOMemoryDescriptor *phxUcBufferMemory(uint32_t idx);
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

// The Firebat U6C EC lives at a fixed MMIO window and is only safe to touch on the captured machine, opted in with
// -phxfirebat. Every path below goes through this gate first.
static bool phxFirebatECEnabled(IOPCIDevice *pci) {
    int enabled = 0;
    return PE_parse_boot_argn("-phxfirebat", &enabled, sizeof enabled) && pci && phx_is_firebat_u6c(
        pci->configRead16(0), pci->configRead16(2), pci->configRead8(8),
        pci->configRead16(0x2c), pci->configRead16(0x2e));
}
class NVMemoryMap;
static unsigned long long nvAccelGpuVaAlloc(IOAccelMemoryMap *map,
                                           unsigned long long len, unsigned long long align);
static void               nvAccelGpuVaFree(IOAccelMemoryMap *map);
static bool               nvAccelFlipTo(IOAccelResource2 *res);
static bool               nvAccelCopyToScanout(IOAccelResource2 *res);
void                      nvAccelSwapProbe(IOAccelResource2 *a1, IOAccelResource2 *a2);
bool                      nvAccelResHasContent(IOAccelResource2 *res);
static void               nvAccelWriteStamp(int index, unsigned int value);
struct NVSurfReadLease {
    unsigned int id = 0;
    bool held = false;
    bool acquire(unsigned int surfaceID);
    void release();
    ~NVSurfReadLease() { release(); }
};
#ifdef NMX_ACCEL
#define NV_LOG_TAG "NMXAccel: "
#else
#define NV_LOG_TAG "NVAccel: "
#endif
#define ALOG(fmt, ...) do { kprintf(NV_LOG_TAG fmt "\n", ##__VA_ARGS__); IOLog(NV_LOG_TAG fmt "\n", ##__VA_ARGS__); } while (0)
#include <libkern/c++/OSSymbol.h>
#include "nvrm_vram_abi.h"
#include <IOKit/IODeviceMemory.h>
#include "tahoe_fwd.h"   // macOS 26: inherited slots Apple no longer exports, forwarded through its vtables
#include "nvaccel_stubs.h"
#ifndef NMX_ACCEL
#include "nvkms-kapi.h"
#endif
#include <sys/sysctl.h>
#include <libkern/OSAtomic.h>
extern "C" {   // kern/thread_call.h and kern/clock.h clash with the family headers here, so the KPIs are declared by hand
struct thread_call *thread_call_allocate(void (*func)(void *, void *), void *param0);
int thread_call_enter_delayed(struct thread_call *call, uint64_t deadline);
void clock_interval_to_deadline(uint32_t interval, uint32_t scale_factor, uint64_t *result);
uint64_t mach_absolute_time(void);
void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
void proc_selfname(char *buf, int size);
}
static volatile SInt64 gCntVmAlloc, gCntVmAllocBytes, gCntVmDealloc, gCntVmDeallocBytes, gCntVmRefused,
                       gCntResNew, gCntResFree, gCntMapCommit, gCntMapRelease, gCntMapFree;
static void nvaccelInstallSysctl(void);
static void nvaccelRemoveSysctl(void);
static int gNvAccelArmed = 0;
// 1 once the headless check restored the plugin name without arming (no NVIDIA display head). The Metal plugin reads it:
// a headless GPU hands frames to another GPU's WindowServer through system memory, so IOSurfaces must be copied out.
static int gNvHeadless = 0;
#ifdef NMX_ACCEL
SYSCTL_INT(_debug, OID_AUTO, nmxaccel_headless, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gNvHeadless, 0,
           "1 = AMD/Intel Metal device for apps; frames are copied to the framebuffer WindowServer draws");
static int gNmxAccelStage = 0;
static volatile int gNmxAccelStageOidRegistered = 0;
static volatile SInt32 gNmxAccelStartStep = 0;
static volatile SInt32 gNmxAccelStartIndex = -1;
static volatile SInt32 gNmxAccelStartActive = 0;
SYSCTL_INT(_debug, OID_AUTO, nmxaccel_stage, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gNmxAccelStage, 0,
           "PhxAccel matching/start progress; 0=idle, 1-4=probe, 8-9=refused, 10-22=start, 23=success, 24=failure");
SYSCTL_INT(_debug, OID_AUTO, nmxaccel_start_step, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, (int *)&gNmxAccelStartStep, 0,
           "Current detailed PhxAccel::start substep; see nmxaccel-start.log");
SYSCTL_INT(_debug, OID_AUTO, nmxaccel_start_index, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, (int *)&gNmxAccelStartIndex, 0,
           "Carrier index for debug.nmxaccel_start_step, or -1 when not carrier-specific");
static bool nvaccelRegisterStageOid()
{
    if (OSCompareAndSwap(0, 1, (volatile SInt32 *)&gNmxAccelStageOidRegistered)) {
        sysctl_register_oid(&sysctl__debug_nmxaccel_stage);
        sysctl_register_oid(&sysctl__debug_nmxaccel_start_step);
        sysctl_register_oid(&sysctl__debug_nmxaccel_start_index);
        return true;
    }
    return false;
}
static void nvaccelStage(SInt32 stage, const char *name)
{
    __atomic_store_n(&gNmxAccelStage, stage, __ATOMIC_RELEASE);
    ALOG("start checkpoint %d: %s", stage, name);
}
enum NmxAccelStartStep : SInt32 {
    kNmxStartEntry = 1,
    kNmxStartFamilyBegin = 2,
    kNmxStartFamilyReturned = 3,
    kNmxStartServiceRegisterBegin = 4,
    kNmxStartServiceRegisterReturned = 5,
    kNmxStartFanWorkerBegin = 6,
    kNmxStartFanWorkerReturned = 7,
    kNmxStartCarrierAllocBegin = 10,
    kNmxStartCarrierAllocReturned = 11,
    kNmxStartCarrierInitBegin = 12,
    kNmxStartCarrierInitReturned = 13,
    kNmxStartCarrierAttachBegin = 14,
    kNmxStartCarrierAttachReturned = 15,
    kNmxStartCarrierStartBegin = 16,
    kNmxStartCarrierStartReturned = 17,
    kNmxStartCarrierReady = 18,
    kNmxStartEnableHookBegin = 20,
    kNmxStartEnableHookReturned = 21,
    kNmxStartFramebufferSweepBegin = 22,
    kNmxStartFramebufferSweepReturned = 23,
    kNmxStartFramebufferMatchingBegin = 24,
    kNmxStartFramebufferMatchingReturned = 25,
    kNmxStartSysctlInstallBegin = 26,
    kNmxStartSysctlInstallReturned = 27,
    kNmxStartReturnTrue = 28,
    kNmxStartReturnFalse = 29,
    kNmxStartConfigRejected = 32,
    kNmxStartConfigReturned = 31,
    kNmxStartConfigBegin = 30,
};
static const char *nvaccelStartStepName(SInt32 step)
{
    switch (step) {
    case kNmxStartConfigBegin: return "config-begin";
    case kNmxStartConfigReturned: return "config-filled";
    case kNmxStartConfigRejected: return "config-rejected";
    case kNmxStartEntry: return "start entry";
    case kNmxStartFamilyBegin: return "IOGraphicsAccelerator2::start begin (includes family framebuffer sweep)";
    case kNmxStartFamilyReturned: return "IOGraphicsAccelerator2::start returned";
    case kNmxStartServiceRegisterBegin: return "accelerator registerService begin";
    case kNmxStartServiceRegisterReturned: return "accelerator registerService returned";
    case kNmxStartFanWorkerBegin: return "fan worker setup begin";
    case kNmxStartFanWorkerReturned: return "fan worker setup returned";
    case kNmxStartCarrierAllocBegin: return "carrier allocation begin";
    case kNmxStartCarrierAllocReturned: return "carrier allocation returned";
    case kNmxStartCarrierInitBegin: return "carrier init begin";
    case kNmxStartCarrierInitReturned: return "carrier init returned";
    case kNmxStartCarrierAttachBegin: return "carrier attach begin";
    case kNmxStartCarrierAttachReturned: return "carrier attach returned";
    case kNmxStartCarrierStartBegin: return "carrier start begin";
    case kNmxStartCarrierStartReturned: return "carrier start returned";
    case kNmxStartCarrierReady: return "carrier ready";
    case kNmxStartEnableHookBegin: return "enableFromHook begin";
    case kNmxStartEnableHookReturned: return "enableFromHook returned";
    case kNmxStartFramebufferSweepBegin: return "framebuffer sweep/count begin";
    case kNmxStartFramebufferSweepReturned: return "framebuffer sweep/count returned";
    case kNmxStartFramebufferMatchingBegin: return "PhxAMDFB matching begin";
    case kNmxStartFramebufferMatchingReturned: return "PhxAMDFB matching returned";
    case kNmxStartSysctlInstallBegin: return "accelerator sysctl install begin";
    case kNmxStartSysctlInstallReturned: return "accelerator sysctl install returned";
    case kNmxStartReturnTrue: return "start returning true";
    case kNmxStartReturnFalse: return "start returning false";
    default: return "unknown start substep";
    }
}
static void nvaccelStartStep(SInt32 step, SInt32 index = -1, const char *detail = nullptr)
{
    __atomic_store_n(&gNmxAccelStartIndex, index, __ATOMIC_RELEASE);
    __atomic_store_n(&gNmxAccelStartStep, step, __ATOMIC_RELEASE);
    if (detail) {
        if (index >= 0) ALOG("start substep: carrier[%d] %s", index, detail);
        else ALOG("start substep: %s", detail);
    } else if (index >= 0) {
        ALOG("start substep=%d index=%d: %s", step, index, nvaccelStartStepName(step));
    } else {
        ALOG("start substep=%d: %s", step, nvaccelStartStepName(step));
    }
}
#else
SYSCTL_INT(_debug, OID_AUTO, nvaccel_headless, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gNvHeadless, 0,
           "1 = no NVIDIA display: Metal device for apps only, WindowServer on the GPU that owns the display");
#endif
// 4 NVIDIA heads (nvfbheads=4) + 1 for an Intel built-in panel (NMIntelFB, IOFBDependentIndex 4): WindowServer composites
// that panel on the NVIDIA card and the display-pipe copy path below writes each frame into the Intel scan-out surface.
static const unsigned kNvMaxFB = 5;
static unsigned gNvHeadsPublished = 0, gNvHeadsRegistered = 0;
static unsigned gNvHeadsPiped = 0;
// The Intel built-in panel (head 4) joins only when this is 1. Off by default while the path is proven: a write at run
// time (then debug.nvaccelfb=3 and a WindowServer restart) can be undone by a reboot, so a hang never needs hands
// (the first virtual-panel test froze the machine at boot and needed a power cycle).
static int gNvIgpu = 0;
SYSCTL_INT(_debug, OID_AUTO, nvaccel_igpu, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gNvIgpu, 0,
           "1 = give an Intel built-in panel (NMIntelFB, head 4) a display pipe on this accelerator");

extern "C" kern_return_t _start(kmod_info_t *ki, void *d); extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
#ifdef NMX_ACCEL
extern "C" { KMOD_EXPLICIT_DECL(com.luuumi.PhxAccel, "0.1", _start, _stop) }
#else
extern "C" { KMOD_EXPLICIT_DECL(com.nullmoth.NVAccel, "0.1", _start, _stop) }
#endif
extern "C" kern_return_t _start(kmod_info_t *ki, void *d) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d)  { return KERN_SUCCESS; }

class NVEventMachine : public IOAccelEventMachineFast2 {
    OSDeclareDefaultStructors(NVEventMachine)
    NM_TAHOE_FWD(NVEventMachine)
public:
    void writeStamp(int s, vendevtCommandRec *r, unsigned int v) APPLE_KEXT_OVERRIDE {
        (void)r;
        nvAccelWriteStamp(s, v);
    }
    void prepareBarrier(vendevtBarrierRec *b) APPLE_KEXT_OVERRIDE { ALOG("EM prepareBarrier(%p)", b); }
    void completeBarrier(vendevtBarrierRec *b) APPLE_KEXT_OVERRIDE { ALOG("EM completeBarrier(%p)", b); }
    void writeBarrierElement(vendevtBarrierRec *b, int i, unsigned int v) APPLE_KEXT_OVERRIDE { ALOG("EM writeBarrierElement(%p, %d, %u)", b, i, v); }
    bool checkGPUProgress() APPLE_KEXT_OVERRIDE { return true; }
    bool checkChannelProgress(int ch) APPLE_KEXT_OVERRIDE { return true; }
    void *eventTimeout(int stamp) APPLE_KEXT_OVERRIDE { ALOG("EM eventTimeout(%d) — ignored, we do not use family channels", stamp); return nullptr; }
};
OSDefineMetaClassAndStructors(NVEventMachine, IOAccelEventMachineFast2)
static void (*gEnableAccel)(const char *why) = nullptr;
static int gNvScanout = 0;
static int gNvAperture = 0;
class NVDisplayMachine : public IOAccelLegacyDisplayMachine {
    OSDeclareDefaultStructors(NVDisplayMachine)
    NM_TAHOE_FWD(NVDisplayMachine)
public:
    bool displayModeWillChange() APPLE_KEXT_OVERRIDE { ALOG("DM displayModeWillChange"); return true; }
    bool displayModeDidChange() APPLE_KEXT_OVERRIDE {
        ALOG("DM displayModeDidChange -> true");
        if (auto hook = __atomic_load_n(&gEnableAccel, __ATOMIC_ACQUIRE)) hook("displayModeDidChange");
        return true;
    }
};
OSDefineMetaClassAndStructors(NVDisplayMachine, IOAccelLegacyDisplayMachine)
#define NV_PRIVATE_VA_BASE  0x800000000000ull
#define NV_PRIVATE_VA_SIZE  0x000010000000ull
class NVTask : public IOAccelTask {
    OSDeclareDefaultStructors(NVTask)
    NM_TAHOE_FWD(NVTask)
public:
    IORangeAllocator *fVa = nullptr;
    unsigned fAllocLogged = 0, fPrivate = 0;
    unsigned long long allocate(const IOAccelMemoryMap *map) APPLE_KEXT_OVERRIDE {
        const unsigned long long len = map ? ((IOAccelMemoryMap *)map)->getLength() : 0;
        const unsigned long long align = map ? *(const volatile unsigned long long *)((const unsigned char *)map + 0x80) : 0;
        unsigned long long got = nvAccelGpuVaAlloc((IOAccelMemoryMap *)map, len, align);
        if (!got && fAllocLogged < 12)
            ALOG("NVTask::allocate: RM refused %llu bytes (align %llu) -- no GPU address", len, align);
        return got;
    }
    void deallocate(const IOAccelMemoryMap *map, unsigned long long addr) APPLE_KEXT_OVERRIDE {
        (void)addr;
        nvAccelGpuVaFree((IOAccelMemoryMap *)map);
    }
};
OSDefineMetaClassAndStructors(NVTask, IOAccelTask)
class NVMemoryMap : public IOAccelMemoryMap {
    OSDeclareDefaultStructors(NVMemoryMap)
    NM_TAHOE_FWD(NVMemoryMap)
public:
    IOAccelMemory     *fMem       = nullptr;
    unsigned int       fHVirt     = 0;
    unsigned int       fHRmMemory = 0;
    unsigned long long fGpuVa     = 0;
    unsigned long long fVaLen     = 0;
    bool               fMapped    = false;
    unsigned int fCommits = 0;
    bool init(IOGraphicsAccelerator2 *a, IOAccelTask *t, IOAccelMemory *m,
              unsigned int o) APPLE_KEXT_OVERRIDE {
        if (!IOAccelMemoryMap::init(a, t, m, o)) return false;
        fMem = m;
        if (fMem) fMem->retain();
        return true;
    }
    void free() APPLE_KEXT_OVERRIDE {
        if (fMem) { fMem->release(); fMem = nullptr; }
        IOAccelMemoryMap::free();
    }
    bool commitIntoGPUPageTable() APPLE_KEXT_OVERRIDE;
    void releaseFromGPUPageTable() APPLE_KEXT_OVERRIDE;
    bool updateGPUPageTable() APPLE_KEXT_OVERRIDE { return fMapped; }
};
OSDefineMetaClassAndStructors(NVMemoryMap, IOAccelMemoryMap)

#ifndef NV_CARRIERS
#define NV_CARRIERS 32
#endif
static_assert(NV_CARRIERS >= 1 && NV_CARRIERS <= 32, "invalid diagnostic carrier count");
class IOAccelNVRMCarrier : public IOService {
    OSDeclareDefaultStructors(IOAccelNVRMCarrier)
};
OSDefineMetaClassAndStructors(IOAccelNVRMCarrier, IOService)

#ifdef NMX_ACCEL
// RADV's native (N48N) client through the accelerator. WebKit's GPU process may only open IOAccelerator connections
// (com.apple.WebKit.GPUProcess.sb: iokit-connection "IOAccelerator"), so there RADV could not reach PhxBringup and
// WebGL/WebGPU had no Metal device. The proxy holds a PhxBringup client made for the same task and hands it every call,
// taking BO_CREATE (3) and BO_IMPORT_HOST (21) also as 15 and 16, numbers the sandbox's message filter passes.
class IOAccelNMXNativeProxy : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelNMXNativeProxy)
public:
    IOUserClient *fInner = nullptr;
    // The sandbox only lets WindowServer open this accelerator with the type RADV already uses ('N48N'); the scan-out
    // client of PhxAMDFB is multiplexed on top of it: scan-out selectors at or above 0x100 and scan-out memory types
    // at or above 0x1000 are served here, through phxUc* (a nested user client would be refused). Memory types must
    // stay above the PhxBringup BO handle range (1..4095, PHXN_MAX_BOS = 4096): handles >= 0x100 used to be mistaken
    // for scan-out buffers, so IOConnectMapMemory64(handle) for the 256th+ BO of a process failed with
    // kIOReturnBadArgument (WebKit.GPU black tiles) or mapped the carve-out pages instead (Safari/GPU hangs).
    IOReturn externalMethod(uint32_t sel, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) APPLE_KEXT_OVERRIDE {
        if (sel >= 0x100) {
            switch (sel - 0x100) {
            case 0: {   // scan-out info: 6 u64
                if (!a->scalarOutput || a->scalarOutputCount < 6) return kIOReturnBadArgument;
                uint64_t info[6] = { 0 };
                const int r = phxUcScanoutInfo(info, sizeof info);
                memcpy(a->scalarOutput, info, sizeof info);
                return r == 0 ? kIOReturnSuccess : kIOReturnNotReady;
            }
            case 2: {   // flip to the buffer the userspace copy just wrote; optional source pixel format
                uint32_t fmt = 0;
                if (a->scalarInputCount >= 1) {
                    if (!a->scalarInput || a->scalarInputCount != 1 || a->scalarInput[0] > 0xffffffffull)
                        return kIOReturnBadArgument;
                    fmt = (uint32_t)a->scalarInput[0];
                }
                return phxUcFlipNowFormat(fmt) ? kIOReturnSuccess : kIOReturnNotReady;
            }
            case 3:     // snapshot only, no DMA ownership
                if (!a->scalarOutput || a->scalarOutputCount < 2) return kIOReturnBadArgument;
                return phxUcScanSurfaces(a->scalarOutput, a->scalarOutputCount) == 0 ? kIOReturnSuccess : kIOReturnNotReady;
            case 4: {   // 0x104 {buffer, 1, sourceID} or {buffer, 0}
                if (!a->scalarInput || a->scalarInputCount < 2 || a->scalarInput[0] > 1 ||
                    a->scalarInput[1] > 1) return kIOReturnBadArgument;
                const bool acquire = a->scalarInput[1] != 0;
                if (a->scalarInputCount != (acquire ? 3u : 2u) ||
                    (acquire && a->scalarInput[2] > 0xffffffffull)) return kIOReturnBadArgument;
                return phxUcSetDmaBusy((int)a->scalarInput[0], acquire, acquire ? (uint32_t)a->scalarInput[2] : 0);
            }
            case 5:     // 0x105: the plugin confirms (or withdraws) the GPU backend
                if (!a->scalarInput || a->scalarInputCount < 1) return kIOReturnBadArgument;
                return phxUcSetGpuReady((int)a->scalarInput[0]);
            default:
                return kIOReturnUnsupported;
            }
        }
        IOUserClient *in = fInner;
        if (!in) return kIOReturnNotAttached;
        return in->externalMethod(sel == 15 ? 3 : sel == 16 ? 21 : sel, a, nullptr, nullptr, nullptr);
    }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE {
        if (type >= 0x1000) {
            IOMemoryDescriptor *md = phxUcBufferMemory(type - 0x1000);
            if (!md || !memory) return kIOReturnNotReady;
            *memory = md;
            if (options) *options = kIOMapDefaultCache | kIOMapAnywhere;
            return kIOReturnSuccess;
        }
        return fInner ? fInner->clientMemoryForType(type, options, memory) : kIOReturnNotAttached;
    }
    void dropInner() {
        IOUserClient *in = (IOUserClient *)__atomic_exchange_n((void **)&fInner, nullptr, __ATOMIC_ACQ_REL);
        if (in) { in->clientClose(); in->release(); }
    }
    // No ready=0 here: every Metal process opens this proxy, and a closing app must not knock WindowServer's backend
    // out. If WindowServer itself dies, its heartbeat stops and phxGpuCopyWanted() restores the CPU copy after 1 s.
    IOReturn clientClose() APPLE_KEXT_OVERRIDE { dropInner(); terminate(); return kIOReturnSuccess; }
    void free() APPLE_KEXT_OVERRIDE { dropInner(); IOUserClient::free(); }
};
OSDefineMetaClassAndStructors(IOAccelNMXNativeProxy, IOUserClient)
#endif

class NVAccel : public IOGraphicsAccelerator2 {
    OSDeclareDefaultStructors(NVAccel)
    NM_TAHOE_FWD(NVAccel)
    IOAccelNVRMCarrier *fCarriers[NV_CARRIERS] = { nullptr };
    unsigned            fCarrierNext = 0;
    bool fStopping = false;
    bool fEnabling = false;
    bool fConfigRejected = false;
    IOService *nextCarrier() {
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return nullptr;
        const unsigned base = __atomic_fetch_add(&fCarrierNext, 1u, __ATOMIC_RELAXED);
        for (unsigned i = 0; i < NV_CARRIERS; ++i)
            if (auto *c = fCarriers[(base + i) % NV_CARRIERS]) return c;
        return nullptr;
    }
    // Cancel only after disabling all sources of new submissions.
    static void drainCall(struct thread_call *&call) {
        if (!call) return;
        // A running periodic worker may enqueue a final successor.
        do {
            thread_call_cancel(call);
            thread_call_cancel(call);
        } while (!thread_call_free(call));
        call = nullptr;
    }
#ifdef NMX_ACCEL
    struct thread_call *fStartDiagCall = nullptr;
    bool fOwnStageOids = false;
    void removeStageOids() {
        if (!fOwnStageOids) return;
        sysctl_unregister_oid(&sysctl__debug_nmxaccel_start_index);
        sysctl_unregister_oid(&sysctl__debug_nmxaccel_start_step);
        sysctl_unregister_oid(&sysctl__debug_nmxaccel_stage);
        fOwnStageOids = false;
        __atomic_store_n(&gNmxAccelStageOidRegistered, 0, __ATOMIC_RELEASE);
    }
    static void startDiagWatchdog(void *p0, void *) {
        NVAccel *me = (NVAccel *)p0;
        if (!me || !__atomic_load_n(&gNmxAccelStartActive, __ATOMIC_ACQUIRE)) return;
        const SInt32 step = __atomic_load_n(&gNmxAccelStartStep, __ATOMIC_ACQUIRE);
        const SInt32 index = __atomic_load_n(&gNmxAccelStartIndex, __ATOMIC_ACQUIRE);
        if (index >= 0)
            ALOG("start watchdog fired after 5s: current substep=%d (%s), carrier[%d]", step, nvaccelStartStepName(step), index);
        else
            ALOG("start watchdog fired after 5s: current substep=%d (%s)", step, nvaccelStartStepName(step));
    }
    void armStartDiagWatchdog() {
        __atomic_store_n(&gNmxAccelStartActive, 1, __ATOMIC_RELEASE);
        fStartDiagCall = thread_call_allocate(&NVAccel::startDiagWatchdog, this);
        if (!fStartDiagCall) {
            __atomic_store_n(&gNmxAccelStartActive, 0, __ATOMIC_RELEASE);
            ALOG("start watchdog allocation failed");
            return;
        }
        uint64_t deadline = 0;
        clock_interval_to_deadline(5, kSecondScale, &deadline);
        thread_call_enter_delayed(fStartDiagCall, deadline);
        ALOG("start watchdog armed for 5s");
    }
    void cancelStartDiagWatchdog() {
        __atomic_store_n(&gNmxAccelStartActive, 0, __ATOMIC_RELEASE);
        drainCall(fStartDiagCall);
    }
#endif
public:
    IOBufferMemoryDescriptor *fStamps = nullptr; IORangeAllocator *fRanges[32] = {};
    uint64_t  getStampMemory(unsigned int *p) APPLE_KEXT_OVERRIDE {
        if (p) *p = 0;
        auto *stamps = __atomic_load_n(&fStamps, __ATOMIC_ACQUIRE);
        if (!stamps) {
            auto *candidate = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
                kIODirectionInOut | kIOMemoryPhysicallyContiguous, 16384, 4096);
            if (!candidate) return 0;
            if (candidate->prepare() != kIOReturnSuccess) {
                candidate->release();
                return 0;
            }
            void *bytes = candidate->getBytesNoCopy();
            if (!bytes) {
                candidate->complete();
                candidate->release();
                return 0;
            }
            bzero(bytes, 16384);
            if (__atomic_compare_exchange_n(&fStamps, &stamps, candidate, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                stamps = candidate;
            } else {
                candidate->complete();
                candidate->release();
            }
        }
        if (p) *p = 4096;
        return (uint64_t)stamps;
    }
    OSObject *newEventMachine() APPLE_KEXT_OVERRIDE { NVEventMachine *m = OSTypeAlloc(NVEventMachine); ALOG("newEventMachine -> %p (family inits it)", m); return m; }
    OSObject *newGPUTask(const char *who) {
        for (auto &slot : fRanges) {
            if (__atomic_load_n(&slot, __ATOMIC_ACQUIRE)) continue;
            auto *range = IORangeAllocator::withRange(1ULL << 40, 4096);
            if (!range) return nullptr;
            if (!range->allocateRange(0, 0x100000)) { range->release(); return nullptr; }
            IORangeAllocator *empty = nullptr;
            if (!__atomic_compare_exchange_n(&slot, &empty, range, false,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) range->release();
        }
        NVTask *t = OSTypeAlloc(NVTask); bool ok = t && t->init(this, 1, fRanges);
        ALOG("%s -> %p init=%d", who, t, ok); if (t && !ok) { t->release(); t = nullptr; } return t; }
    OSObject *createUserGPUTask() APPLE_KEXT_OVERRIDE { return newGPUTask("createUserGPUTask"); }
    void populateAccelConfig(IOAccelConfig *c) APPLE_KEXT_OVERRIDE {
        uint8_t *p = reinterpret_cast<uint8_t *>(c);
        // IOAccelConfig is opaque. Only touch the known Tahoe fields, through 0x67.
        // This address check cannot validate the family's ABI or allocation size.
#ifdef NMX_ACCEL
        nvaccelStartStep(kNmxStartConfigBegin);
#endif
        if (!p || ((uintptr_t)p & 7) || ((uintptr_t)p & 0xFFF) + 0x68 > 0x1000) {
            fConfigRejected = true;
            ALOG("populateAccelConfig(%p): invalid or page-crossing config", p);
#ifdef NMX_ACCEL
            nvaccelStartStep(kNmxStartConfigRejected);
#endif
            return;
        }
        *(uint64_t *)(p + 0x00) = (uint64_t)(uintptr_t)"NVIDIAAccelerator";
        *(uint32_t *)(p + 0x08) = 0x30844300u;
        *(uint32_t *)(p + 0x0c) = 15u;
        *(uint32_t *)(p + 0x18) = 8u;
        *(uint32_t *)(p + 0x30) = 0x40004000u;
        *(uint32_t *)(p + 0x34) = 0x00008000u;
        *(uint32_t *)(p + 0x38) = 0x00008000u;
        *(uint8_t  *)(p + 0x44) = 0;
        *(uint8_t  *)(p + 0x46) = 1;
        *(uint8_t  *)(p + 0x47) = 1;
        *(uint64_t *)(p + 0x48) = 0x0000001F0000000FULL;
        *(uint64_t *)(p + 0x50) = 0x7FFFFFFF0000001FULL;
        *(uint64_t *)(p + 0x58) = 0x0000000C00000000ULL;
        *(uint32_t *)(p + 0x64) = 0x4Bu;
        *(uint32_t *)(p + 0x28) = kNvMaxFB;
#ifdef NMX_ACCEL
        nvaccelStartStep(kNmxStartConfigReturned);
#endif
    }
    bool      configureDevice(IOPCIDevice *pci) APPLE_KEXT_OVERRIDE { ALOG("configureDevice(%p) %04x:%04x — RM owns the card (NVRM.kext); nothing to do here yet", pci, pci ? pci->configRead16(0) : 0, pci ? pci->configRead16(2) : 0); return true; }
    void      teardownDevice(IOPCIDevice *pci) APPLE_KEXT_OVERRIDE { ALOG("teardownDevice(%p)", pci); }
    OSObject *createKernelGPUTask() APPLE_KEXT_OVERRIDE { return newGPUTask("createKernelGPUTask"); }
    OSObject *newDisplayPipe() APPLE_KEXT_OVERRIDE {
        NVDisplayPipe *p = OSTypeAlloc(NVDisplayPipe);
        if (!p) { ALOG("newDisplayPipe: OSTypeAlloc FAILED - the family will store this NULL unchecked"); return NULL; }
        ALOG("newDisplayPipe -> %p", p); return p; }
    OSObject *newDisplayMachine() APPLE_KEXT_OVERRIDE { NVDisplayMachine *d = OSTypeAlloc(NVDisplayMachine);
        fDM = d;
        ALOG("newDisplayMachine -> %p", d); return d; }
    OSObject *newGLContext() APPLE_KEXT_OVERRIDE { NVGLContext *c = OSTypeAlloc(NVGLContext); ALOG("newGLContext -> %p", c); return c; }
    OSObject *newCLContext() APPLE_KEXT_OVERRIDE { NVCLContext *c = OSTypeAlloc(NVCLContext); ALOG("newCLContext -> %p", c); return c; }
    OSObject *newSurface() APPLE_KEXT_OVERRIDE { NVSurface *o = OSTypeAlloc(NVSurface); ALOG("newSurface -> %p", o); return o; }
    OSObject *new2DContext() APPLE_KEXT_OVERRIDE { NV2DContext *c = OSTypeAlloc(NV2DContext); ALOG("new2DContext -> %p", c); return c; }
    OSObject *newVideoContext() APPLE_KEXT_OVERRIDE { NVVideoContext *c = OSTypeAlloc(NVVideoContext); ALOG("newVideoContext -> %p", c); return c; }
    OSObject *newSysMemory() APPLE_KEXT_OVERRIDE { NVSysMemory *m = OSTypeAlloc(NVSysMemory); ALOG("newSysMemory -> %p", m); return m; }
    OSObject *newVidMemory() APPLE_KEXT_OVERRIDE { NVVidMemory *m = OSTypeAlloc(NVVidMemory); ALOG("newVidMemory -> %p", m); return m; }
    OSObject *newResource() APPLE_KEXT_OVERRIDE { NVResource *r = OSTypeAlloc(NVResource); OSAddAtomic64(1, &gCntResNew); ALOG("newResource -> %p", r); return r; }
    OSObject *newMemoryMap() APPLE_KEXT_OVERRIDE { NVMemoryMap *m = OSTypeAlloc(NVMemoryMap); ALOG("newMemoryMap -> %p", m); return m; }

    NVDisplayMachine *fDM = nullptr;
    IOPCIDevice *fPCI = nullptr;
    // Registers the published panel on a short delay instead of waiting for `sysctl debug.nvaccelfb=1`: the kernel wedges
    // about 100 ms after the accelerator publishes head 0 while the display machine still has zero framebuffers.
    struct thread_call *fPubCall = nullptr;
    static void pubRegisterWorker(void *p0, void *p1);
    void schedulePublishRegistration() {
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) || !fPubCall ||
            __atomic_load_n(&gNvAccelArmed, __ATOMIC_ACQUIRE)) return;
        uint64_t when = 0;
        clock_interval_to_deadline(10, kMillisecondScale, &when);
        thread_call_enter_delayed(fPubCall, when);
        ALOG("publish registration: head 0 scheduled for +10ms (no userspace sysctl needed)");
    }
    struct thread_call *fFanCall = nullptr;
    static void fanWorker(void *p0, void *p1);
    void armFanWorker() {
        if (!phxFirebatECEnabled(fPCI)) { ALOG("Firebat EC fan regulator skipped (requires -phxfirebat and Firebat U6C)"); return; }
        fFanCall = thread_call_allocate(&NVAccel::fanWorker, this);
        if (fFanCall) {
            uint64_t when = 0;
            clock_interval_to_deadline(500, kMillisecondScale, &when);
            thread_call_enter_delayed(fFanCall, when);
            IOLog("PhxAccel: Firebat acoustic fan regulator armed\n");
        }
    }
    IONotifier *fFBNote = nullptr;
    IONotifier *fIntelNote = nullptr;
    static NVAccel *gAccel;
    // Shared across instances. Only the pointer handoff and retain run under this lock.
    static IOSimpleLock *gOwnerLock;
    static bool ensureOwnerLock() {
        IOSimpleLock *empty = nullptr;
        if (__atomic_load_n(&gOwnerLock, __ATOMIC_ACQUIRE)) return true;
        auto *lock = IOSimpleLockAlloc();
        if (!lock) return false;
        if (!__atomic_compare_exchange_n(&gOwnerLock, &empty, lock, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) IOSimpleLockFree(lock);
        return true;
    }
    struct Active {
        NVAccel *ptr = nullptr;
        Active() {
            auto *lock = __atomic_load_n(&gOwnerLock, __ATOMIC_ACQUIRE);
            if (!lock) return;
            auto irq = IOSimpleLockLockDisableInterrupt(lock);
            if (gAccel && !__atomic_load_n(&gAccel->fStopping, __ATOMIC_ACQUIRE)) {
                ptr = gAccel;
                ptr->retain();
            }
            IOSimpleLockUnlockEnableInterrupt(lock, irq);
        }
        Active(const Active &) = delete;
        Active &operator=(const Active &) = delete;
        ~Active() { if (ptr) ptr->release(); }
    };
    bool publishOwner() {
        auto irq = IOSimpleLockLockDisableInterrupt(gOwnerLock);
        bool available = !gAccel;
        if (available) gAccel = this;
        IOSimpleLockUnlockEnableInterrupt(gOwnerLock, irq);
        return available;
    }
    void clearOwner() {
        auto irq = IOSimpleLockLockDisableInterrupt(gOwnerLock);
        if (gAccel == this) {
            __atomic_store_n(&gNvAccelArmed, 0, __ATOMIC_RELEASE);
            gNvHeadsPublished = gNvHeadsRegistered = gNvHeadsPiped = 0;
            gNvHeadless = gNvScanout = gNvAperture = 0;
            gAccel = nullptr;
        }
        IOSimpleLockUnlockEnableInterrupt(gOwnerLock, irq);
    }
    IOService *fFB = nullptr;
    IOService *volatile fFBs[kNvMaxFB] = {};
    unsigned fFBRegistered = 0;
    IOLock *fRegLock = nullptr;
    bool fClientsReady = false;
    bool fPipeFailed = false; // under fRegLock, do not retry an inconsistent family array
    OSObject *fMetalPlugin = nullptr;
    static bool fbPublished(void *target, void *ref, IOService *newService, IONotifier *note) {
        (void)ref; (void)note;
        NVAccel *me = (NVAccel *)target;
        if (!me || !newService || __atomic_load_n(&me->fStopping, __ATOMIC_ACQUIRE) ||
            newService->isInactive() || !newService->metaCast("IOFramebuffer")) return true;
        unsigned idx = 0;
        OSNumber *num = OSDynamicCast(OSNumber, newService->getProperty("IOFBDependentIndex"));
        if (num) idx = num->unsigned32BitValue();
        const char *what = "kept";
        if (idx >= kNvMaxFB) what = "OUT OF RANGE -- this head will get no pipe";
        else {
            newService->retain();
            if (OSCompareAndSwapPtr(nullptr, newService, (void *volatile *)&me->fFBs[idx])) OSBitOrAtomic(1u << idx, &gNvHeadsPublished);
            else { newService->release(); what = "DUPLICATE -- the first one keeps the slot"; }
        }
        newService->retain();
        if (idx == 0 && me->fFBs[0] == newService) {
            IOService *old;
            do { old = me->fFB; } while (!OSCompareAndSwapPtr(old, newService, (void *volatile *)&me->fFB));
            if (old == newService) newService->release();
            else if (old) {
                bool slotted = false;
                for (unsigned j = 0; j < kNvMaxFB; j++) if (me->fFBs[j] == old) slotted = true;
                ALOG("fFB: head 0 (%s) displaced %s, which published first (%s)", newService->getName(), old->getName(),
                     slotted ? "its extra reference returned" : "NOT slotted: keeping its reference rather than risk a reader");
                if (slotted) old->release();
            }
            // Do not wait for phxboot's sysctl: the kernel wedges ~100 ms after this publish with 0 framebuffers in the
            // display machine, so head 0 is registered from our own worker right away.
            if (__atomic_load_n(&me->fClientsReady, __ATOMIC_ACQUIRE)) me->schedulePublishRegistration();
        // only head 0 may become the primary framebuffer: an Intel panel (index 4) publishing first became fFB (10-10 log:
        // "head 0 displaced NMIntelFB, which published first"), and on a laptop with nothing on the NVIDIA ports it stays
        } else if (idx != 0 || !OSCompareAndSwapPtr(nullptr, newService, (void *volatile *)&me->fFB)) newService->release();
        unsigned before = me->fDM ? me->fDM->getFramebufferCount() : 0xFFFFFFFFu;
        ALOG("%s published -- display machine framebuffer count = %u (index %u %s)", newService->getName(), before, idx, what);
        if (__atomic_load_n(&gNvAccelArmed, __ATOMIC_ACQUIRE))
            ALOG("  index %u published AFTER the arm: it gets a pipe only when debug.nvaccelfb=3 is written again, "
                 "and WindowServer composites it only after a WindowServer restart", idx);
        else
            ALOG("  to register it:  sudo sysctl -w debug.nvaccelfb=1   (2 = validated retry)");
        return true;
    }
    // Headless GPU (laptops whose panel and outputs are all on the Intel or AMD GPU: issues #76, #106). NVKMS finds no
    // display, so no NVRMFB head ever publishes and the withheld MetalPluginName was never restored: Metal never offered
    // the card, although NVRM and NVK run it fine (#106: vkCreateInstance enumerates the GTX 1660 Ti). Apple's own
    // two-GPU MacBook Pros work this way: the integrated GPU drives every display and WindowServer, and the discrete GPU
    // is a second Metal device that apps choose and macOS copies their frames from. So when no head has published by the
    // deadline, the plugin name goes back on WITHOUT arming: apps get the NVIDIA device, and WindowServer (allow-listed
    // "!WindowServer" = only when armed) keeps the GPU that owns the display. Nothing here touches a display pipe or a
    // mode change. Boot-arg -nvaccelnoheadless keeps the old behaviour.
    static constexpr uint32_t kHeadlessDeadlineSec = 60;   // chosen: NVRMFB heads publish within ~20 s of start (#76 log)
    struct thread_call *fHeadlessCall = nullptr;
    void armHeadlessCheck() {
        int off = 0;
        if (PE_parse_boot_argn("-nvaccelnoheadless", &off, sizeof off)) { ALOG("headless check: off (-nvaccelnoheadless)"); return; }
        fHeadlessCall = thread_call_allocate(&NVAccel::headlessCheck, this);
        if (!fHeadlessCall) { ALOG("headless check: thread_call_allocate FAILED -- a GPU with no display stays hidden from Metal"); return; }
        uint64_t when = 0;
        clock_interval_to_deadline(kHeadlessDeadlineSec, kSecondScale, &when);
        thread_call_enter_delayed(fHeadlessCall, when);
        ALOG("headless check: armed for %u s from now", kHeadlessDeadlineSec);
    }
    static void headlessCheck(void *p0, void *) {
        Active active;
        NVAccel *me = active.ptr;
        if (!me || me != p0 || !me->fRegLock) return;
        IOLockLock(me->fRegLock);
        if (__atomic_load_n(&me->fStopping, __ATOMIC_ACQUIRE)) {
            IOLockUnlock(me->fRegLock);
            return;
        }
        const char *why = me->fFB ? "a display head published" : !me->fMetalPlugin ? "no plugin name to restore"
                        : me->getProperty("MetalPluginName") ? "the plugin name is already back" : nullptr;
        if (why) {
            ALOG("headless check: not headless (%s) -- nothing to do", why);
        } else {
            // name the GPU that owns the display, so a log says which driver WindowServer is on
            char owner[64] = "none found";
            OSDictionary *match = serviceMatching("IOFramebuffer");
            OSIterator *it = match ? getMatchingServices(match) : nullptr;
            if (match) match->release();
            if (it) {
                while (OSObject *o = it->getNextObject()) {
                    IOService *s = OSDynamicCast(IOService, o);
                    if (s && !s->metaCast("NVRMNVDAFramebuffer")) { strlcpy(owner, s->getMetaClass()->getClassName(), sizeof owner); break; }
                }
                it->release();
            }
            me->setProperty("MetalPluginName", me->fMetalPlugin);
            me->setProperty("NVAccelHeadless", kOSBooleanTrue);
            gNvHeadless = 1;
            ALOG("headless check: no NVIDIA display head after %u s -- MetalPluginName restored WITHOUT arming: apps get "
                 "the NVIDIA Metal device, WindowServer stays on the display's GPU (%s)", kHeadlessDeadlineSec, owner);
            // Not a good start for the boot guard: a card whose connectors carry no display clears the guard in the
            // framebuffer's own enumeration (nvrm-fb.cpp), with the connector list as evidence. Reaching this deadline
            // without that means the framebuffer never enumerated at all, which is a failure the guard must keep counting.
        }
        if (me->fRegLock) IOLockUnlock(me->fRegLock);
    }
    void deliverModeChange() {
        if (!fDM || fPipeFailed || !(gNvHeadsPiped & 1u) ||
            __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
        uint8_t *dm = (uint8_t *)fDM;
        ALOG("  delivering display_mode_will_change/did_change (nest %u, pipes %u)",
             *(const volatile uint32_t *)(dm + 0x10c), *(const volatile uint32_t *)(dm + 0x108));
        fDM->display_mode_will_change(0);
        fDM->display_mode_did_change(0);
        reportPipeGates("after deliverModeChange");
    }
    void reportPipeGates(const char *when) {
        uint8_t accelFlags = *(const volatile uint8_t *)((const uint8_t *)this + 0xc78);
        ALOG("  GATES %s: accel+0xc78 = 0x%02x (enabled bit 0x2 %s)",
             when, accelFlags, (accelFlags & 0x2) ? "SET" : "CLEAR <- kIOReturnNotReady");
        if (!fDM) return;
        uint8_t *dm = (uint8_t *)fDM;
        uint32_t n = *(const volatile uint32_t *)(dm + 0x108);
        if (n > 8) { ALOG("  GATES %s: implausible pipe count %u -- not walking it", when, n); return; }
        for (uint32_t i = 0; i < n; i++) {
            uint8_t *p = *(uint8_t **)(dm + 0x88 + 8 * i);
            if (!p) { ALOG("  GATES %s: pipe %u is NULL", when, i); continue; }
            ALOG("  GATES %s: pipe %u active(+0x298) = %u, wsaaDefer(+0x282) = %u",
                 when, i, *(const volatile uint8_t *)(p + 0x298), *(const volatile uint8_t *)(p + 0x282));
        }
    }
    unsigned registerPendingLocked(const char *why) {
        unsigned added = 0;
        for (unsigned i = 0; i < kNvMaxFB; i++) {
            IOService *fb = fFBs[i];
            if (!fb) {
                // The Intel panel (index 4, NMIntelFB) does not wait for NVIDIA heads that never publish: a machine with one
                // monitor publishes only head 0, and the walk stopped there, so the Intel head got no pipe (measured 10-10,
                // published 0x11 registered 0x1). Pipes are found by their framebuffer pointer, not their number.
                if (gNvIgpu && i < 4 && ((gNvHeadsPublished >> 4) & 1)) { i = 3; continue; }
                if (gNvHeadsPublished >> i)
                    ALOG("  %s: index %u has not published (published 0x%x): stopping, so no head above it gets a pipe "
                         "this walk", why, i, gNvHeadsPublished);
                break;
            }
            if (fFBRegistered & (1u << i)) continue;
            if (i == 4 && !gNvIgpu) break;   // the Intel panel waits for debug.nvaccel_igpu=1
            const unsigned b = fDM->getFramebufferCount();
            if (b > 16 || fb->isInactive() || !fb->metaCast("IOFramebuffer")) {
                ALOG("registration rejected: index=%u count=%u", i, b);
                break;
            }
            // IOAcceleratorFamily2 487.4.4: slots [0x88,0x108). A family
            // sweep may already have attached this head before our notification.
            const auto *dm = (const uint8_t *)fDM;
            auto slot = [dm](unsigned n) -> void * {
                return n < 16 ? *(void *const volatile *)(dm + 0x88 + 8 * n) : nullptr;
            };
            void *pipe = nullptr;
            unsigned slotIndex = b;
            for (unsigned j = 0; j < b; ++j) {
                void *existing = slot(j);
                if (!existing) { fPipeFailed = true; break; }
                if (pipeFramebuffer(existing, nullptr) == fb) {
                    pipe = existing;
                    slotIndex = j;
                }
            }
            if (!pipe && !fPipeFailed) {
                if (b == 16) break;
                ALOG("%s: found_framebuffer begin head=%u count=%u", why, i, b);
                const bool accepted = fDM->found_framebuffer((IOFramebuffer *)fb);
                const unsigned c = fDM->getFramebufferCount();
                ALOG("%s: found_framebuffer returned=%u count=%u", why, (unsigned)accepted, c);
                if (!accepted && c == b) break;
                if (accepted && c == b + 1) pipe = slot(b);
            }
            // A failed init can still increment the family's count. Do not
            // mutate it or broadcast a mode change through a missing pipe.
            if (fPipeFailed || !pipe || pipeFramebuffer(pipe, nullptr) != fb) {
                fPipeFailed = true;
                __atomic_store_n(&gNvAccelArmed, 0, __ATOMIC_RELEASE);
                ALOG("display pipe validation failed: head=%u slot=%u", i, slotIndex);
                break;
            }
            if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) break;
            fFBRegistered |= 1u << i;
            gNvHeadsRegistered = fFBRegistered;
            ALOG("  %s: index %u -> pipe %u", why, i, slotIndex);
            gNvHeadsPiped |= 1u << i;
            added++;
        }
        return added;
    }
    void onCountGrewLocked() {
        deliverModeChange();
        __atomic_store_n(&gNvAccelArmed, 1, __ATOMIC_RELEASE);
        if (fMetalPlugin && !getProperty("MetalPluginName")) {
            setProperty("MetalPluginName", fMetalPlugin);
            ALOG("  MetalPluginName restored -- a NEW process that asks Metal for this accelerator "
                 "can now load the plugin (already-running ones will not)");
        }
        if (!getProperty("IOGLBundleName")) {
            setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
            ALOG("  IOGLBundleName=AppleMetalOpenGLRenderer -- NEW GL processes get a hardware renderer over Metal");
        }
        ALOG("  debug.nvaccelfb now reads 1 -- armed-only Metal clients may have a device THIS BOOT ONLY "
             "(heads published 0x%x, registered 0x%x, piped 0x%x)", gNvHeadsPublished, gNvHeadsRegistered, gNvHeadsPiped);
    }
    bool registerFramebuffer(int how) {
        if (!fRegLock) return false;
        IOLockLock(fRegLock);
        const bool ok = registerFramebufferLocked(how);
        IOLockUnlock(fRegLock);
        return ok;
    }
    bool registerFramebufferLocked(int how) {
        if (!fDM || !fFB || fPipeFailed || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&fClientsReady, __ATOMIC_ACQUIRE)) return false;
        // Level 2 uses the same validated walk. Calling start() a second time
        // bypassed slot validation and could duplicate the family's notifiers.
        const unsigned added = registerPendingLocked("register");
        if (fPipeFailed || !(gNvHeadsPiped & 1u) || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE))
            return false;
        if (added) onCountGrewLocked();
        else if (how >= 3) deliverModeChange();
        return __atomic_load_n(&gNvAccelArmed, __ATOMIC_ACQUIRE) != 0;
    }
    const OSSymbol *fSymAlloc = nullptr, *fSymFree = nullptr;
    IOReturn askFramebufferForVram(struct NVRMVramRequest *r, bool alloc) {
        if (!fFB) return kIOReturnNotAttached;
        const OSSymbol *fn = alloc ? fSymAlloc : fSymFree;
        if (!fn) return kIOReturnNoMemory;
        return fFB->callPlatformFunction(fn, false, r, nullptr, nullptr, nullptr);
    }
    IOReturn askFramebufferForScanout(struct NVRMVramRequest *r, IOService *fb = nullptr) {
        if (!fb) fb = fFB;
        if (!fb) return kIOReturnNotAttached;
        if (!fSymScanout) return kIOReturnNoMemory;
        return fb->callPlatformFunction(fSymScanout, false, r, nullptr, nullptr, nullptr);
    }
    const OSSymbol *fSymScanout = nullptr;
    IOService *pipeFramebuffer(const void *pipe, unsigned *idx) {
        if (!pipe) return nullptr;
        IOService *fb = *(IOService *const volatile *)((const uint8_t *)pipe + 0x98);
        if (!fb) return nullptr;
        for (unsigned i = 0; i < kNvMaxFB; i++)
            if (fFBs[i] == fb) { if (idx) *idx = i; return fb; }
        return nullptr;
    }
    IOService *fNVRM = nullptr;
#ifdef NMX_ACCEL
    IOService *fNative = nullptr;
    IOReturn newNativeProxy(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) {
        auto *native = __atomic_load_n(&fNative, __ATOMIC_ACQUIRE);
        if (!native) {
            OSDictionary *m = serviceMatching("PhxBringup");
            if (!m) return kIOReturnNoMemory;
            IOService *found = waitForMatchingService(m, 100ULL * 1000 * 1000);
            m->release();
            if (!found) return kIOReturnNotAttached;
            if (__atomic_compare_exchange_n(&fNative, &native, found, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) native = found;
            else found->release();
        }
        IOService *carrier = nextCarrier();
        if (!carrier) return kIOReturnNoResources;
        IOUserClient *inner = nullptr;
        IOReturn r = native->newUserClient(owningTask, securityID, type, &inner);
        if (r != kIOReturnSuccess || !inner) return r ? r : kIOReturnNoResources;
        IOAccelNMXNativeProxy *p = OSTypeAlloc(IOAccelNMXNativeProxy);
        if (!p || !p->initWithTask(owningTask, securityID, type) || !p->attach(carrier)) {
            if (p) p->release();
            inner->clientClose(); inner->release();
            return kIOReturnNoMemory;
        }
        p->fInner = inner;
        if (!p->start(carrier)) { p->detach(carrier); p->release(); return kIOReturnInternalError; }
        static SInt32 logged;
        if (OSIncrementAtomic(&logged) < 8) ALOG("newUserClient('N48N'): RADV's native client through the accelerator (proxy %p, scan-out in-process)", p);
        *handler = p;
        return kIOReturnSuccess;
    }
#endif
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) APPLE_KEXT_OVERRIDE {
#ifdef NMX_ACCEL
        if (!handler) return kIOReturnBadArgument;
        *handler = nullptr;
        // Family matching may expose us before our explicit registerService().
        if (!__atomic_load_n(&fClientsReady, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
        if (type == 0x4E34384Eu) return newNativeProxy(owningTask, securityID, type, handler);   // 'N48N'
        // 'PhxS': the sandboxed userspace accelerator cannot open PhxAMDFB itself (kIOReturnNotPermitted), but this
        // accelerator's user client is reachable from WindowServer and can proxy to the framebuffer's scan-out client
        if (type == 0x50687853u) {
            IOService *fb = nullptr;
            for (unsigned i = 0; i < kNvMaxFB && !fb; i++) fb = fFBs[i];
            if (!fb) return kIOReturnNotAttached;
            IOUserClient *inner = nullptr;
            IOReturn r = fb->newUserClient(owningTask, securityID, type, &inner);
            if (r != kIOReturnSuccess || !inner) return r ? r : kIOReturnNoResources;
            IOService *carrier = nextCarrier();
            if (!carrier) { inner->clientClose(); inner->release(); return kIOReturnNoResources; }
            IOAccelNMXNativeProxy *p = OSTypeAlloc(IOAccelNMXNativeProxy);
            if (!p || !p->initWithTask(owningTask, securityID, type) || !p->attach(carrier)) {
                if (p) p->release();
                inner->clientClose(); inner->release();
                return kIOReturnNoMemory;
            }
            p->fInner = inner;
            if (!p->start(carrier)) { p->detach(carrier); p->release(); return kIOReturnInternalError; }
            static SInt32 scLogged;
            if (OSIncrementAtomic(&scLogged) < 8) ALOG("newUserClient('PhxS'): scan-out client through the accelerator (proxy %p)", p);
            *handler = p;
            return kIOReturnSuccess;
        }
#endif
        if ((type & 0xFFFF0000u) != 0x4E560000u) {
            IOReturn fr = IOGraphicsAccelerator2::newUserClient(owningTask, securityID, type, handler);
            if (__atomic_fetch_add(&fUcLogged, 1u, __ATOMIC_RELAXED) < 40) {
                ALOG("newUserClient(type %u / 0x%x) -> family returned 0x%x, client %s",
                     (unsigned)type, (unsigned)type, (unsigned)fr,
                     (handler && *handler) ? (*handler)->getMetaClass()->getClassName() : "(none)"); }
            return fr;
        }
#ifdef NMX_ACCEL
        // NVIDIA RM clients are NVK's; RADV and ANV talk to NMXGPU's DRM device nodes instead
        ALOG("newUserClient(0x%x): an NVIDIA RM client type on an AMD/Intel accelerator -- refused", type);
        return kIOReturnUnsupported;
#endif

        if (!fNVRM) {
            OSDictionary *m = serviceMatching("NVRM");
            if (m) { fNVRM = waitForMatchingService(m, 100ULL * 1000 * 1000); m->release(); }
        }
        if (!fNVRM) { ALOG("newUserClient(0x%x): no NVRM service", type); return kIOReturnNotAttached; }

        const OSSymbol *fnSym = OSSymbol::withCStringNoCopy("nvNewAccelClient");
        if (!fnSym) return kIOReturnNoMemory;
        IOUserClient *uc = nullptr;
        IOReturn r = fNVRM->callPlatformFunction(fnSym, false, (void *)owningTask,
                                                 (void *)(uintptr_t)(type & 0xFFFFu), &uc, nullptr);
        fnSym->release();
        if (r != kIOReturnSuccess || !uc) { ALOG("newUserClient(0x%x): NVRM refused (0x%x)", type, r); return r ? r : kIOReturnNoResources; }

        IOService *carrier = nextCarrier();
        if (!carrier) {
            ALOG("newUserClient(0x%x): NO CARRIER available -- refusing rather than attaching to the "
                 "accelerator, which sleeps at ~1019 children", type);
            uc->release(); return kIOReturnNoResources;
        }
        if (!uc->attach(carrier))  { ALOG("newUserClient(0x%x): attach failed", type); uc->release(); return kIOReturnInternalError; }
        if (!uc->start(carrier))   { ALOG("newUserClient(0x%x): start failed", type); uc->detach(carrier); uc->release(); return kIOReturnInternalError; }
        ALOG("newUserClient(0x%x) -> %s on the ACCELERATOR (rm type %u)", type, uc->getMetaClass()->getClassName(), type & 0xFFFFu);
        *handler = uc;
        return kIOReturnSuccess;
    }
    static bool triggerFromSysctl(int how) {
        Active owner;
        auto *me = owner.ptr;
        if (!me || !me->fRegLock || !__atomic_load_n(&me->fClientsReady, __ATOMIC_ACQUIRE)) return false;
        IOLockLock(me->fRegLock);
        const auto oldScanout = gNvScanout, oldAperture = gNvAperture;
        if (how >= 4) gNvAperture = 1;
        if (how >= 3) gNvScanout = 1;
        const bool ok = me->registerFramebufferLocked(how);
        if (!ok) { gNvScanout = oldScanout; gNvAperture = oldAperture; }
        IOLockUnlock(me->fRegLock);
        return ok;
    }
    static void enableFromHook(const char *why) {
        Active owner;
        NVAccel *me = owner.ptr;
        // enableAccelerator may synchronously deliver displayModeDidChange.
        if (!me || __atomic_load_n(&me->fStopping, __ATOMIC_ACQUIRE) ||
            __atomic_exchange_n(&me->fEnabling, true, __ATOMIC_ACQ_REL)) return;
        me->enableAccelerator();
        ++me->fEnableCount;
        me->setProperty("NVAccelEnabledFrom", why);
        me->setProperty("NVAccelEnableCount", me->fEnableCount, 32);
        __atomic_store_n(&me->fEnabling, false, __ATOMIC_RELEASE);
    }
    unsigned fEnableCount = 0;
    unsigned fUcLogged = 0;
    virtual IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE {
#ifdef NMX_ACCEL
        nvaccelStage(1, "probe entered");
#endif
        ALOG("probe(%s) score %d", provider ? provider->getName() : "?", score ? (int)*score : 0);
        if (IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider)) {
            const unsigned cls = pci->configRead8(0x0B), sub = pci->configRead8(0x0A);
            const unsigned ven = pci->configRead16(0x00), dev = pci->configRead16(0x02);
#ifdef NMX_ACCEL
            static const char *const kind = "AMD/Intel";
            if (cls != 0x03 || (ven != 0x1002 && ven != 0x8086)) {
#else
            static const char *const kind = "NVIDIA";
            if (cls != 0x03 || (sub != 0x00 && sub != 0x02) || ven != 0x10de || dev < 0x0020) {
#endif
                ALOG("%04x:%04x class %02x.%02x is not an %s display device we support - not claiming",
                     ven, dev, cls, sub, kind);
                return NULL;
            }
#ifdef NMX_ACCEL
            nvaccelStage(2, "AMD/Intel display device accepted");
            // Keep the claim gate inside probe(), not in IOPropertyMatch: the latter skips this personality entirely
            // before the claim and leaves no probe to retry when PhxBringup re-publishes the PCI service.
            if (pci->getProperty("nmxgpu-claimed") != kOSBooleanTrue) {
                nvaccelStage(9, "probe deferred: nmxgpu-claimed property absent");
                ALOG("NMXGPU has not claimed %04x:%04x yet - deferring probe until PhxBringup re-publishes the PCI service",
                     ven, dev);
                return NULL;
            }
#endif
            ALOG("%s display device %04x:%04x class %02x.%02x - claiming", kind, ven, dev, cls, sub);
        }
#ifdef NMX_ACCEL
        nvaccelStage(3, "family probe begin");
#endif
        IOService *matched = IOGraphicsAccelerator2::probe(provider, score);
#ifdef NMX_ACCEL
        nvaccelStage(4, "family probe returned");
#endif
        return matched;
    }
    virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE {
 #ifdef NMX_ACCEL
        nvaccelStartStep(kNmxStartEntry);
        armStartDiagWatchdog();
        nvaccelStage(10, "start entered");
 #endif
        if (nvrm_driver_off()) {
 #ifdef NMX_ACCEL
            nvaccelStage(8, "refused: driver-off switch");
            nvaccelStartStep(kNmxStartReturnFalse, -1, "start returning false: driver-off switch");
            cancelStartDiagWatchdog();
 #endif
            return false;
        }
#ifdef NMX_ACCEL
        // NMXGPU decides which AMD/Intel GPUs are driven (nmxamd=1 / nmxintel=1 / nullmoth-gpu); this accelerator only
        // starts on a device it has claimed, so a GPU macOS drives itself never gets a second accelerator
        // No waiting here: NMXGPU attaches from a thread once the disks with its firmware are mounted, and mounting waits
        // for matching to settle - a start() that blocked matching for the claim would hold the boot at the logo. NMXGPU
        // re-runs matching on the device (registerService) after it sets nmxgpu-claimed, which offers it here again.
        if (IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider)) {
            if (pci->getProperty("nmxgpu-claimed") != kOSBooleanTrue) {
                nvaccelStage(9, "refused: nmxgpu-claimed property absent");
                ALOG("NMXGPU has not claimed %04x:%04x yet - not starting now; offered again when it does",
                     pci->configRead16(0x00), pci->configRead16(0x02));
                nvaccelStartStep(kNmxStartReturnFalse, -1, "start returning false: nmxgpu-claimed property absent");
                cancelStartDiagWatchdog();
                return false;
            }
            nvaccelStage(11, "nmxgpu-claimed property present");
            ALOG("NMXGPU drives %04x:%04x - starting", pci->configRead16(0x00), pci->configRead16(0x02));
        }
#else
        uint32_t gate = 0;
        if (!PE_parse_boot_argn("nvaccel", &gate, sizeof gate) || !gate) { ALOG("boot-arg nvaccel=1 absent: NOT starting (boot-loop guard)"); return false; }
        if (IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider)) {
            unsigned waited = 0;
            while (pci->getProperty("nvrm-claimed") != kOSBooleanTrue && waited < 300) { IOSleep(100); waited++; }
            if (pci->getProperty("nvrm-claimed") != kOSBooleanTrue) {
                ALOG("NVRM never claimed %04x:%04x in 30 s - NOT starting the accelerator on a GPU with no RM",
                     pci->configRead16(0x00), pci->configRead16(0x02));
                return false;
            }
            ALOG("NVRM owns %04x:%04x (waited %u ms) - starting", pci->configRead16(0x00), pci->configRead16(0x02), waited * 100);
        }
#endif
        fPCI = OSDynamicCast(IOPCIDevice, provider);
#ifdef NMX_ACCEL
        if (!nvaccelRegisterStageOid()) {
            cancelStartDiagWatchdog();
            return false;
        }
        fOwnStageOids = true;
#endif
        fConfigRejected = false;
        __atomic_store_n(&fStopping, false, __ATOMIC_RELEASE);
        fRegLock = IOLockAlloc();
        fPubCall = thread_call_allocate(&NVAccel::pubRegisterWorker, this);
        fSymAlloc = OSSymbol::withCStringNoCopy(NVRM_VRAM_FN_ALLOC);
        fSymFree = OSSymbol::withCStringNoCopy(NVRM_VRAM_FN_FREE);
        fSymScanout = OSSymbol::withCStringNoCopy(NVRM_VRAM_FN_SCANOUT);
        if (!fRegLock || !fPubCall || !fSymAlloc || !fSymFree || !fSymScanout || !ensureOwnerLock()) {
            drainCall(fPubCall);
            if (fRegLock) { IOLockFree(fRegLock); fRegLock = nullptr; }
#ifdef NMX_ACCEL
            nvaccelStage(24, "accelerator resource allocation failed");
            nvaccelStartStep(kNmxStartReturnFalse, -1, "accelerator resource allocation failed");
            cancelStartDiagWatchdog();
            removeStageOids();
#endif
            return false;
        }
#ifdef PHX_FB
        // Hide the plugin before the family can publish us. A matching notification
        // can run inline and its worker may restore the property during start.
        fMetalPlugin = copyProperty("MetalPluginName");
        if (fMetalPlugin) removeProperty("MetalPluginName");
#endif
#ifdef NMX_ACCEL
        nvaccelStartStep(kNmxStartFamilyBegin);
        nvaccelStage(12, "IOGraphicsAccelerator2::start begin");
#endif
        ALOG("start(%s): calling IOGraphicsAccelerator2::start — the family's own bring-up", provider ? provider->getName() : "?");
        bool r = IOGraphicsAccelerator2::start(provider);
#ifdef NMX_ACCEL
        nvaccelStage(13, r ? "IOGraphicsAccelerator2::start returned true" : "IOGraphicsAccelerator2::start returned false");
        nvaccelStartStep(kNmxStartFamilyReturned, -1,
                         r ? "IOGraphicsAccelerator2::start returned true" : "IOGraphicsAccelerator2::start returned false");
#endif
        ALOG("IOGraphicsAccelerator2::start -> %d", r);
        if (r && fConfigRejected) {
            ALOG("refusing accelerator with rejected family configuration");
            IOGraphicsAccelerator2::stop(provider);
            r = false;
        }
        if (r) {
            // Tells the Metal plugin that NVAccel gates reads of surfaces WindowServer's GPU is still writing:
            // pageoff leaves them wired and copied presents keep the previous frame until an explicit completion mark.
            // This preserves the commit-time VRAM mark without copying unfinished pixels into a CPU shadow.
            setProperty("NVAccelSurfaceWait", 1ULL, 32);
            if (phxFirebatECEnabled(fPCI)) {
                if (vm_offset_t va = ml_io_map(0xFE0B0400, 0x100)) {
                    volatile uint8_t *ec = (volatile uint8_t *)va;
                    ec[0x04] = 0x01; // OSFG = 1 (OS handshake alive)
                    ec[0x18] = 0x00; // FFFG = 0 (kill 100% full fan boost if active)
                    ec[0x32] = 0x82; // FCMI = 0x82 (Quiet Mode)
                    IOLog("PhxAccel: Firebat EC init: OSFG=1, FFFG=0, FCMI=0x82, FCMO=0x%02x\n", ec[0x31]);
                } else ALOG("Firebat EC BAR map failed");
            } else ALOG("Firebat EC init skipped (requires -phxfirebat and Firebat U6C)");
 #ifdef NMX_ACCEL
            nvaccelStage(17, "carrier allocation begin");
 #endif
            for (unsigned i = 0; i < NV_CARRIERS; i++) {
 #ifdef NMX_ACCEL
                nvaccelStartStep(kNmxStartCarrierAllocBegin, (SInt32)i);
 #endif
                IOAccelNVRMCarrier *c = OSTypeAlloc(IOAccelNVRMCarrier);
                if (!c) {
 #ifdef NMX_ACCEL
                    nvaccelStartStep(kNmxStartCarrierAllocReturned, (SInt32)i, "allocation returned NULL");
 #endif
                    break;
                }
 #ifdef NMX_ACCEL
                nvaccelStartStep(kNmxStartCarrierAllocReturned, (SInt32)i, "allocation returned a carrier");
                nvaccelStartStep(kNmxStartCarrierInitBegin, (SInt32)i);
 #endif
                const bool initOK = c->init();
 #ifdef NMX_ACCEL
                nvaccelStartStep(kNmxStartCarrierInitReturned, (SInt32)i,
                                 initOK ? "init returned true" : "init returned false");
 #endif
                if (!initOK) { c->release(); break; }
 #ifdef NMX_ACCEL
                nvaccelStartStep(kNmxStartCarrierAttachBegin, (SInt32)i);
 #endif
                const bool attachOK = c->attach(this);
 #ifdef NMX_ACCEL
                nvaccelStartStep(kNmxStartCarrierAttachReturned, (SInt32)i,
                                 attachOK ? "attach returned true" : "attach returned false");
 #endif
                if (!attachOK) { c->release(); break; }
 #ifdef NMX_ACCEL
                nvaccelStartStep(kNmxStartCarrierStartBegin, (SInt32)i);
 #endif
                const bool startOK = c->start(this);
 #ifdef NMX_ACCEL
                nvaccelStartStep(kNmxStartCarrierStartReturned, (SInt32)i,
                                 startOK ? "start returned true" : "start returned false");
 #endif
                if (!startOK) { c->detach(this); c->release(); break; }
                fCarriers[i] = c;
 #ifdef NMX_ACCEL
                nvaccelStartStep(kNmxStartCarrierReady, (SInt32)i);
 #endif
            }
            { unsigned n = 0; for (unsigned i = 0; i < NV_CARRIERS; i++) if (fCarriers[i]) n++;
              ALOG("user-client carriers: %u of %u ready (each holds ~1019 clients before "
                   "IOService::attach starts sleeping)", n, (unsigned)NV_CARRIERS); }
            if (!fCarriers[0] || !publishOwner()) {
                ALOG("no user-client carrier or accelerator already active");
                detachCarriers();
                IOGraphicsAccelerator2::stop(provider);
                r = false;
            }
        }
        if (r) {
            __atomic_store_n(&gEnableAccel, &NVAccel::enableFromHook, __ATOMIC_RELEASE);
 #ifdef NMX_ACCEL
            nvaccelStartStep(kNmxStartFanWorkerBegin);
            nvaccelStage(16, "fan worker setup begin");
 #endif
            armFanWorker();
 #ifdef NMX_ACCEL
            nvaccelStartStep(kNmxStartFanWorkerReturned);
            nvaccelStartStep(kNmxStartEnableHookBegin);
            nvaccelStage(18, "carriers ready; enableAccelerator begin");
 #endif
            enableFromHook("start");
 #ifdef NMX_ACCEL
            nvaccelStartStep(kNmxStartEnableHookReturned);
            nvaccelStage(19, "enableAccelerator returned");
 #endif
 #ifdef NMX_ACCEL
            nvaccelStartStep(kNmxStartFramebufferSweepBegin);
 #endif
            const unsigned framebufferCount = fDM ? fDM->getFramebufferCount() : 0xFFFFFFFFu;
            ALOG("display machine framebuffer count after the family sweep = %u", framebufferCount);
 #ifdef NMX_ACCEL
            nvaccelStartStep(kNmxStartFramebufferSweepReturned);
 #endif
#ifdef NMX_ACCEL
#ifdef PHX_FB
            // PhxAccel: the 780M drives its own panel (PhxFB): WindowServer composites on this accelerator once
            // debug.nvaccelfb registers the panel and WindowServer restarts
            nvaccelStartStep(kNmxStartFramebufferMatchingBegin);
            nvaccelStage(20, "PhxAMDFB service matching begin");
            OSDictionary *fbm = serviceMatching("PhxAMDFB");
            nvaccelStartStep(kNmxStartFramebufferMatchingReturned);
            nvaccelStage(21, "PhxAMDFB service matching returned");
            ALOG("AMD accelerator up: watching for PhxFB (the 780M panel) -> WindowServer composites here");
#else
            // AMD/Intel: the Metal device is for apps; WindowServer draws into NMXGPU's framebuffer, and the plugin copies
            // finished frames into the IOSurfaces it reads (the headless path NVIDIA laptops use)
            nvaccelInstallSysctl();
            gNvHeadless = 1;
            setProperty("NMXAccelHeadless", kOSBooleanTrue);
            ALOG("AMD/Intel accelerator up: Metal device for apps, frames copied to the framebuffer WindowServer draws");
            OSDictionary *fbm = nullptr;
#endif
#else
            OSDictionary *fbm = serviceMatching("NVRMNVDAFramebuffer");
#endif
            if (fbm) {
                fFBNote = addMatchingNotification(gIOFirstPublishNotification, fbm, &NVAccel::fbPublished, this, nullptr, 0);
                fbm->release();
                ALOG("watching for NVRMFramebuffer to publish -> notifier %p", fFBNote);
                // a laptop whose built-in panel is on the Intel GPU: NMIntelFB publishes as head 4 of this accelerator
                if (OSDictionary *im = serviceMatching("NMIntelFB")) {
                    fIntelNote = addMatchingNotification(gIOFirstPublishNotification, im, &NVAccel::fbPublished, this, nullptr, 0);
                    im->release();
                    ALOG("watching for an Intel built-in panel (NMIntelFB) -> notifier %p", fIntelNote);
                }
                nvaccelStartStep(kNmxStartSysctlInstallBegin);
                nvaccelInstallSysctl();
                nvaccelStartStep(kNmxStartSysctlInstallReturned);
 #ifdef NMX_ACCEL
                nvaccelStage(22, "accelerator sysctls installed");
 #endif
#ifndef PHX_FB
                fMetalPlugin = copyProperty("MetalPluginName");
                if (fMetalPlugin) removeProperty("MetalPluginName");
#endif
                if (fMetalPlugin) armHeadlessCheck();
            } else ALOG("no framebuffer matching dictionary");
#ifdef PHX_FB
            if (!fFBNote) {
                ALOG("required PhxAMDFB notifier unavailable");
                stopWorkers();
                clearOwner();
                detachCarriers();
                IOGraphicsAccelerator2::stop(provider);
                r = false;
            }
#endif
        }
        if (r) {
            __atomic_store_n(&fClientsReady, true, __ATOMIC_RELEASE);
 #ifdef NMX_ACCEL
            nvaccelStartStep(kNmxStartServiceRegisterBegin);
            nvaccelStage(14, "accelerator service register begin");
 #endif
            registerService();
            ALOG("accelerator service published");
            if (fFBs[0]) schedulePublishRegistration();
 #ifdef NMX_ACCEL
            nvaccelStartStep(kNmxStartServiceRegisterReturned);
            nvaccelStage(15, "accelerator service registered");
 #endif
        } else {
            drainCall(fPubCall);
#ifdef PHX_FB
            if (fMetalPlugin) {
                setProperty("MetalPluginName", fMetalPlugin);
                fMetalPlugin->release();
                fMetalPlugin = nullptr;
            }
#endif
            // Kept until free(): an in-flight hook may still hold an Active reference.
        }
#ifdef NMX_ACCEL
        nvaccelStage(r ? 23 : 24, r ? "start returning true" : "start returning false");
        nvaccelStartStep(r ? kNmxStartReturnTrue : kNmxStartReturnFalse);
        cancelStartDiagWatchdog();
        if (!r) removeStageOids();
#endif
        return r;
    }
    virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE {
        __atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
        __atomic_store_n(&fClientsReady, false, __ATOMIC_RELEASE);
#ifdef NMX_ACCEL
        cancelStartDiagWatchdog();
#endif
        stopWorkers();
#ifdef NMX_ACCEL
        removeStageOids();
#endif
        clearOwner();
        // Keep the allocation references until free() for in-flight client opens.
        for (auto *c : fCarriers) if (c && c->getProvider() == this) {
            c->stop(this);
            c->detach(this);
        }
        ALOG("stop"); IOGraphicsAccelerator2::stop(provider);
    }
    void stopWorkers() {
        __atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
        if (fFBNote) { fFBNote->remove(); fFBNote = nullptr; }
        if (fIntelNote) { fIntelNote->remove(); fIntelNote = nullptr; }
        drainCall(fPubCall);
        // Public thread_call_cancel does not wait for an executing worker.
        // Pub worker retains Active and checks fStopping inside this lock.
        if (fRegLock) { IOLockLock(fRegLock); IOLockUnlock(fRegLock); }
        drainCall(fHeadlessCall);
        drainCall(fFanCall);
        nvaccelRemoveSysctl();
    }
    void detachCarriers() {
        // Only used on startup rollback, before any user clients are admitted.
        for (auto *&c : fCarriers) if (c) {
            c->stop(this);
            c->detach(this);
            c->release();
            c = nullptr;
        }
    }
    void free() APPLE_KEXT_OVERRIDE {
        // Last reference: no callbacks or Active readers can still use these fields.
        if (fRegLock) IOLockFree(fRegLock);
        if (fMetalPlugin) fMetalPlugin->release();
        if (fFB) fFB->release();
        for (auto *fb : fFBs) if (fb) fb->release();
        for (auto *c : fCarriers) if (c) c->release();
        if (fStamps) { fStamps->complete(); fStamps->release(); }
        for (auto *range : fRanges) if (range) range->release();
        if (fSymAlloc) fSymAlloc->release();
        if (fSymFree) fSymFree->release();
        if (fSymScanout) fSymScanout->release();
#ifdef NMX_ACCEL
        if (fNative) fNative->release();
#endif
        if (fNVRM) fNVRM->release();
        IOGraphicsAccelerator2::free();
    }
    virtual IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(NVAccel, IOGraphicsAccelerator2)
NVAccel *NVAccel::gAccel = nullptr;
IOSimpleLock *NVAccel::gOwnerLock = nullptr;

bool NVDisplayPipe::init(IOGraphicsAccelerator2 *accel, IOAccelDisplayMachine *dm,
                         IOFramebuffer *fb, unsigned index)
{
    ALOG("pipe init begin slot=%u", index);
    if (!accel || !dm || !fb || index >= 16) return false;
    const bool ok = IOAccelLegacyDisplayPipe::init(accel, dm, fb, index);
    ALOG("pipe init returned=%u slot=%u", (unsigned)ok, index);
    return ok;
}

IOAccelMemory *NVDisplayPipe::initFramebufferResource(unsigned int index, IOAccelResource2 *res)
{
    if (!gNvScanout) {
        ALOG("NVDisplayPipe::initFramebufferResource(index %u): scanout gate CLOSED -- returning NULL, "
             "which is the family's own default (sysctl debug.nvaccelfb=3 opens it)", index);
        return nullptr;
    }
    NVAccel::Active activeOwner;
    NVAccel *a = activeOwner.ptr;
    if (!a || !res) { ALOG("NVDisplayPipe::initFramebufferResource: no accelerator or no resource"); return nullptr; }
    unsigned head = 0;
    IOService *fb = a->pipeFramebuffer(this, &head);
    if (!fb) {
        ALOG("NVDisplayPipe::initFramebufferResource(index %u): pipe %p drives framebuffer %p, which is none of ours -- "
             "refusing (never head 0's pages: that IS the bug)", index, this,
             *(void *const volatile *)((const uint8_t *)this + 0x98));
        return nullptr;
    }

    struct NVRMVramRequest r;
    for (unsigned i = 0; i < sizeof r; i++) ((volatile unsigned char *)&r)[i] = 0;
    r.version = NVRM_VRAM_ABI_VERSION;
    IOReturn ret = a->askFramebufferForScanout(&r, fb);
    if (ret == kIOReturnSuccess && r.kva && !r.phys) {
        // Another GPU's panel (NMIntelFB on a laptop without a MUX): its scanout is Intel memory with a CPU mapping and
        // no NVIDIA VRAM address. No vidmem may stand for it (addToAperture/getApertureMemoryDescriptor would hand
        // BAR1 offset 0 to the GPU), and none may be allocated in its place (fresh VRAM mapped here is the 10-10
        // os_map_kernel_space hang shape). NULL is the family's own default: frames reach this panel only through
        // performTransaction's copy into kva (debug.nvaccel_iop_ok_h4 counts them).
        ALOG("NVDisplayPipe::initFramebufferResource(head %u, index %u): CPU-only scanout %u x %u pitch %u (another GPU's "
             "panel) -- no framebuffer resource, frames are copied", head, index, r.width, r.height, r.pitch);
        return nullptr;
    }
    if (ret != kIOReturnSuccess || !r.phys || !r.actualSize) {
        ALOG("NVDisplayPipe::initFramebufferResource: framebuffer would not describe its scanout (0x%x)", (unsigned)ret);
        return nullptr;
    }

    OSObject *o = a->createVidMemory(nullptr, res, r.actualSize, nullptr);
    NVVidMemory *m = OSDynamicCast(NVVidMemory, o);
    if (!m) {
        ALOG("NVDisplayPipe::initFramebufferResource: createVidMemory gave %p, not an NVVidMemory", o);
        if (o) o->release();
        return nullptr;
    }
    m->fScanout = true;
    m->fPhys    = r.phys;
    m->fBytes   = r.actualSize;
    *(volatile unsigned long long *)((unsigned char *)m + 0xc8) = r.phys;
    ALOG("NVDisplayPipe::initFramebufferResource(head %u, index %u, res %p) -> vidmem %p over the LIVE SCANOUT "
         "phys 0x%llx %u x %u pitch %u (%llu bytes)",
         head, index, res, m, (unsigned long long)r.phys, r.width, r.height, r.pitch,
         (unsigned long long)r.actualSize);
    return (IOAccelMemory *)m;
}

static NVVidMemory *nvres_vidmem(IOAccelResource2 *r)
{
    if (!r) return nullptr;
    OSObject *o = *(OSObject **)((unsigned char *)r + 0x88);
    return OSDynamicCast(NVVidMemory, o);
}

bool NVResource::addToAperture()
{
    NVVidMemory *m = nvres_vidmem(this);
    if (fApLogged < 4) { fApLogged++;
        ALOG("NVResource::addToAperture -> true (vidmem %p phys 0x%llx %llu bytes, already in BAR1)",
             m, m ? m->fPhys : 0ull, m ? m->fBytes : 0ull); }
    return m && m->fPhys && m->fBytes;
}

void NVResource::removeFromAperture() { }

void *NVResource::getApertureMemoryDescriptor(unsigned long long *a0)
{
    if (a0) *a0 = 0;
    if (!gNvAperture) {
        if (fApLogged < 4) { fApLogged++;
            ALOG("NVResource::getApertureMemoryDescriptor: aperture gate CLOSED -- returning nullptr "
                 "(sysctl debug.nvaccelfb=4 opens it)"); }
        return nullptr;
    }
    if (fApDesc) return fApDesc;
    NVVidMemory *m = nvres_vidmem(this);
    if (!m || !m->fPhys || !m->fBytes) {
        if (fApLogged < 8) { fApLogged++;
            ALOG("NVResource::getApertureMemoryDescriptor: no BAR1-backed vidmem at +0x88 (mem %p)", m); }
        return nullptr;
    }
    IODeviceMemory *d = IODeviceMemory::withRange((IOPhysicalAddress)m->fPhys, (IOPhysicalLength)m->fBytes);
    if (!d) { ALOG("NVResource::getApertureMemoryDescriptor: IODeviceMemory::withRange(0x%llx, %llu) FAILED",
                   m->fPhys, m->fBytes); return nullptr; }
    fApDesc = d;
    if (fApLogged < 8) { fApLogged++;
        ALOG("NVResource::getApertureMemoryDescriptor -> %p over BAR1 phys 0x%llx (%llu bytes), offset 0",
             d, m->fPhys, m->fBytes); }
    return fApDesc;
}

static void nvSVForgetResource(NVResource *resource);

void NVResource::free()
{
    nvSVForgetResource(this);
    if (fApDesc) { fApDesc->release(); fApDesc = nullptr; }
    OSAddAtomic64(1, &gCntResFree);
    IOAccelResource2::free();
}

// 1 = a surface keeps its VRAM across the family's deallocPhysical/allocPhysical (see deallocPhysical).
static int gVmSticky = 1;
static SInt64 gCntVmParked, gCntVmUnparked, gCntVmParkReleased;

bool NVVidMemory::allocPhysical()
{
    if (fScanout) {
        if (!fPhys || !fBytes) { ALOG("NVVidMemory::allocPhysical(%p): scanout with no address", this); return false; }
        *(volatile unsigned long long *)((unsigned char *)this + 0xc8) = fPhys;
        ALOG("NVVidMemory::allocPhysical(%p): SCANOUT phys 0x%llx (%llu bytes) -- already backed, nothing allocated",
             this, fPhys, fBytes);
        return true;
    }
    if (fRmHandle) {
        ALOG("NVVidMemory::allocPhysical(%p): already backed by 0x%llx (%llu bytes) -- false, as AMD's does",
             this, fPhys, fBytes);
        return false;
    }
    const unsigned long long want = *(const volatile unsigned long long *)((const unsigned char *)this + 0x40);
    if (!want) { ALOG("NVVidMemory::allocPhysical(%p): length at +0x40 is 0 -- nothing to back", this); return false; }
    NVAccel::Active activeOwner;
    if (!activeOwner.ptr) { ALOG("NVVidMemory::allocPhysical(%p): no accelerator", this); return false; }
    if (fParkHandle) {
        if (fParkBytes >= want) {
            fRmHandle = fParkHandle; fKva = fParkKva; fPhys = fParkPhys; fBytes = fParkBytes; fAllocationCookie = fParkCookie;
            fParkHandle = nullptr; fParkKva = nullptr; fParkPhys = fParkBytes = fParkCookie = 0;
            *(volatile unsigned long long *)((unsigned char *)this + 0xc8) = fPhys;
            OSAddAtomic64(1, &gCntVmUnparked);
            return true;
        }
        releaseParked();   // the resource grew: its old VRAM cannot hold it
    }

    struct NVRMVramRequest r;
    for (unsigned i = 0; i < sizeof r; i++) ((volatile unsigned char *)&r)[i] = 0;
    r.version = NVRM_VRAM_ABI_VERSION;
    r.size    = want;
    IOReturn ret = activeOwner.ptr->askFramebufferForVram(&r, true);
    if (ret != kIOReturnSuccess || !r.handle || !r.phys) {
        OSAddAtomic64(1, &gCntVmRefused);
        ALOG("NVVidMemory::allocPhysical(%p): %llu bytes REFUSED by the framebuffer (0x%x)",
             this, want, (unsigned)ret);
        // once per boot: how much of the window this side holds as sticky parks (kept across the family's dealloc)
        static volatile SInt32 said = 0;
        if (OSCompareAndSwap(0, 1, &said))
            ALOG("VRAM refused: %lld allocs (%lld bytes), %lld deallocs (%lld bytes), %lld parked now",
                 (long long)gCntVmAlloc, (long long)gCntVmAllocBytes, (long long)gCntVmDealloc, (long long)gCntVmDeallocBytes,
                 (long long)(gCntVmParked - gCntVmUnparked - gCntVmParkReleased));
        return false;
    }
    fRmHandle = r.handle; fKva = r.kva; fPhys = r.phys; fBytes = r.actualSize; fAllocationCookie = r.allocationCookie;
    OSAddAtomic64(1, &gCntVmAlloc); OSAddAtomic64((SInt64)fBytes, &gCntVmAllocBytes);
    *(volatile unsigned long long *)((unsigned char *)this + 0xc8) = fPhys;
    ALOG("NVVidMemory::allocPhysical(%p): %llu bytes of REAL VRAM -- phys 0x%llx kva %p [BAR1 %llu]",
         this, fBytes, fPhys, fKva, r.mappedTotal);
    return true;
}

void NVVidMemory::deallocPhysical()
{
    if (fScanout) {
        ALOG("NVVidMemory::deallocPhysical(%p): SCANOUT -- not ours to free, only forgetting it", this);
        fPhys = 0; fBytes = 0; fScanout = false;
        *(volatile unsigned long long *)((unsigned char *)this + 0xc8) = 0;
        return;
    }
    if (!fRmHandle) return;
    OSAddAtomic64(1, &gCntVmDealloc); OSAddAtomic64((SInt64)fBytes, &gCntVmDeallocBytes);
    // The family frees a surface's VRAM after copying it back for the CPU, and backs the surface with new VRAM when the
    // GPU needs it again. The Metal plugin imported the old VRAM once and keeps drawing into it, so from then on the
    // display and every copy-back read new, never-written VRAM: black frames, and windows black until a drag made
    // WindowServer import the surface again. Parked instead, this VRAM is what the next allocPhysical hands back, so the
    // surface keeps the memory the plugin draws into. It is released when the resource goes away or outgrows it.
    if (gVmSticky) {
        releaseParked();
        fParkHandle = fRmHandle; fParkKva = fKva; fParkPhys = fPhys; fParkBytes = fBytes; fParkCookie = fAllocationCookie;
        OSAddAtomic64(1, &gCntVmParked);
    } else {
        releaseVram(fRmHandle, fKva, fBytes, fAllocationCookie);
    }
    fRmHandle = nullptr; fKva = nullptr; fPhys = 0; fBytes = 0; fAllocationCookie = 0;
    *(volatile unsigned long long *)((unsigned char *)this + 0xc8) = 0;
}

void NVVidMemory::releaseVram(void *handle, void *kva, unsigned long long bytes, unsigned long long cookie)
{
    struct NVRMVramRequest r;
    for (unsigned i = 0; i < sizeof r; i++) ((volatile unsigned char *)&r)[i] = 0;
    r.version = NVRM_VRAM_ABI_VERSION;
    r.handle = handle; r.kva = kva; r.actualSize = bytes; r.allocationCookie = cookie;
    NVAccel::Active activeOwner;
    if (activeOwner.ptr) activeOwner.ptr->askFramebufferForVram(&r, false);
}

void NVVidMemory::releaseParked()
{
    if (!fParkHandle) return;
    releaseVram(fParkHandle, fParkKva, fParkBytes, fParkCookie);
    fParkHandle = nullptr; fParkKva = nullptr; fParkPhys = fParkBytes = fParkCookie = 0;
    OSAddAtomic64(1, &gCntVmParkReleased);
}

void NVVidMemory::free()
{
    if (fRmHandle && !fScanout) {
        releaseVram(fRmHandle, fKva, fBytes, fAllocationCookie);
        fRmHandle = nullptr; fKva = nullptr; fPhys = 0; fBytes = 0; fAllocationCookie = 0;
    }
    releaseParked();
    IOAccelVidMemory::free();
}

class IOSurface {
public:
    IOMemoryDescriptor *getMemoryDescriptor() const;
    unsigned long long  getWidth() const;
    unsigned long long  getHeight() const;
    unsigned long long  getBytesPerRow() const;
    unsigned int        getPixelFormat() const;
    unsigned int        getSurfaceID() const;
};
class IOAccelDisplayPipeTransaction2 {
public:
    IOSurface *getPlaneIOSurface(unsigned int, unsigned int) const;
    OSObject  *getPlaneResource(unsigned int, unsigned int) const;
};

extern "C" void phxCarveFlipIfPending();   // defined in phxfb.cpp: show the freshly copied carve-out buffer
extern "C" int  phxCarveCached();          // phxfb.cpp: carve-out is mapped write-back, so the frame must be flushed
extern "C" int  phxCarveBufferIndex(const void *p);   // phxfb.cpp: 0/1 for a carve-out mapping, -1 otherwise

static int    gNvIop = 0;
static SInt64 gCntIopOk, gCntIopFail, gCntIopEmpty, gCntIopSrcRes, gCntIopSrcSurf, gCntIopBlank;
static SInt64 gCntIopOkHead[kNvMaxFB];
#define NVIOP_LOG_MAX 40
static unsigned gIopLogs = 0;
#define NVIOPLOG(fmt, ...) do { if (gIopLogs < NVIOP_LOG_MAX) { gIopLogs++; ALOG("iop: " fmt, ##__VA_ARGS__); } } while (0)
#define NVIOP_FAIL(rc, fmt, ...) do { OSAddAtomic64(1, &gCntIopFail); NVIOPLOG(fmt, ##__VA_ARGS__); return (rc); } while (0)

void NVDisplayPipe::iopDropSources()
{
    for (unsigned i = 0; i < kIopSrcSlots; i++) {
        NVIopSrc *e = &fIopSrc[i];
        if (e->map) { e->map->release(); e->map = nullptr; }
        if (e->md)  { e->md->complete(); e->md->release(); e->md = nullptr; }
        e->id = 0;
    }
}

void NVDisplayPipe::free()
{
    iopDropSources();
    IOAccelLegacyDisplayPipe::free();
}

const void *NVDisplayPipe::iopMapSurface(unsigned id, IOMemoryDescriptor *md, unsigned long long need)
{
    if (!md || !need) return nullptr;
    for (unsigned i = 0; i < kIopSrcSlots; i++)
        if (fIopSrc[i].md == md && fIopSrc[i].id == id && fIopSrc[i].map)
            return (fIopSrc[i].map->getLength() >= need) ? (const void *)fIopSrc[i].map->getVirtualAddress() : nullptr;
    if (md->getLength() < need) return nullptr;
    NVIopSrc *e = &fIopSrc[fIopNext % kIopSrcSlots]; fIopNext++;
    if (e->map) { e->map->release(); e->map = nullptr; }
    if (e->md)  { e->md->complete(); e->md->release(); e->md = nullptr; }
    e->id = 0;
    if (md->prepare() != kIOReturnSuccess) return nullptr;
    IOMemoryMap *m = md->map(kIOMapReadOnly);
    if (!m || !m->getVirtualAddress() || m->getLength() < need) {
        if (m) m->release();
        md->complete();
        return nullptr;
    }
    md->retain(); e->md = md; e->map = m; e->id = id;
    NVIOPLOG("mapped source surface 0x%x (%llu bytes) into slot %u", id, (unsigned long long)m->getLength(), (fIopNext - 1) % kIopSrcSlots);
    return (const void *)m->getVirtualAddress();
}

IOReturn NVDisplayPipe::validateTransaction(IOAccelDisplayPipeTransaction2 *)
{
    return kIOReturnSuccess;
}

static bool nvAccelIopAsyncBusy(const void *pipe);
static int gIopBench;   // debug.nvaccel_iop_bench: 1 = time a read-only pass over the next copied frame's source
static SInt64 gIopReadUs, gIopCopyUs, gIopCopyUsMax, gIopCopyUsSum;
// The present cadence against the panel's (PhxFB's VBL tick, phxfb.cpp): gaps between copied frames of about one
// refresh, two, three, or more (idle), and the summed delay from the last tick to each present.
extern uint64_t gPhxVblLastAbs, gPhxFrameAbs;
static uint64_t gIopLastAbs;
static SInt64 gCntIopGap[4], gIopPhaseUsSum;
static int gIopSse = 0;   // debug.nvaccel_iop_sse
static int gIopThreads = 8;   // debug.nvaccel_iop_threads: bands the frame is copied in
static int gIopWb = 0;   // debug.nvaccel_iop_wb: copy with plain stores into a write-back mapping, then clflush the band
// debug.nvaccel_dirty: copy only the rows that differ from the previous frame. The scan-out copy is MMIO-bound, so a
// pointer move (a few dozen rows) costs a fraction of a full 20 MB frame; a full repaint still copies everything.
static int gIopDirty = 0;
// One shadow per scan-out buffer. Double buffering alternates A/B, so a single shadow compares buffer A's rows against
// the frame last copied into B and skips rows that differ only between the buffers, leaving A stale.
static uint8_t *gIopShadow[2];
static size_t gIopShadowBytes[2];
static bool gIopShadowValid[2];   // false: the shadow does not describe the buffer yet, copy every row once
/* D6: validity is bound to the shape the shadow was built for (geometry, both strides, visible words and the l10r
   conversion). A format or pitch change in the same slot made the byte comparison lie. */
struct IopShadowKey { unsigned w, h, spr, dpr, words; int l10r; };
static IopShadowKey gIopShadowKey[2];
static IOLock *gIopShadowLock;
static unsigned gIopDirtyRows;
static IOLock *phxShadowLock(void) {
    if (!gIopShadowLock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gIopShadowLock)) IOLockFree(l);
    }
    return gIopShadowLock;
}
static void phxShadowInvalidateValid(void)
{
    IOLock *l = phxShadowLock();
    if (l) IOLockLock(l);
    for (int i = 0; i < 2; i++) gIopShadowValid[i] = false;
    if (l) IOLockUnlock(l);
}

extern "C" void phxIopShadowInvalidate(void)
{
    IOLock *l = phxShadowLock();
    if (l) IOLockLock(l);
    for (int i = 0; i < 2; i++) {
        if (gIopShadow[i]) { IOFree(gIopShadow[i], gIopShadowBytes[i]); gIopShadow[i] = nullptr; }
        gIopShadowBytes[i] = 0;
        gIopShadowValid[i] = false;
    }
    if (l) IOLockUnlock(l);
}
static int gIopPoolTest = 0;              // debug.nvaccel_iop_pooltest: measure a copy into contiguous RAM, no DCN touched
static SInt64 gIopPoolTestUs;
static IOBufferMemoryDescriptor *gIopPoolBuf;   // what a scan-out pool would be: contiguous, cacheable kernel memory
static uint64_t gIopPoolPhys;
static SInt64 gIopWbCopyUs, gIopWbFlushUs;   // the two halves, measured separately: a fast copy with a slow flush is no win
static bool cpuHasClflushopt() {
    uint32_t a = 7, b = 0, c = 0, d = 0;
    __asm__ __volatile__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    return (b >> 23) & 1u;   // CPUID.07H:EBX.CLFLUSHOPT
}
static bool cpuHasClwb() {
    uint32_t a = 7, b = 0, c = 0, d = 0;
    __asm__ __volatile__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    return (b >> 24) & 1u;   // CPUID.07H:EBX.CLWB
}

// One row of a copied frame in 64-byte steps: SSE4.1 streaming loads (movntdqa) and non-temporal stores (movntdq).
// Some of WindowServer's display surfaces are write-combined, and plain loads read those at ~0.5 GB/s: a frame from
// one took 13-30 ms against 1-2 ms, and the desktop stuttered (2026-10-20); movntdqa reads them a cache line at a time.
// Interrupts stay on: the surface's kernel mapping fills in on first touch, and a page fault with interrupts off
// panicked (performTransaction+0xe5b, 2026-10-20). x86 XNU switches the FPU lazily: the first SSE instruction traps
// (#NM) and loads the current thread's FPU state, which is saved across preemption from then on. That thread may be a
// user thread in a system call (WindowServer's), whose XMM registers the kernel does not save on entry, so the ten
// used here are saved first and put back after (WindowServer hung four times in a row while the first version, without
// this, was on; not proven to be the cause).
// bytes: a non-zero multiple of 64; src and dst 16-byte aligned. l10r narrows ARGB2101010 to XRGB8888 on the way.
static void nvIopRowSSE(const void *src, void *dst, unsigned long bytes, bool l10r)
{
    static const uint32_t kMask[16] __attribute__((aligned(16))) = {
        0x00ff0000u, 0x00ff0000u, 0x00ff0000u, 0x00ff0000u, 0x0000ff00u, 0x0000ff00u, 0x0000ff00u, 0x0000ff00u,
        0x000000ffu, 0x000000ffu, 0x000000ffu, 0x000000ffu, 0xff000000u, 0xff000000u, 0xff000000u, 0xff000000u,
    };
    uint8_t save[160] __attribute__((aligned(16)));
    __asm__ __volatile__(
        "movdqa %%xmm0, 0(%0)\n\t" "movdqa %%xmm1, 16(%0)\n\t" "movdqa %%xmm2, 32(%0)\n\t" "movdqa %%xmm3, 48(%0)\n\t"
        "movdqa %%xmm4, 64(%0)\n\t" "movdqa %%xmm5, 80(%0)\n\t" "movdqa %%xmm6, 96(%0)\n\t" "movdqa %%xmm7, 112(%0)\n\t"
        "movdqa %%xmm8, 128(%0)\n\t" "movdqa %%xmm9, 144(%0)\n\t"
        : : "r"(save) : "memory");
    if (l10r) {
#define NV_L10R_LANE(r) \
        "movdqa %%" r ", %%xmm8\n\t" "movdqa %%" r ", %%xmm9\n\t" \
        "psrld $6, %%" r "\n\t" "psrld $4, %%xmm8\n\t" "psrld $2, %%xmm9\n\t" \
        "pand %%xmm4, %%" r "\n\t" "pand %%xmm5, %%xmm8\n\t" "pand %%xmm6, %%xmm9\n\t" \
        "por %%xmm8, %%" r "\n\t" "por %%xmm9, %%" r "\n\t" "por %%xmm7, %%" r "\n\t"
        __asm__ __volatile__(
            "movdqa 0(%[m]), %%xmm4\n\t" "movdqa 16(%[m]), %%xmm5\n\t" "movdqa 32(%[m]), %%xmm6\n\t" "movdqa 48(%[m]), %%xmm7\n\t"
            "1:\n\t"
            "movntdqa 0(%[s]), %%xmm0\n\t" "movntdqa 16(%[s]), %%xmm1\n\t" "movntdqa 32(%[s]), %%xmm2\n\t" "movntdqa 48(%[s]), %%xmm3\n\t"
            NV_L10R_LANE("xmm0") NV_L10R_LANE("xmm1") NV_L10R_LANE("xmm2") NV_L10R_LANE("xmm3")
            "movntdq %%xmm0, 0(%[d])\n\t" "movntdq %%xmm1, 16(%[d])\n\t" "movntdq %%xmm2, 32(%[d])\n\t" "movntdq %%xmm3, 48(%[d])\n\t"
            "add $64, %[s]\n\t" "add $64, %[d]\n\t" "sub $64, %[n]\n\t" "jnz 1b\n\t"
            : [s] "+r"(src), [d] "+r"(dst), [n] "+r"(bytes)
            : [m] "r"(kMask)
            : "memory", "cc");
#undef NV_L10R_LANE
    } else {
        __asm__ __volatile__(
            "1:\n\t"
            "movntdqa 0(%[s]), %%xmm0\n\t" "movntdqa 16(%[s]), %%xmm1\n\t" "movntdqa 32(%[s]), %%xmm2\n\t" "movntdqa 48(%[s]), %%xmm3\n\t"
            "movntdq %%xmm0, 0(%[d])\n\t" "movntdq %%xmm1, 16(%[d])\n\t" "movntdq %%xmm2, 32(%[d])\n\t" "movntdq %%xmm3, 48(%[d])\n\t"
            "add $64, %[s]\n\t" "add $64, %[d]\n\t" "sub $64, %[n]\n\t" "jnz 1b\n\t"
            : [s] "+r"(src), [d] "+r"(dst), [n] "+r"(bytes)
            :
            : "memory", "cc");
    }
    __asm__ __volatile__(
        "movdqa 0(%0), %%xmm0\n\t" "movdqa 16(%0), %%xmm1\n\t" "movdqa 32(%0), %%xmm2\n\t" "movdqa 48(%0), %%xmm3\n\t"
        "movdqa 64(%0), %%xmm4\n\t" "movdqa 80(%0), %%xmm5\n\t" "movdqa 96(%0), %%xmm6\n\t" "movdqa 112(%0), %%xmm7\n\t"
        "movdqa 128(%0), %%xmm8\n\t" "movdqa 144(%0), %%xmm9\n\t"
        : : "r"(save) : "memory");
}
// A copied frame completes on the VBL tick after it was copied, as a flip latches at the next vblank. Completed at once,
// WindowServer presented twice within one refresh whenever an app's update came between its own ticks, then skipped the
// next: frames 3-4 ms apart followed by 12-16 ms gaps, 97 presents a second on a 120 Hz panel (2026-10-21). The
// accelerator re-checks on each VBL interrupt while a transaction is pending; past two refreshes the frame completes
// regardless (debug.nvaccel_iop_vsync, 0 = complete at once).
extern volatile uint64_t gPhxVblSeq;

// The display side owns the tick; the present path reads it through the hardware contract instead of the global.
// Connector 0 is the internal panel; the counter itself is global.
static bool phxNativeVblankRead(void *, uint8_t connector, uint64_t *sequence) {
    if (!sequence || connector != 0)
        return false;
    *sequence = __atomic_load_n(&gPhxVblSeq, __ATOMIC_ACQUIRE);
    return true;
}

static bool phxNativeVblankWait(void *, uint8_t connector, uint64_t target, uint64_t timeoutNs) {
    if (connector != 0 || !timeoutNs)
        return false;
    uint64_t waited = 0;
    while (__atomic_load_n(&gPhxVblSeq, __ATOMIC_ACQUIRE) < target) {
        if (waited >= timeoutNs)
            return false;
        if (waited < 1000000ull) {
            IODelay(50);
            waited += 50000ull;
        } else {
            IOSleep(1);
            waited += 1000000ull;
        }
    }
    return true;
}

static PhxHardwareOps phxVblankOps() {
    PhxHardwareOps ops{};
    ops.abiVersion = 2;
    ops.backend = PhxHardwareBackendKind::Native;
    ops.context = const_cast<void *>(reinterpret_cast<const volatile void *>(&gPhxVblSeq));
    ops.vblankRead = phxNativeVblankRead;
    ops.vblankWait = phxNativeVblankWait;
    return ops;
}

static uint64_t phxVblankSeq() {
    uint64_t seq = 0;
    const PhxHardwareOps ops = phxVblankOps();
    if (phxHardwareVblankRead(ops, PhxHardwareBackendKind::Native, 0, &seq) == PhxHardwareError::None)
        return seq;
    return __atomic_load_n(&gPhxVblSeq, __ATOMIC_ACQUIRE);
}

static int gIopVsync = 0;   // phxboot turns it on once the panel is armed
static SInt64 gCntIopVsyncWaits, gCntIopVsyncLate;
bool NVDisplayPipe::isTransactionComplete(IOAccelDisplayPipeTransaction2 *)
{
    if (gNvIop == 0 || nvAccelIopAsyncBusy(this)) return false;
    if (!gIopVsync || !gPhxFrameAbs || !fIopVblSeq) return true;
    if (phxVblankSeq() != fIopVblSeq) { fIopVblSeq = 0; return true; }
    if (mach_absolute_time() - gIopLastAbs > 2 * gPhxFrameAbs) { OSAddAtomic64(1, &gCntIopVsyncLate); fIopVblSeq = 0; return true; }
    OSAddAtomic64(1, &gCntIopVsyncWaits);
    return false;
}

static void nvAccelSurfScanoutSync(IOSurface *s);
static bool nvAccelSurfCopyReady(IOSurface *s, unsigned head);
static bool nvAccelIopFlip(IOService *fb, unsigned head, IOSurface *s, void *pipe);
static bool nvSurfWaitReady(unsigned int id);
static void nvAccelIopHome(IOService *fb, unsigned head);

// One horizontal band of the frame. The copy is the whole present cost on this panel (~30 ms for 2880x1800 through the
// BAR): one core leaves WindowServer at ~28 fps, and the memory system, not the CPU, is the limit, so the rows are split
// across cores (2026-12-07). Each band keeps the per-row paths the single-threaded loop used.
struct NVIopSlice {
    const volatile unsigned int *src;
    volatile unsigned int *dst;
    unsigned spr, dpr, words, y0, y1;
    bool l10r, sse, wide;
    volatile int started, done;   // 0 = unclaimed, 1 = worker owns it, 2 = main thread owns it
};
static NVIopSlice gIopSlices[8];
static thread_call_t gIopSliceCall[8];
static volatile int gIopSliceDone;

static void nvIopCopyRows(const volatile unsigned int *src, unsigned spr, volatile unsigned int *d, unsigned dpr,
                          unsigned words, unsigned y0, unsigned y1, bool l10r, bool sse, bool wide)
{
    for (unsigned y = y0; y < y1; y++) {
        const volatile unsigned int *sp = src + (unsigned long)y * spr;
        volatile unsigned int *dp = d + (unsigned long)y * dpr;
        unsigned x = 0;
        if (sse && words >= 16) {
            x = words & ~15u;   // 64-byte steps; the rest of the row takes the paths below
            nvIopRowSSE((const void *)sp, (void *)(uintptr_t)dp, (unsigned long)x * 4, l10r);
        }
        if (wide) {
            const volatile uint64_t *sq = (const volatile uint64_t *)sp;
            uint64_t *dq = (uint64_t *)(uintptr_t)dp;
            const unsigned pairs = words / 2;
            if (l10r) {
                for (unsigned i = x / 2; i < pairs; i++) {
                    const uint64_t v = sq[i];
                    const uint64_t px = ((v >> 6) & 0x00ff000000ff0000ull) | ((v >> 4) & 0x0000ff000000ff00ull) | ((v >> 2) & 0x000000ff000000ffull);
                    __asm__ __volatile__("movnti %1, %0" : "=m"(dq[i]) : "r"(0xff000000ff000000ull | px));
                }
            } else {
                for (unsigned i = x / 2; i < pairs; i++) __asm__ __volatile__("movnti %1, %0" : "=m"(dq[i]) : "r"((uint64_t)sq[i]));
            }
            if (x < pairs * 2) x = pairs * 2;
        }
        unsigned int *dw = (unsigned int *)(uintptr_t)dp;
        for (; x < words; x++) {
            const unsigned v = sp[x];
            const unsigned px = l10r ? 0xff000000u | ((v >> 6) & 0xff0000u) | ((v >> 4) & 0xff00u) | ((v >> 2) & 0xffu) : v;
            __asm__ __volatile__("movnti %1, %0" : "=m"(dw[x]) : "r"(px));
        }
    }
}

static void nvIopSliceWorker(thread_call_param_t p0, thread_call_param_t)
{
    NVIopSlice *s = (NVIopSlice *)p0;
    // SC-13: the main thread may try to take a timed-out band over; CAS makes exactly one owner. A band already owned
    // by the main thread is not copied twice.
    if (!OSCompareAndSwap(0, 1, (volatile UInt32 *)&s->started)) {
        OSAddAtomic(1, &gIopSliceDone);
        return;
    }
    nvIopCopyRows(s->src, s->spr, s->dst, s->dpr, s->words, s->y0, s->y1, s->l10r, s->sse, s->wide);
    s->done = 1;
    OSAddAtomic(1, &gIopSliceDone);
}
IOReturn NVDisplayPipe::performTransaction(IOAccelDisplayPipeTransaction2 *txn)
{
    NVSurfReadLease surfaceReadLease;
    if (!gNvIop) return (IOReturn)0xe00002c7;
    if (!txn) NVIOP_FAIL(kIOReturnBadArgument, "performTransaction(NULL)");
    NVAccel::Active activeOwner;
    NVAccel *a = activeOwner.ptr;
    unsigned head = 0;
    IOService *fb = a ? a->pipeFramebuffer(this, &head) : nullptr;
    if (!fb) NVIOP_FAIL(kIOReturnNotAttached, "no accelerator, or pipe %p drives a framebuffer that is none of ours", this);

    IOSurface *s  = txn->getPlaneIOSurface(0, 0);
    OSObject  *ro = txn->getPlaneResource(0, 0);
    if (!s && !ro) { OSAddAtomic64(1, &gCntIopEmpty); return kIOReturnSuccess; }
    // WindowServer switches the display surface to 10-bit 'l10r' (ARGB2101010) once colour management is up. The GPU
    // copy moves the bytes verbatim, so the framebuffer is told which DCN pixel format to scan together with the
    // surface id; the CPU fallback still narrows 10 -> 8 while copying.
    const uint32_t surfPixelFormat = s ? s->getPixelFormat() : 0u;
    const bool surfL10r = surfPixelFormat == 0x6C313072u;

    const volatile unsigned int *src = nullptr; unsigned w = 0, h = 0, pitch = 0; bool fromRes = false, l10r = false;
    NVResource *res = OSDynamicCast(NVResource, ro);
    NVVidMemory *vm = res ? nvres_vidmem(res) : nullptr;
    static SInt32 gIopK6Logs;
    if (gIopK6Logs < 6) {
        OSIncrementAtomic(&gIopK6Logs);
        const unsigned char *kr = (const unsigned char *)res;
        ALOG("iop: K6 plane 0: surface %s id 0x%x %ux%u row %u fmt 0x%08x | resource %s w %u h %u +0xb8 %u +0xc0 %u vidmem %llu bytes kva %d scanout %d",
             s ? "yes" : "NO", s ? (unsigned)s->getSurfaceID() : 0u, s ? (unsigned)s->getWidth() : 0u, s ? (unsigned)s->getHeight() : 0u,
             s ? (unsigned)s->getBytesPerRow() : 0u, s ? (unsigned)s->getPixelFormat() : 0u,
             ro ? ro->getMetaClass()->getClassName() : "(none)",
             res ? (unsigned)*(const volatile unsigned short *)(kr + 0xb0) : 0u, res ? (unsigned)*(const volatile unsigned short *)(kr + 0xb2) : 0u,
             res ? *(const volatile unsigned int *)(kr + 0xb8) : 0u, res ? *(const volatile unsigned int *)(kr + 0xc0) : 0u,
             vm ? (unsigned long long)vm->fBytes : 0ull, (vm && vm->fKva) ? 1 : 0, vm ? (int)vm->fScanout : -1);
    }
    // The transaction often precedes the render fence. Waiting for CPU access
    // here would discard the identity needed by the plugin when that fence lands.
    if (s && (surfPixelFormat == 0x42475241u || surfL10r) &&
        phxPublishGpuSurface(fb, s->getSurfaceID(), s->getWidth(), s->getHeight(), s->getBytesPerRow(), surfPixelFormat))
        return kIOReturnSuccess;
    if (!s && vm && vm->fKva) {
        const unsigned char *rr = (const unsigned char *)res;
        w     = *(const volatile unsigned short *)(rr + 0xb0);
        h     = *(const volatile unsigned short *)(rr + 0xb2);
        pitch = *(const volatile unsigned int   *)(rr + 0xb8);
        if ((unsigned long long)pitch < 4ull * w) NVIOP_FAIL(kIOReturnBadArgument, "resource %ux%u: +0xb8 reads %u, which is not a row pitch (need >= %u) — not a surface buffer", w, h, pitch, 4u * w);
        if ((unsigned long long)h * pitch > vm->fBytes) NVIOP_FAIL(kIOReturnOverrun, "resource %ux%u pitch %u exceeds its %llu bytes", w, h, pitch, (unsigned long long)vm->fBytes);
        src = (const volatile unsigned int *)vm->fKva; fromRes = true;
    } else if (s && !surfL10r && nvAccelIopFlip(fb, head, s, this)) {
        OSAddAtomic64(1, &gCntIopSrcSurf); OSAddAtomic64(1, &gCntIopOk); OSAddAtomic64(1, &gCntIopOkHead[head]);
        return kIOReturnSuccess;
    } else if (s) {
        // A copied frame must come from the surface's newest pixels. Copying while they were still only in VRAM put a
        // stale, one-colour buffer on the panel every other frame: full-screen flicker, 5 of 40 flicker recordings
        // (1.13-1.14.1), nvaccel_iop_blank about half of every copied frame, never on machines whose frames all flip.
        // Such a frame now keeps the previous picture on the panel instead.
        if (!nvSurfWaitReady(s->getSurfaceID())) return kIOReturnSuccess;   // not ready: keep the previous frame
        if (!nvAccelSurfCopyReady(s, head)) return kIOReturnSuccess;
        if (!surfaceReadLease.acquire(s->getSurfaceID())) return kIOReturnSuccess;
        const unsigned fmt = s->getPixelFormat();
        // WindowServer moves the display surface to 10-bit 'l10r' (ARGB2101010) once colour management is up; the panel
        // is 8-bit XRGB, so those frames are narrowed while copied
        l10r = fmt == 0x6C313072u;
        if (l10r) {
            static SInt32 gL10rCpuLogs;
            if (OSIncrementAtomic(&gL10rCpuLogs) < 4)
                ALOG("iop: surface 0x%x is 10-bit l10r, CPU path narrows it to 8-bit (GPU copy not active)",
                     (unsigned)s->getSurfaceID());
        }
        if (fmt != 0x42475241u && !l10r) NVIOP_FAIL(kIOReturnUnsupported, "surface 0x%x format 0x%08x is not BGRA or l10r", s->getSurfaceID(), fmt);
        const unsigned long long W = s->getWidth(), H = s->getHeight(), P = s->getBytesPerRow();
        if (!W || !H || P < 4 || W > 16384 || H > 16384 || P > 16384ull * 8) NVIOP_FAIL(kIOReturnBadArgument, "surface geometry %llux%llu pitch %llu", W, H, P);
        if (P < 4 * W || (P & 3)) NVIOP_FAIL(kIOReturnBadArgument, "surface %llux%llu: row pitch %llu is under 4*W or not word-aligned", W, H, P);
        IOMemoryDescriptor *md = s->getMemoryDescriptor();
        if (!md) NVIOP_FAIL(kIOReturnNoMemory, "surface 0x%x has no memory descriptor", s->getSurfaceID());
        src = (const volatile unsigned int *)iopMapSurface(s->getSurfaceID(), md, H * P);
        if (!src) NVIOP_FAIL(kIOReturnVMError, "surface 0x%x would not prepare/map %llu bytes", s->getSurfaceID(), H * P);
        { uint64_t p0 = 0; IOByteCount l0 = 0;
          p0 = md->getPhysicalSegment(0, &l0, kIOMemoryMapperNone);
          if (gIopK6Logs < 12) {
              ALOG("iop: K6 source phys 0x%llx (first segment %llu bytes of %llu)", (unsigned long long)p0,
                   (unsigned long long)l0, (unsigned long long)(H * P));
              uint64_t off = 0;
              for (int seg = 0; seg < 4 && off < H * P; seg++) {
                  IOByteCount len = 0;
                  uint64_t pa = md->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
                  ALOG("iop: K6   segment %d at offset %llu: phys 0x%llx len %llu", seg, (unsigned long long)off,
                       (unsigned long long)pa, (unsigned long long)len);
                  if (!len) break;
                  off += len;
              }
          } }
        w = (unsigned)W; h = (unsigned)H; pitch = (unsigned)P;
    } else {
        NVIOP_FAIL(kIOReturnUnsupported, "plane resource %p is not an NVResource with a CPU mapping, and there is no IOSurface", ro);
    }
    if (!w || !h || pitch < 4) NVIOP_FAIL(kIOReturnBadArgument, "source geometry %ux%u pitch %u", w, h, pitch);

    // Publish the pipe's surface id BEFORE asking the framebuffer for a destination: the ask refuses while a flip is
    // pending or a buffer is owned by the userspace DMA, and the plugin still needs the current id in exactly that
    // window. Availability of a buffer and the identity of the frame are independent states.
    {
        static unsigned long long ptN;
        const unsigned long long n = ptN++;
        const uint32_t sid = s ? (uint32_t)s->getSurfaceID() : 0u;
        const uint32_t prev = phxScanSurface();
        // This CPU copy produces 8-bit pixels; never offer a packed 10-bit source to the byte-copy producer.
        phxSetScanSurface(l10r ? 0u : sid);
        if (n < 64 || (n % 512) == 0 || (prev && sid != prev))
            IOLog("PhxScan: pt #%llu sid 0x%x %ux%u pitch %u prev 0x%x %s%s\n",
                  n, sid, w, h, pitch, prev, sid != prev ? "CHANGED" : "same",
                  !l10r && phxGpuCopyWanted() ? " gpu" : " cpu");
    }
    struct NVRMVramRequest q;
    for (unsigned i = 0; i < sizeof q; i++) ((volatile unsigned char *)&q)[i] = 0;
    q.version = NVRM_VRAM_ABI_VERSION;
    IOReturn ret = a->askFramebufferForScanout(&q, fb);
    if (ret != kIOReturnSuccess || !q.kva || q.pitch < 4 || !q.height) NVIOP_FAIL(kIOReturnNotReady, "framebuffer would not describe its scanout (0x%x kva %p pitch %u)", (unsigned)ret, q.kva, q.pitch);
    if (w != q.width || h != q.height) NVIOP_FAIL(kIOReturnBadArgument, "source %ux%u is not the scanout's %ux%u", w, h, q.width, q.height);

    nvAccelIopHome(fb, head);
    if (!l10r && phxGpuCopyWanted()) {
        // D4: reaching this point means phxPublishGpuSurface() did NOT accept this frame (pitch differs from the
        // scanout, no IOSurface, or the producer is not ready). The plugin cannot pick a SID that was not offered, so
        // withdraw it to keep the GPU producer from showing a stale frame, and let the CPU copy below be the only
        // producer instead of returning success with no copy at all.
        phxSetScanSurface(0);
    }
    const unsigned words = (((pitch < q.pitch) ? pitch : q.pitch) & ~3u) / 4;
    const unsigned spr = pitch / 4, dpr = q.pitch / 4;
    volatile unsigned int *d = (volatile unsigned int *)q.kva;
    if (gIopBench) {   // one read-only pass over the source first: tells a slow read side from a slow write side
        gIopBench = 0;
        const uint64_t r0 = mach_absolute_time();
        unsigned sum = 0;
        for (unsigned y = 0; y < h; y++) for (unsigned x = 0; x < words; x++) sum += src[(unsigned long)y * spr + x];
        uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time() - r0, &ns);
        gIopReadUs = (SInt64)(ns / 1000);
        ALOG("iop: bench: reading the %ux%u source took %llu us (sum 0x%x)", w, h, ns / 1000, sum);
    }
    const uint64_t t0 = mach_absolute_time();
    if (gPhxFrameAbs) {
        const uint64_t prev = gIopLastAbs, fr = gPhxFrameAbs;
        gIopLastAbs = t0;
        if (prev && t0 > prev) {
            const uint64_t g = t0 - prev;
            OSAddAtomic64(1, &gCntIopGap[g < fr * 3 / 2 ? 0 : g < fr * 5 / 2 ? 1 : g < fr * 7 / 2 ? 2 : 3]);
        }
        const uint64_t v = gPhxVblLastAbs;
        if (v && t0 > v) { uint64_t ns; absolutetime_to_nanoseconds(t0 - v, &ns); OSAddAtomic64((SInt64)(ns / 1000), &gIopPhaseUsSum); }
    }
    // 8 bytes (two pixels) per access when both sides allow it: half the uncached-side transactions of the dword loop.
    // Non-temporal stores (movnti, general registers only): the scan-out's system-RAM view (PhxFB) maps write-back
    // whatever cache mode it asks for, and plain stores left the frame in the CPU cache while the panel scanned the stale
    // DRAM under it, in stripes (2026-10-20). Through the BAR (uncached) they behave as plain stores.
    const bool wide = ((((uintptr_t)src | (uintptr_t)d) & 7) == 0) && !(spr & 1) && !(dpr & 1);
    const bool sse = gIopSse && ((((uintptr_t)src | (uintptr_t)d) & 15) == 0) && !(spr & 3) && !(dpr & 3);
    if (gIopPoolTest && src) {
        gIopPoolTest = 0;
        const size_t bytes = (size_t)dpr * 4u * h;
        if (!gIopPoolBuf) {
            gIopPoolBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, 0x0000FFFFFFFFF000ull);
            if (gIopPoolBuf) {
                gIopPoolBuf->prepare();
                gIopPoolPhys = gIopPoolBuf->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
            }
        }
        if (gIopPoolBuf && gIopPoolBuf->getLength() >= bytes) {
            const uint64_t poolStart = mach_absolute_time();
            bcopy((const void *)src, gIopPoolBuf->getBytesNoCopy(), bytes);
            const uint64_t t1 = mach_absolute_time();
            gIopPoolTestUs = (SInt64)((t1 - poolStart) / 1000);
            ALOG("pooltest: %zu bytes into contiguous RAM at phys 0x%llx in %lld us (no DCN register touched)",
                 bytes, (unsigned long long)gIopPoolPhys, gIopPoolTestUs);
        }
    }
    if (gIopWb) {
        phxShadowInvalidateValid();   // D6: this path writes the destination without updating any shadow
        // The scan-out's CPU view is mapped write-back on UMA RAM (not on the BAR): plain stores run at cache speed,
        // then a writeback instruction pushes the band to the DRAM the display engine scans. Through the BAR the same
        // frame took ~28 ms (~650 MB/s, MMIO-bound). CLWB keeps the lines valid, CLFLUSHOPT is the next best.
        const size_t bytes = (size_t)dpr * 4u * h;
        const uint64_t c0 = mach_absolute_time();
        // D3: keep per-row strides and the l10r narrowing — a flat bcopy dropped both (padding and colour conversion).
        nvIopCopyRows(src, spr, d, dpr, words, 0, h, l10r, sse, wide);
        const uint64_t c1 = mach_absolute_time();
        const uint8_t *p = (const uint8_t *)(uintptr_t)d;
        static int flushKind = -1;
        if (flushKind < 0) {
            flushKind = cpuHasClwb() ? 1 : cpuHasClflushopt() ? 2 : 0;
            ALOG("iop wb: writeback instruction %s", flushKind == 1 ? "CLWB" : flushKind == 2 ? "CLFLUSHOPT" : "CLFLUSH");
        }
        if (flushKind == 1) {
            for (size_t off = 0; off < bytes; off += 64) __asm__ __volatile__("clwb (%0)" :: "r"(p + off) : "memory");
        } else if (flushKind == 2) {
            for (size_t off = 0; off < bytes; off += 64) __asm__ __volatile__("clflushopt (%0)" :: "r"(p + off) : "memory");
        } else {
            for (size_t off = 0; off < bytes; off += 64) __asm__ __volatile__("clflush (%0)" :: "r"(p + off) : "memory");
        }
        const uint64_t c2 = mach_absolute_time();
        gIopWbCopyUs = (SInt64)((c1 - c0) / 1000);
        gIopWbFlushUs = (SInt64)((c2 - c1) / 1000);
    } else if (gIopDirty) {
        // Row-diff copy: the previous frame for THIS destination lives in gIopShadow[bi] (kernel memory), and only rows
        // that changed are pushed through the BAR. Two destinations alternate, so each keeps its own shadow; a missing
        // index (-1, the firmware framebuffer) falls back to slot 0.
        const size_t rowBytes = (size_t)spr * 4u;
        const size_t need = rowBytes * h;
        int bi = phxCarveBufferIndex((const void *)d);
        if (bi < 0 || bi > 1) bi = 0;
        uint8_t *&shadow = gIopShadow[bi];
        size_t &shadowBytes = gIopShadowBytes[bi];
        bool &shadowValid = gIopShadowValid[bi];
        // SC-14: the sysctl/mode-transition invalidate must not free the shadow while this copy is using it.
        IOLock *shadowLock = phxShadowLock();
        if (shadowLock) IOLockLock(shadowLock);
        if (!shadow || shadowBytes != need) {
            if (shadow) { IOFree(shadow, shadowBytes); shadow = nullptr; }
            shadow = (uint8_t *)IOMalloc(need);
            shadowBytes = shadow ? need : 0;
            shadowValid = false;   // a fresh (or resized) shadow has no content to compare against
            ALOG("iop dirty: shadow %d %zu bytes %s", bi, need, shadow ? "allocated" : "FAILED");
        }
        {
            IopShadowKey key = { w, h, spr, dpr, words, l10r ? 1 : 0 };
            if (memcmp(&key, &gIopShadowKey[bi], sizeof key) != 0) {
                shadowValid = false;   // D6: another shape in this slot: compare nothing, copy everything once
                gIopShadowKey[bi] = key;
            }
        }
        unsigned changed = 0;
        if (shadow) {
            for (unsigned y = 0; y < h; y++) {
                const uint8_t *srow = (const uint8_t *)(const void *)src + (size_t)y * rowBytes;
                uint8_t *shrow = shadow + (size_t)y * rowBytes;
                // memset 0xff as "first frame" was wrong: a source row that really is 0xff was skipped. Use a flag.
                if (shadowValid && memcmp(srow, shrow, rowBytes) == 0) continue;
                nvIopCopyRows(src, spr, d, dpr, words, y, y + 1, l10r, sse, wide);
                memcpy(shrow, srow, rowBytes);
                changed++;
            }
            shadowValid = true;
        } else {
            nvIopCopyRows(src, spr, d, dpr, words, 0, h, l10r, sse, wide);
            changed = h;
        }
        gIopDirtyRows = changed;
        if (shadowLock) IOLockUnlock(shadowLock);
    } else {
    if (!gIopDirty) phxShadowInvalidateValid();   // D6: frames copied outside the dirty path bypass the shadows
    unsigned nthreads = 1;
    if (gIopThreads > 1 && h >= 64 && words >= 64) {
        unsigned want = (unsigned)gIopThreads; if (want > 8) want = 8;
        unsigned ready = 0;
        for (unsigned i = 0; i < want; i++) {
            if (!gIopSliceCall[i]) gIopSliceCall[i] = thread_call_allocate(nvIopSliceWorker, &gIopSlices[i]);
            if (!gIopSliceCall[i]) break;
            ready++;
        }
        if (ready >= 2) {
            nthreads = ready;
            gIopSliceDone = 0;
            for (unsigned i = 0; i < nthreads; i++) {
                NVIopSlice *sl = &gIopSlices[i];
                sl->src = src; sl->dst = d; sl->spr = spr; sl->dpr = dpr; sl->words = words;
                sl->y0 = (unsigned)((uint64_t)h * i / nthreads);
                sl->y1 = (unsigned)((uint64_t)h * (i + 1) / nthreads);
                sl->l10r = l10r; sl->sse = sse; sl->wide = wide;
                sl->started = sl->done = 0;
            }
            for (unsigned i = 0; i + 1 < nthreads; i++) thread_call_enter(gIopSliceCall[i]);
            NVIopSlice *last = &gIopSlices[nthreads - 1];
            nvIopCopyRows(last->src, last->spr, last->dst, last->dpr, last->words, last->y0, last->y1,
                          last->l10r, last->sse, last->wide);
            int waitMs = 0;
            while (gIopSliceDone < (int)nthreads - 1 && waitMs < 200) { IOSleep(1); waitMs++; }
            if (gIopSliceDone < (int)nthreads - 1) {   // a worker never ran or is late: take only bands nobody owns
                unsigned skipped = 0;
                for (unsigned i = 0; i + 1 < nthreads; i++) {
                    NVIopSlice *sl = &gIopSlices[i];
                    if (!sl->done && OSCompareAndSwap(0, 2, (volatile UInt32 *)&sl->started)) {
                        if (sl->y1 > sl->y0)
                            nvIopCopyRows(sl->src, sl->spr, sl->dst, sl->dpr, sl->words, sl->y0, sl->y1,
                                          sl->l10r, sl->sse, sl->wide);
                        sl->done = 1;
                    } else if (sl->started == 1 && !sl->done) {
                        skipped++;   // SC-13: a worker still owns this band; never copy it from the main thread
                    }
                }
                if (skipped)
                    ALOG("iop: %u band(s) still owned by a worker after 200 ms, left to it", skipped);
            }
        }
    }
    if (nthreads == 1) nvIopCopyRows(src, spr, d, dpr, words, 0, h, l10r, sse, wide);
    }
    if (phxCarveCached()) {
        // debug.phxfb_cache=1: the destination is a write-back mapping, so plain stores stay dirty in the CPU cache and
        // the display engine would scan the previous frame. Push every line out; CLWB keeps it valid, CLFLUSHOPT/CLFLUSH
        // are the fallbacks on CPUs that do not have it.
        const uint8_t *carveBytes = (const uint8_t *)(uintptr_t)d;
        const size_t carveLen = (size_t)dpr * 4u * h;
        if (cpuHasClwb()) {
            for (size_t off = 0; off < carveLen; off += 64) __asm__ __volatile__("clwb (%0)" :: "r"(carveBytes + off) : "memory");
        } else if (cpuHasClflushopt()) {
            for (size_t off = 0; off < carveLen; off += 64) __asm__ __volatile__("clflushopt (%0)" :: "r"(carveBytes + off) : "memory");
        } else {
            for (size_t off = 0; off < carveLen; off += 64) __asm__ __volatile__("clflush (%0)" :: "r"(carveBytes + off) : "memory");
        }
    }
    __asm__ __volatile__("sfence" ::: "memory");   // the frame is in DRAM before the transaction completes
    // The GPU producer returned early above (phxPublishGpuSurface accepted the frame), so every frame copied here is
    // ours to flip: keeping the old l10r/gpucopy guard left a CPU-copied frame on a buffer nobody showed (D4).
    phxSetScanPixelFormat(0x42475241u);   // this copy narrowed any 10-bit source to 8-bit BGRA
    phxCarveFlipIfPending();   // double-buffered carve-out: show the finished frame
    fIopVblSeq = phxVblankSeq();
    {
        uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
        const SInt64 us = (SInt64)(ns / 1000);
        gIopCopyUs = us; OSAddAtomic64(us, &gIopCopyUsSum);
        if (us > gIopCopyUsMax) gIopCopyUsMax = us;
    }
    OSAddAtomic64(1, fromRes ? &gCntIopSrcRes : &gCntIopSrcSurf);
    const SInt64 n = OSAddAtomic64(1, &gCntIopOk);
    const SInt64 nh = OSAddAtomic64(1, &gCntIopOkHead[head]);
    unsigned nz = 0, varied = 0; const unsigned first = src[0] & 0xffffffu;
    for (unsigned i = 0; i < 8; i++) for (unsigned j = 0; j < 8; j++) {
        unsigned sx = (w * (2 * j + 1)) / 16; if (sx >= spr) sx = spr - 1;
        const unsigned v = src[(unsigned long)((h * (2 * i + 1)) / 16) * spr + sx] & 0xffffffu;
        if (v) nz++;
        if (v != first) varied++;
    }
    if (!varied) OSAddAtomic64(1, &gCntIopBlank);
    if ((n <= 3 || n == 600 || nh == 0) && gIopK6Logs < 12) {
        OSIncrementAtomic(&gIopK6Logs);
        ALOG("iop: K6 transaction #%lld (head %u #%lld) on the panel: %ux%u pitch %u from %s — 64 samples: nonzero %u varied %u", (long long)n, head, (long long)nh, w, h, pitch,
             fromRes ? "our VRAM resource" : "the IOSurface's memory", nz, varied);
    }
    return kIOReturnSuccess;
}

static int nvacceliop_sysctl SYSCTL_HANDLER_ARGS
{
    int v = gNvIop;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || req->newptr == 0) return err;
    NVAccel::Active activeOwner;
    NVAccel *a = activeOwner.ptr;
    if (!a) return ENXIO;
    if (v) {
        OSDictionary *caps = OSDictionary::withCapacity(2);
        if (!caps) return ENOMEM;
        caps->setObject("DisplayPipeSupported", kOSBooleanTrue);
        caps->setObject("TransactionsSupported", kOSBooleanTrue);
        a->setProperty("IOAccelDisplayPipeCapabilities", caps);
        caps->release();
        gNvIop = 1;
        ALOG("iop: debug.nvaccel_iop=1 -- capabilities published, transaction hooks OPEN");
    } else {
        gNvIop = 0;
        a->removeProperty("IOAccelDisplayPipeCapabilities");
        ALOG("iop: debug.nvaccel_iop=0 -- capabilities removed, transaction hooks answer as the base class");
    }
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, nvaccel_iop, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            NULL, 0, nvacceliop_sysctl, "I",
            "K3: 1 = publish IOAccelDisplayPipeCapabilities and perform display-pipe transactions, 0 = behave as the base class (default)");

static int nvaccelfb_sysctl SYSCTL_HANDLER_ARGS
{
    int v = __atomic_load_n(&gNvAccelArmed, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || req->newptr == 0) return err;
    return NVAccel::triggerFromSysctl(v) ? 0 : EIO;
}
SYSCTL_PROC(_debug, OID_AUTO, nvaccelfb, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            NULL, 0, nvaccelfb_sysctl, "I",
            "register the NVIDIA framebuffer with the accelerator display machine (1 = found_framebuffer, 2 = validated retry)");
#define NVACCEL_CNT(nm, var, desc) SYSCTL_QUAD(_debug, OID_AUTO, nm, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&var, desc)
NVACCEL_CNT(nvaccel_vm_alloc,         gCntVmAlloc,        "NVVidMemory::allocPhysical successes");
NVACCEL_CNT(nvaccel_vm_alloc_bytes,   gCntVmAllocBytes,   "bytes of VRAM granted to NVVidMemory");
NVACCEL_CNT(nvaccel_vm_dealloc,       gCntVmDealloc,      "NVVidMemory::deallocPhysical calls with a handle");
NVACCEL_CNT(nvaccel_vm_dealloc_bytes, gCntVmDeallocBytes, "bytes of VRAM given back by NVVidMemory");
NVACCEL_CNT(nvaccel_vm_refused,       gCntVmRefused,      "allocPhysical refused by the framebuffer");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_vm_sticky, CTLFLAG_RW | CTLFLAG_LOCKED, &gVmSticky, 0, "1 = a surface keeps its VRAM across the family's dealloc/alloc (the memory the plugin draws into)");
NVACCEL_CNT(nvaccel_vm_parked,        gCntVmParked,       "VRAM kept when the family freed a surface's VRAM");
NVACCEL_CNT(nvaccel_vm_unparked,      gCntVmUnparked,     "allocations answered with the surface's kept VRAM");
NVACCEL_CNT(nvaccel_vm_park_released, gCntVmParkReleased, "kept VRAM released (resource freed or grown)");
NVACCEL_CNT(nvaccel_res_new,          gCntResNew,         "NVResource objects created");
NVACCEL_CNT(nvaccel_res_free,         gCntResFree,        "NVResource objects freed");
NVACCEL_CNT(nvaccel_map_commit,       gCntMapCommit,      "GPU page-table commits (MAP_MEMORY_DMA ok)");
NVACCEL_CNT(nvaccel_map_release,      gCntMapRelease,     "GPU page-table releases (UNMAP_ONLY)");
NVACCEL_CNT(nvaccel_map_free,         gCntMapFree,        "GPU VA ranges freed (nvAccelGpuVaFree)");
NVACCEL_CNT(nvaccel_iop_ok,           gCntIopOk,          "K3: display-pipe transactions copied to the panel");
NVACCEL_CNT(nvaccel_iop_ok_h0,        gCntIopOkHead[0],   "frames copied to head 0's panel");
NVACCEL_CNT(nvaccel_iop_ok_h1,        gCntIopOkHead[1],   "frames copied to head 1's panel");
NVACCEL_CNT(nvaccel_iop_ok_h2,        gCntIopOkHead[2],   "frames copied to head 2's panel");
NVACCEL_CNT(nvaccel_iop_ok_h3,        gCntIopOkHead[3],   "frames copied to head 3's panel");
NVACCEL_CNT(nvaccel_iop_ok_h4,        gCntIopOkHead[4],   "frames copied to head 4 (an Intel built-in panel, NMIntelFB)");
SYSCTL_UINT(_debug, OID_AUTO, nvaccel_heads_published, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gNvHeadsPublished, 0,
            "bit i = head i's framebuffer has published to the accelerator");
SYSCTL_UINT(_debug, OID_AUTO, nvaccel_heads_registered, CTLFLAG_RD | CTLFLAG_LOCKED, &gNvHeadsRegistered, 0,
            "bit i = head i's framebuffer was handed to the display machine (found_framebuffer)");
SYSCTL_UINT(_debug, OID_AUTO, nvaccel_heads_piped, CTLFLAG_RD | CTLFLAG_LOCKED, &gNvHeadsPiped, 0,
            "bit i = head i has a display pipe that drives ITS OWN framebuffer (pipe+0x98 read back)");
static_assert(kNvMaxFB == 5, "kNvMaxFB changed: add debug.nvaccel_iop_ok_h<i> for every new head");
NVACCEL_CNT(nvaccel_iop_fail,         gCntIopFail,        "K3: transactions refused (see the capped iop: log lines)");
NVACCEL_CNT(nvaccel_iop_empty,        gCntIopEmpty,       "K3: transactions with no plane (gamma/options only)");
NVACCEL_CNT(nvaccel_iop_src_res,      gCntIopSrcRes,      "K3: frames sourced from our VRAM resource");
NVACCEL_CNT(nvaccel_iop_src_surf,     gCntIopSrcSurf,     "K3: frames sourced from the IOSurface memory");
NVACCEL_CNT(nvaccel_iop_blank,        gCntIopBlank,       "K6: frames copied whose 64 samples were all ONE colour (a blank frame)");
static SInt64 gCntIopCopySkip;
NVACCEL_CNT(nvaccel_iop_copy_skip,    gCntIopCopySkip,    "frames kept on the panel because the surface's newest pixels were not yet in system memory");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_bench, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopBench, 0, "1 = time a read-only pass over the next copied frame's source (nvaccel_iop_read_us)");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_sse, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopSse, 0, "1 = copy frames with SSE4.1 streaming loads (fast from write-combined surfaces), 0 = 8-byte loads (default until proven)");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_threads, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopThreads, 0, "bands the frame is copied in (1 = one thread; up to 8, each on its own kernel thread)");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_wb, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopWb, 0, "1 = copy write-back and clflush the band (needs debug.phxfb_wb=1 before the scan-out is registered)");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_dirty, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopDirty, 0, "1 = copy only the rows that changed since the previous frame (row-diff against a kernel shadow)");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_dirty_rows, CTLFLAG_RD | CTLFLAG_LOCKED, (int *)&gIopDirtyRows, 0, "rows the last row-diff copy pushed to the scan-out");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_pooltest, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopPoolTest, 0, "1 = on the next frame, copy it into contiguous cacheable RAM and print the time; no DCN register is touched");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_pooltest_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gIopPoolTestUs, "microseconds that copy took");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_wb_copy_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gIopWbCopyUs, "microseconds the write-back copy itself took");
SYSCTL_QUAD(_debug, OID_AUTO, nvaccel_iop_wb_flush_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gIopWbFlushUs, "microseconds the writeback (CLWB/CLFLUSHOPT/CLFLUSH) took");
NVACCEL_CNT(nvaccel_iop_read_us,      gIopReadUs,         "the last bench: microseconds to read one frame's source");
NVACCEL_CNT(nvaccel_iop_copy_us,      gIopCopyUs,         "microseconds the last copied frame took");
NVACCEL_CNT(nvaccel_iop_copy_us_max,  gIopCopyUsMax,      "the slowest copied frame, microseconds");
NVACCEL_CNT(nvaccel_iop_copy_us_sum,  gIopCopyUsSum,      "microseconds spent copying frames (over nvaccel_iop_src_surf + nvaccel_iop_src_res frames)");
NVACCEL_CNT(nvaccel_iop_gap1,         gCntIopGap[0],      "copied frames about one panel refresh after the previous one");
NVACCEL_CNT(nvaccel_iop_gap2,         gCntIopGap[1],      "copied frames about two refreshes after the previous one (one refresh skipped)");
NVACCEL_CNT(nvaccel_iop_gap3,         gCntIopGap[2],      "copied frames about three refreshes after the previous one");
NVACCEL_CNT(nvaccel_iop_gap4,         gCntIopGap[3],      "copied frames four or more refreshes after the previous one (idle)");
NVACCEL_CNT(nvaccel_iop_phase_us_sum, gIopPhaseUsSum,     "microseconds from the last VBL tick to each copied frame, summed");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_vsync, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopVsync, 0, "1 = a copied frame completes on the next VBL tick (a flip's latch), 0 = at once");
NVACCEL_CNT(nvaccel_iop_vsync_waits,  gCntIopVsyncWaits,  "completion checks answered 'not yet' (the frame waits for its tick)");
NVACCEL_CNT(nvaccel_iop_vsync_late,   gCntIopVsyncLate,   "frames completed past two refreshes without a tick");
static int    gIopFlip = 0;
static SInt64 gCntIopFlip, gCntIopFlipHome, gCntIopFlipNo[8];
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_flip, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gIopFlip, 0, "1 = scan the composited IOSurface out of its own VRAM (no copy)");
NVACCEL_CNT(nvaccel_iop_flips,        gCntIopFlip,        "frames scanned out of the surface's own VRAM (zero copy)");
NVACCEL_CNT(nvaccel_iop_flip_home,    gCntIopFlipHome,    "flips back to the boot scanout before a copied frame");
NVACCEL_CNT(nvaccel_iop_flip_lock,    gCntIopFlipNo[3],   "copied because the accelerator lock was busy");
NVACCEL_CNT(nvaccel_iop_flip_novram,  gCntIopFlipNo[4],   "copied because the surface has no RM VRAM");
NVACCEL_CNT(nvaccel_iop_flip_stale,   gCntIopFlipNo[5],   "copied because system memory holds the newest copy");
NVACCEL_CNT(nvaccel_iop_flip_refused, gCntIopFlipNo[7],   "copied because the framebuffer refused the flip");
static SInt64 gCntIopUnwritten, gCntIopCopyUnwritten;
NVACCEL_CNT(nvaccel_iop_flip_unwritten, gCntIopUnwritten,     "copied because the family marked VRAM newest on a copy the plugin never wrote");
NVACCEL_CNT(nvaccel_iop_copy_unwritten, gCntIopCopyUnwritten, "copied frames that skipped the page-off because the plugin never wrote the VRAM copy");
// The two decisions the display pipe makes from the family's validity bits, kept as pure functions so they can be
// exercised outside the kernel (tools/test_iop_flip_gate.py). vramNewest is the family's bit (valid[6] & plane);
// sysmemCurrent is valid[0] & plane; pluginWrote is nvAccelPluginWrote(): the resource's recorded write cookie equals the
// allocation cookie of the VRAM it holds now.
// A zero-copy flip scans VRAM out directly, so it needs a VRAM copy that holds a frame: the family's bit alone is not
// enough, the plugin must have written it (its dirty escape sets both).
static inline bool nvAccelIopVramFlippable(bool vramNewest, bool pluginWrote) { return vramNewest && pluginWrote; }
// A copied frame is read from system memory. When the family says that copy is stale, the resource is paged off VRAM
// first; a VRAM copy the plugin never wrote holds nothing worth paging, and paging it would overwrite the pixels the
// plugin copied out. Such a surface is read as it is.
static inline bool nvAccelIopCopyNeedsPageoff(bool sysmemCurrent, bool pluginWrote) { return !sysmemCurrent && pluginWrote; }
static inline bool nvAccelPluginWrote(unsigned long long wroteCookie, unsigned long long allocCookie) { return wroteCookie != 0 && wroteCookie == allocCookie; }
static bool nvAccelResPluginWrote(NVResource *res) { NVVidMemory *vm = res ? nvres_vidmem(res) : nullptr; return vm && nvAccelPluginWrote(res->fPluginWroteCookie, vm->fAllocationCookie); }
static SInt64 gCntIopFlipHit, gCntIopFlipMiss;
NVACCEL_CNT(nvaccel_iop_flip_hit,     gCntIopFlipHit,     "swaps resolved from the cache (no accelerator lock)");
NVACCEL_CNT(nvaccel_iop_flip_miss,    gCntIopFlipMiss,    "swaps that resolved under the accelerator lock");
static int    gIopAsync = 1;

/*
 * Frame completion off WindowServer's thread. NVIDIA's display path never makes the compositor wait for the GPU: a flip
 * completes on the display engine's flip event, and a flip ordered behind a fence is retried in a worker
 * (nvidia-drm-modeset.c:636/692). Here WindowServer waited for every composite to finish on the GPU before swapping
 * (issue #196: ~1.3 ms of each 6.9 ms frame at 144 Hz, ~95-105 presents/s). Now the plugin marks the surfaces a
 * WindowServer command buffer renders as pending when it commits and ready when the GPU has finished them, and the swap
 * is gated here: on the async flip thread for a zero-copy flip, before reading for a copied frame. A mark answers
 * 0 while this is on; the plugin keeps WindowServer's own wait when it answers anything else.
 */
static int gSurfGpuOn = 1;
static SInt64 gCntSurfMarks, gCntSurfWaits, gCntSurfTimeouts;
static int gSurfWaitMaxUs;
static const uint64_t kSurfGpuWaitNs = 100000000ull;
static PhxSurfaceTracker gSurfTracker;
static volatile int gSurfTrackFault;
// A deadline is diagnostic, not proof of completion. Timed-out surfaces stay quarantined until an explicit ready mark;
// overflow or failure to allocate the tracker lock freezes present closed because we can no longer prove ownership.
static IOLock *gSurfPendLock;
static IOLock *nvSurfLock()
{
    if (!gSurfPendLock) { IOLock *l = IOLockAlloc(); if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gSurfPendLock)) IOLockFree(l); }
    return gSurfPendLock;
}
static bool nvSurfMark(unsigned int id, bool pending)
{
    IOLock *l = nvSurfLock();
    if (!id) return true;
    if (!l) {
        if (!__atomic_exchange_n(&gSurfTrackFault, 1, __ATOMIC_ACQ_REL))
            ALOG("iop: surface ownership tracker lock unavailable; present fails closed until reboot");
        return false;
    }
    uint64_t now = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &now);
    IOLockLock(l);
    if (pending && (__atomic_load_n(&gSurfTrackFault, __ATOMIC_ACQUIRE)
                    || gSurfTracker.readerCount(id) != 0)) {
        IOLockUnlock(l);
        OSAddAtomic64(1, &gCntSurfMarks);
        return false;
    }
    gSurfTracker.mark(id, pending, now);
    const bool overflow = gSurfTracker.overflow;
    if (!pending) IOLockWakeup(l, &gSurfTracker, false);
    IOLockUnlock(l);
    OSAddAtomic64(1, &gCntSurfMarks);
    if (overflow && !__atomic_exchange_n(&gSurfTrackFault, 1, __ATOMIC_ACQ_REL))
        ALOG("iop: more than 32 surfaces are pending; ownership tracker overflowed and present fails closed until reboot");
    return !overflow;
}
static bool nvSurfWaitReady(unsigned int id)
{
    if (!id) return false;
    if (__atomic_load_n(&gSurfTrackFault, __ATOMIC_ACQUIRE)) return false;
    IOLock *l = gSurfPendLock;
    if (!l) return true;
    uint64_t now = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &now);
    IOLockLock(l);
    const uint64_t priorTimeouts = gSurfTracker.timeouts;
    const bool ready = gSurfTracker.ready(id, now, kSurfGpuWaitNs);
    const uint64_t timeoutDelta = gSurfTracker.timeouts - priorTimeouts;
    IOLockUnlock(l);
    if (!ready) OSAddAtomic64(1, &gCntSurfWaits);
    if (timeoutDelta) OSAddAtomic64((SInt64)timeoutDelta, &gCntSurfTimeouts);
    return ready;
}
// Peek only. The DMA lease still validates ownership under this same lock.
extern "C" bool phxScanWriterPending(uint32_t id) {
    IOLock *l = gSurfPendLock;
    if (!l || !id || __atomic_load_n(&gSurfTrackFault, __ATOMIC_ACQUIRE)) return false;
    IOLockLock(l);
    const bool pending = !gSurfTracker.ready(id, 0, kSurfGpuWaitNs);
    IOLockUnlock(l);
    return pending;
}
bool NVSurfReadLease::acquire(unsigned int surfaceID)
{
    if (held || !surfaceID || __atomic_load_n(&gSurfTrackFault, __ATOMIC_ACQUIRE)) return false;
    IOLock *l = nvSurfLock();
    if (!l) {
        if (!__atomic_exchange_n(&gSurfTrackFault, 1, __ATOMIC_ACQ_REL))
            ALOG("iop: surface ownership tracker lock unavailable; CPU surface read refused until reboot");
        return false;
    }
    uint64_t now = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &now);
    IOLockLock(l);
    const uint64_t priorTimeouts = gSurfTracker.timeouts;
    const bool ready = gSurfTracker.ready(surfaceID, now, kSurfGpuWaitNs);
    const bool acquired = ready && gSurfTracker.acquireRead(surfaceID);
    const bool overflow = gSurfTracker.overflow;
    const uint64_t timeoutDelta = gSurfTracker.timeouts - priorTimeouts;
    IOLockUnlock(l);
    if (!ready) OSAddAtomic64(1, &gCntSurfWaits);
    if (timeoutDelta) OSAddAtomic64((SInt64)timeoutDelta, &gCntSurfTimeouts);
    if (overflow && !__atomic_exchange_n(&gSurfTrackFault, 1, __ATOMIC_ACQ_REL))
        ALOG("iop: surface reader exhausted ownership tracker; present fails closed until reboot");
    if (acquired) { id = surfaceID; held = true; }
    return acquired;
}
void NVSurfReadLease::release()
{
    if (!held) return;
    IOLock *l = gSurfPendLock;
    if (!l) { __atomic_store_n(&gSurfTrackFault, 1, __ATOMIC_RELEASE); held = false; return; }
    IOLockLock(l);
    gSurfTracker.releaseRead(id);
    IOLockWakeup(l, &gSurfTracker, false);
    IOLockUnlock(l);
    held = false;
}
extern "C" int phxAccelSurfaceReadAcquire(uint32_t id)
{
    NVSurfReadLease lease;
    if (!lease.acquire(id)) return -1;
    lease.held = false;  // transfer this reference to the PhxFB user-client flip handshake
    return 0;
}
extern "C" void phxAccelSurfaceReadRelease(uint32_t id)
{
    NVSurfReadLease lease;
    lease.id = id;
    lease.held = id != 0;
    lease.release();
}
// Recheck readiness while holding the same lock used by pending marks, through the hardware flip request. A new
// command buffer marks its surfaces before queue submission, so it cannot start writing this surface between our final
// check and the flip being accepted by the display engine.
static IOReturn nvSurfFlipIfReady(unsigned int id, IOService *fb, const OSSymbol *sym, void *request,
                                  uint32_t *scanoutLease)
{
    if (scanoutLease) *scanoutLease = 0;
    if (!id || !fb || !sym || !request || !scanoutLease) return kIOReturnBadArgument;
    IOLock *l = nvSurfLock();
    if (!l) {
        if (!__atomic_exchange_n(&gSurfTrackFault, 1, __ATOMIC_ACQ_REL))
            ALOG("iop: surface ownership tracker lock unavailable; flip refused until reboot");
        return kIOReturnBusy;
    }
    uint64_t now = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &now);
    IOLockLock(l);
    const uint64_t priorTimeouts = gSurfTracker.timeouts;
    const bool ready = !__atomic_load_n(&gSurfTrackFault, __ATOMIC_ACQUIRE)
                    && gSurfTracker.ready(id, now, kSurfGpuWaitNs);
    const bool acquired = ready && gSurfTracker.acquireRead(id);
    const uint64_t timeoutDelta = gSurfTracker.timeouts - priorTimeouts;
    const IOReturn result = acquired
        ? fb->callPlatformFunction(sym, false, request, nullptr, nullptr, nullptr)
        : kIOReturnBusy;
    if (acquired && result == kIOReturnSuccess) *scanoutLease = id;
    else if (acquired) gSurfTracker.releaseRead(id);
    const bool overflow = gSurfTracker.overflow;
    IOLockUnlock(l);
    if (!acquired) OSAddAtomic64(1, &gCntSurfWaits);
    if (timeoutDelta) OSAddAtomic64((SInt64)timeoutDelta, &gCntSurfTimeouts);
    if (overflow && !__atomic_exchange_n(&gSurfTrackFault, 1, __ATOMIC_ACQ_REL))
        ALOG("iop: scanout lease exhausted surface tracker; present fails closed until reboot");
    return result;
}
static bool nvSurfQuarantined(unsigned int id)
{
    if (__atomic_load_n(&gSurfTrackFault, __ATOMIC_ACQUIRE)) return true;
    IOLock *l = gSurfPendLock;
    if (!l || !id) return false;
    IOLockLock(l);
    bool quarantined = gSurfTracker.overflow;
    for (unsigned i = 0; i < 32 && !quarantined; ++i)
        quarantined = gSurfTracker.entries[i].id == id && gSurfTracker.entries[i].timedOut;
    IOLockUnlock(l);
    return quarantined;
}
// Only the async worker calls this helper. It is not the shared IOGraphics workloop, so it may poll for the bounded
// completion window without stalling unrelated user clients. Timeout still leaves the surface quarantined.
static bool nvSurfWaitReadyOffWorkloop(unsigned int id)
{
    uint64_t start = 0;
    if (nvSurfQuarantined(id)) return false;
    absolutetime_to_nanoseconds(mach_absolute_time(), &start);
    do {
        if (nvSurfWaitReady(id)) return true;
        if (nvSurfQuarantined(id)) return false;
        IOSleep(1);
        uint64_t now = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &now);
        if (now < start || now - start >= kSurfGpuWaitNs) break;
    } while (true);
    (void)nvSurfWaitReady(id);  // records the timeout and preserves the quarantine
    return false;
}
SYSCTL_INT(_debug, OID_AUTO, nvaccel_surface_gpu, CTLFLAG_RD | CTLFLAG_LOCKED, &gSurfGpuOn, 0, "1 = WindowServer surface reads and flips are gated on GPU completion (same value as nvaccel_surface_gpu_on)");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_surface_gpu_on, CTLFLAG_RW | CTLFLAG_LOCKED, &gSurfGpuOn, 0, "0 = WindowServer waits for its own composites again (the plugin re-asks every second)");
NVACCEL_CNT(nvaccel_surface_gpu_marks,    gCntSurfMarks,    "pending/ready marks from WindowServer");
NVACCEL_CNT(nvaccel_surface_gpu_waits,    gCntSurfWaits,    "nonblocking present checks that found an unfinished composite");
NVACCEL_CNT(nvaccel_surface_gpu_timeouts, gCntSurfTimeouts, "surfaces quarantined after no completion mark within 100 ms");
SYSCTL_INT(_debug, OID_AUTO, nvaccel_surface_gpu_wait_max_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gSurfWaitMaxUs, 0, "longest swap wait for a composite, us");
static SInt64 gCntIopAsync, gCntIopAsyncRefused, gCntIopAsyncDrop;
SYSCTL_INT(_debug, OID_AUTO, nvaccel_iop_async, CTLFLAG_RW | CTLFLAG_LOCKED, &gIopAsync, 0, "1 = the swap runs on a thread call and completes through signalTransactionInterrupt (Apple's shape); 0 = the earlier synchronous flip");
NVACCEL_CNT(nvaccel_iop_async_flips,   gCntIopAsync,        "swaps completed asynchronously");
NVACCEL_CNT(nvaccel_iop_async_refused, gCntIopAsyncRefused, "async swaps NVKMS refused (that frame stayed off the panel)");
NVACCEL_CNT(nvaccel_iop_async_drop,    gCntIopAsyncDrop,    "frames dropped because a flip was still in flight past a refresh period");
static SInt64 gCntIopLate;
NVACCEL_CNT(nvaccel_iop_late,          gCntIopLate,         "frames kept on the panel because the previous flip had not reached it yet (framebuffer answered busy)");
static int gCrcHead = 0;
SYSCTL_INT(_debug, OID_AUTO, nvaccel_crc_head, CTLFLAG_RW | CTLFLAG_LOCKED, &gCrcHead, 0, "b85k-crc: which head debug.nvaccel_crc reads");
static int nvaccel_crc_sysctl SYSCTL_HANDLER_ARGS;
SYSCTL_PROC(_debug, OID_AUTO, nvaccel_crc, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, nvaccel_crc_sysctl, "I",
            "b85k-crc: display CRC32 of what head nvaccel_crc_head is showing (0 = unavailable)");
static int gFirebatFanMode = 2; // Default to Quiet (2)

void NVAccel::pubRegisterWorker(void *p0, void *p1)
{
    (void)p1;
    Active owner;
    NVAccel *me = owner.ptr;
    if (!me || me != p0) return;
    if (__atomic_load_n(&gNvAccelArmed, __ATOMIC_ACQUIRE)) {
        ALOG("publish registration: armed meanwhile, leaving it to debug.nvaccelfb=3");
        return;
    }
    ALOG("publish registration: registering head 0 from the publish worker");
    me->registerFramebuffer(1);
}

void NVAccel::fanWorker(void *p0, void *p1)
{
    Active active;
    NVAccel *me = active.ptr;
    (void)p1;
    if (!me || me != p0 || !me->fRegLock) return;
    IOLockLock(me->fRegLock);
    if (__atomic_load_n(&me->fStopping, __ATOMIC_ACQUIRE) || !phxFirebatECEnabled(me->fPCI)) {
        IOLockUnlock(me->fRegLock);
        return;
    }

    vm_offset_t va = ml_io_map(0xFE0B0400, 0x100);
    if (va) {
        volatile uint8_t *ec = (volatile uint8_t *)va;
        ec[0x04] = 0x01; // keep OS handshake alive
        ec[0x18] = 0x00; // kill 100% full fan blast
        ec[0x17] = 0x00;

        uint8_t cput = ec[0x70];
        uint8_t target_fan = 1;

        if (gFirebatFanMode >= 10 && gFirebatFanMode <= 16) {
            target_fan = (uint8_t)(gFirebatFanMode - 10);
        } else if (gFirebatFanMode == 1) { // Turbo
            target_fan = (cput > 85) ? 6 : (cput > 75) ? 5 : (cput > 65) ? 4 : 3;
        } else if (gFirebatFanMode == 0) { // Balanced
            target_fan = (cput > 88) ? 6 : (cput > 80) ? 5 : (cput > 70) ? 3 : 2;
        } else { // Quiet (2) / Office (3)
            // Zero-RPM silent curve up to 65 C
            if (cput < 65) target_fan = 0;
            else if (cput < 75) target_fan = 1;
            else if (cput < 85) target_fan = 2;
            else if (cput < 92) target_fan = 3;
            else if (cput < 96) target_fan = 5;
            else target_fan = 6; // safety emergency
        }

        if (ec[0x74] != target_fan) ec[0x74] = target_fan;
        if (ec[0x76] != target_fan) ec[0x76] = target_fan;
    }

    if (me->fFanCall && !__atomic_load_n(&me->fStopping, __ATOMIC_ACQUIRE)) {
        uint64_t when = 0;
        clock_interval_to_deadline(1000, kMillisecondScale, &when);
        thread_call_enter_delayed(me->fFanCall, when);
    }
    IOLockUnlock(me->fRegLock);
}

static int firebat_fan_mode_sysctl SYSCTL_HANDLER_ARGS
{
    NVAccel::Active activeOwner;
    if (!activeOwner.ptr || !phxFirebatECEnabled(activeOwner.ptr->fPCI)) return ENODEV;
    vm_offset_t va = ml_io_map(0xFE0B0400, 0x100);
    if (!va) return EIO;
    volatile uint8_t *ec = (volatile uint8_t *)va;

    int val = gFirebatFanMode;
    IOLog("PhxAccel: Firebat diag: CPUT=%d C, Fan0=%d, Fan1=%d, FCMO=0x%02x, FCMI=0x%02x, FFFG=0x%02x, OSFG=0x%02x, FanMode=%d\n",
          ec[0x70], ec[0x74], ec[0x76], ec[0x31], ec[0x32], ec[0x18], ec[0x04], gFirebatFanMode);

    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        gFirebatFanMode = val;
        ec[0x04] = 0x01; // OSFG = 1
        ec[0x18] = 0x00; // FFFG = 0
        ec[0x17] = 0x00; // FFLG = 0

        if (val >= 10 && val <= 16) {
            uint8_t target_fan = (uint8_t)(val - 10);
            ec[0x74] = target_fan;
            ec[0x76] = target_fan;
            IOLog("PhxAccel: Firebat manual fan set: Fan0=%d, Fan1=%d\n", ec[0x74], ec[0x76]);
        } else {
            uint8_t target = 0x82;
            if (val == 0) target = 0x80;       // Balanced
            else if (val == 1) target = 0x81;  // Turbo
            else if (val == 2) target = 0x82;  // Quiet
            else if (val == 3) target = 0x83;  // Office
            else target = (uint8_t)val;

            ec[0x32] = target; // write FCMI
            if (val == 2 || val == 3) {
                ec[0x74] = 1;
                ec[0x76] = 1;
            }
            IOLog("PhxAccel: Firebat EC fan mode set FCMI=0x%02x (FCMO=0x%02x, Fan0=%d, Fan1=%d)\n",
                  target, ec[0x31], ec[0x74], ec[0x76]);
        }
    }
    return err;
}
SYSCTL_PROC(_debug, OID_AUTO, firebat_fan_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            NULL, 0, firebat_fan_mode_sysctl, "I",
            "Firebat U6C EC fan profile: 0=Balanced(0x80), 1=Turbo(0x81), 2=Quiet(0x82), 3=Office(0x83)");

// Installed only after publishOwner succeeds, removed before clearOwner.
extern struct sysctl_oid sysctl__debug_nvaccel_svdiag;
static struct sysctl_oid *const kAccelOids[] = {
#ifdef NMX_ACCEL
    &sysctl__debug_nmxaccel_headless,
#else
    &sysctl__debug_nvaccel_headless,
#endif
#if !defined(NMX_ACCEL) || defined(PHX_FB)
    &sysctl__debug_nvaccelfb,
    &sysctl__debug_nvaccel_vm_alloc,
    &sysctl__debug_nvaccel_vm_alloc_bytes,
    &sysctl__debug_nvaccel_vm_dealloc,
    &sysctl__debug_nvaccel_vm_dealloc_bytes,
    &sysctl__debug_nvaccel_vm_refused,
    &sysctl__debug_nvaccel_vm_sticky,
    &sysctl__debug_nvaccel_vm_parked,
    &sysctl__debug_nvaccel_vm_unparked,
    &sysctl__debug_nvaccel_vm_park_released,
    &sysctl__debug_nvaccel_res_new,
    &sysctl__debug_nvaccel_res_free,
    &sysctl__debug_nvaccel_map_commit,
    &sysctl__debug_nvaccel_map_release,
    &sysctl__debug_nvaccel_map_free,
    &sysctl__debug_nvaccel_iop,
    &sysctl__debug_nvaccel_iop_ok,
    &sysctl__debug_nvaccel_iop_fail,
    &sysctl__debug_nvaccel_iop_empty,
    &sysctl__debug_nvaccel_iop_src_res,
    &sysctl__debug_nvaccel_iop_src_surf,
    &sysctl__debug_nvaccel_iop_blank,
    &sysctl__debug_nvaccel_iop_copy_skip,
    &sysctl__debug_nvaccel_iop_bench,
    &sysctl__debug_nvaccel_iop_read_us,
    &sysctl__debug_nvaccel_iop_sse,
    &sysctl__debug_nvaccel_iop_threads,
    &sysctl__debug_nvaccel_iop_wb,
    &sysctl__debug_nvaccel_dirty,
    &sysctl__debug_nvaccel_dirty_rows,
    &sysctl__debug_nvaccel_iop_pooltest,
    &sysctl__debug_nvaccel_iop_pooltest_us,
    &sysctl__debug_nvaccel_iop_wb_copy_us,
    &sysctl__debug_nvaccel_iop_wb_flush_us,
    &sysctl__debug_nvaccel_iop_copy_us,
    &sysctl__debug_nvaccel_iop_copy_us_max,
    &sysctl__debug_nvaccel_iop_copy_us_sum,
    &sysctl__debug_nvaccel_iop_gap1,
    &sysctl__debug_nvaccel_iop_gap2,
    &sysctl__debug_nvaccel_iop_gap3,
    &sysctl__debug_nvaccel_iop_gap4,
    &sysctl__debug_nvaccel_iop_phase_us_sum,
    &sysctl__debug_nvaccel_iop_vsync,
    &sysctl__debug_nvaccel_iop_vsync_waits,
    &sysctl__debug_nvaccel_iop_vsync_late,
    &sysctl__debug_nvaccel_iop_flip,
    &sysctl__debug_nvaccel_iop_flips,
    &sysctl__debug_nvaccel_iop_flip_home,
    &sysctl__debug_nvaccel_iop_flip_lock,
    &sysctl__debug_nvaccel_iop_flip_novram,
    &sysctl__debug_nvaccel_iop_flip_stale,
    &sysctl__debug_nvaccel_iop_flip_unwritten,
    &sysctl__debug_nvaccel_iop_copy_unwritten,
    &sysctl__debug_nvaccel_iop_flip_refused,
    &sysctl__debug_nvaccel_crc_head,
    &sysctl__debug_nvaccel_crc,
    &sysctl__debug_nvaccel_iop_flip_hit,
    &sysctl__debug_nvaccel_iop_flip_miss,
    &sysctl__debug_nvaccel_iop_async,
    &sysctl__debug_nvaccel_iop_async_flips,
    &sysctl__debug_nvaccel_svdiag,
    &sysctl__debug_nvaccel_surface_gpu,
    &sysctl__debug_nvaccel_surface_gpu_on,
    &sysctl__debug_nvaccel_surface_gpu_marks,
    &sysctl__debug_nvaccel_surface_gpu_waits,
    &sysctl__debug_nvaccel_surface_gpu_timeouts,
    &sysctl__debug_nvaccel_surface_gpu_wait_max_us,
    &sysctl__debug_nvaccel_iop_async_refused,
    &sysctl__debug_nvaccel_iop_async_drop,
    &sysctl__debug_nvaccel_iop_late,
    &sysctl__debug_nvaccel_iop_ok_h0,
    &sysctl__debug_nvaccel_iop_ok_h1,
    &sysctl__debug_nvaccel_iop_ok_h2,
    &sysctl__debug_nvaccel_iop_ok_h3,
    &sysctl__debug_nvaccel_iop_ok_h4,
    &sysctl__debug_nvaccel_igpu,
    &sysctl__debug_nvaccel_heads_published,
    &sysctl__debug_nvaccel_heads_registered,
    &sysctl__debug_nvaccel_heads_piped,
#endif
};
static bool gSysctlInstalled = false;
static bool gFanOidInstalled = false;
static void nvaccelInstallSysctl(void)
{
    if (gSysctlInstalled) return;
    for (auto *oid : kAccelOids) sysctl_register_oid(oid);
#if !defined(NMX_ACCEL) || defined(PHX_FB)
    NVAccel::Active activeOwner;
    if (activeOwner.ptr && phxFirebatECEnabled(activeOwner.ptr->fPCI)) {
        sysctl_register_oid(&sysctl__debug_firebat_fan_mode);
        gFanOidInstalled = true;
    }
#endif
    gSysctlInstalled = true;
}
static void nvaccelRemoveSysctl(void)
{
    if (!gSysctlInstalled) return;
    if (gFanOidInstalled) {
        sysctl_unregister_oid(&sysctl__debug_firebat_fan_mode);
        gFanOidInstalled = false;
    }
    for (auto *oid : kAccelOids) sysctl_unregister_oid(oid);
    gSysctlInstalled = false;
}

static inline void nvAccelZero(void *p, unsigned long n)
{ volatile unsigned char *b = (volatile unsigned char *)p; while (n--) *b++ = 0; }

static struct NVRMRmHandles gRmHandles;
static bool                 gRmHandlesValid;

static unsigned nvRmHandlesLogged;

static bool nvAccelRmHandles(struct NVRMRmHandles *out)
{
    if (gRmHandlesValid) { *out = gRmHandles; return true; }
    NVAccel::Active activeOwner;
    NVAccel *a = activeOwner.ptr;
    if (!a) {
        if (nvRmHandlesLogged < 8) { nvRmHandlesLogged++;
            ALOG("nvAccelRmHandles: no NVAccel instance yet -- too early"); }
        return false;
    }
    if (!a->fFB) {
        if (nvRmHandlesLogged < 8) { nvRmHandlesLogged++;
            ALOG("nvAccelRmHandles: no framebuffer has published yet -- will retry"); }
        return false;
    }
    const OSSymbol *sym = OSSymbol::withCStringNoCopy(NVRM_GPUVA_FN_HANDLES);
    if (!sym) {
        if (nvRmHandlesLogged < 8) { nvRmHandlesLogged++;
            ALOG("nvAccelRmHandles: OSSymbol allocation failed"); }
        return false;
    }
    struct NVRMRmHandles h;
    nvAccelZero(&h, sizeof h);
    h.version = NVRM_GPUVA_ABI_VERSION;
    IOReturn r = a->fFB->callPlatformFunction(sym, false, &h, nullptr, nullptr, nullptr);
    sym->release();
    if (r != kIOReturnSuccess || !h.kapiDevice) {
        if (nvRmHandlesLogged < 8) { nvRmHandlesLogged++;
            ALOG("nvAccelRmHandles: framebuffer gave no kapi device (ret 0x%x, kapiDevice %p)",
                 (unsigned)r, h.kapiDevice); }
        return false;
    }
    gRmHandles = h; gRmHandlesValid = true;
    ALOG("RM handles: kapiDevice %p (hClient/hDevice resolved inside NVRM by name) "
         "*** the accelerator can now build GPU page tables ***", h.kapiDevice);
    *out = h;
    return true;
}

static IOService *nvAccelNVRM(const NVAccel::Active &activeOwner)
{
    NVAccel *a = activeOwner.ptr;
    if (!a) return nullptr;
#ifdef PHX_FB
    return a->fFB;   // no NVIDIA RM: PhxFB hands out the surfaces' GPU addresses (accel/phxfb.cpp)
#endif
    if (!a->fNVRM) {
        OSDictionary *m = IOService::serviceMatching("NVRM");
        if (m) { a->fNVRM = IOService::waitForMatchingService(m, 100ULL * 1000 * 1000); m->release(); }
    }
    return a->fNVRM;
}

static IOReturn nvAccelGpuVaCall(const char *fn, struct NVRMGpuVaRequest *g)
{
    NVAccel::Active rmOwner;
    IOService *nvrm = nvAccelNVRM(rmOwner);
    if (!nvrm) return kIOReturnNotAttached;
    const OSSymbol *sym = OSSymbol::withCStringNoCopy(fn);
    if (!sym) return kIOReturnNoMemory;
    IOReturn r = nvrm->callPlatformFunction(sym, false, g, nullptr, nullptr, nullptr);
    sym->release();
    return r;
}

#define NVRM_SS_KERNEL_ABI 1
#include "../nvrm_surfshare_abi.h"
extern "C" {
void *_ZN13IOSurfaceRoot13lookupSurfaceEjP4task(void *root, unsigned int id, task_t task);
void *_ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej(void *accel, void *surface, unsigned int plane);
void  _ZN16IOAccelVidMemory4wireEv(void *vidmem);
void  _ZN20IOSurfaceDeviceCache10setCurrentEv(void *cache);
void *_ZNK9IOSurface19getMemoryDescriptorEv(void *surface);
unsigned int _ZNK9IOSurface12getSurfaceIDEv(void *surface);
void  _ZN22IOGraphicsAccelerator29lock_busyEv(void *accel);
void  _ZN22IOGraphicsAccelerator211unlock_busyEv(void *accel);
}
static bool nvFamLock(NVAccel *a, bool tryOnly)
{
    unsigned char *b = (unsigned char *)a;
    IOLock *lk = *(IOLock *volatile *)(b + 0x88);
    if (!lk) return false;
    if (tryOnly) { if (!IOLockTryLock(lk)) return false; }
    else {
        OSIncrementAtomic((volatile SInt32 *)(b + 0x90));
        IOLockLock(lk);
        OSDecrementAtomic((volatile SInt32 *)(b + 0x90));
    }
    _ZN22IOGraphicsAccelerator29lock_busyEv(a);
    a->acceleratorDidLock("", 0);
    return true;
}
static void nvFamUnlock(NVAccel *a)
{
    a->acceleratorWillUnlock("", 0);
    _ZN22IOGraphicsAccelerator211unlock_busyEv(a);
    IOLockUnlock(*(IOLock *volatile *)((unsigned char *)a + 0x88));
}
static unsigned gNVSVLockMiss;
enum { kNVSVPend = 512 };
static unsigned gNVSVPendId[kNVSVPend];
static NVResource *gNVSVPendResource[kNVSVPend];
static IOSimpleLock *gNVSVPendLock;
static bool nvSVPend(unsigned id, int op, NVResource *resource = nullptr)
{
    if (!id) return op == 1 ? false : false;
    if (!gNVSVPendLock) return op == 1 ? false : false;
    bool r = false; int freeSlot = -1;
    IOSimpleLockLock(gNVSVPendLock);
    for (int i = 0; i < kNVSVPend; i++) {
        if (gNVSVPendId[i] == id) {
            r = true;
            if (op == 0) { gNVSVPendId[i] = 0; gNVSVPendResource[i] = nullptr; }
            else if (op == 1) gNVSVPendResource[i] = resource;
            break;
        }
        if (!gNVSVPendId[i] && freeSlot < 0) freeSlot = i;
    }
    if (op == 1 && !r) { if (freeSlot >= 0) { gNVSVPendId[freeSlot] = id; gNVSVPendResource[freeSlot] = resource; r = true; } }
    else if (op == 1) r = true;
    IOSimpleLockUnlock(gNVSVPendLock);
    return r;
}
// A pending mark belongs to the resource that last dirtied the surface. Never
// dereference a device cache during destruction, or clear a newer owner's mark.
static void nvSVForgetResource(NVResource *resource)
{
    if (!resource || !gNVSVPendLock) return;
    IOSimpleLockLock(gNVSVPendLock);
    for (unsigned i = 0; i < kNVSVPend; i++) if (gNVSVPendResource[i] == resource) {
        gNVSVPendId[i] = 0;
        gNVSVPendResource[i] = nullptr;
    }
    IOSimpleLockUnlock(gNVSVPendLock);
}
static void    *gNVSVRoot;
static unsigned gNVSVOk, gNVSVRefused;
static inline void nvSVZero(void *p, unsigned long n) { volatile unsigned char *b = (volatile unsigned char *)p; while (n--) *b++ = 0; }

static unsigned gNVSVDirty, gNVSVDirtyRefused, gNVSVPageoff, gNVSVPageoffFail;
// sysctl debug.nvaccel_svdiag=N logs the next N surface dirty marks and page-offs (surface, result, path); 0 = off
static int gSVDiag;
SYSCTL_INT(_debug, OID_AUTO, nvaccel_svdiag, CTLFLAG_RW | CTLFLAG_LOCKED, &gSVDiag, 0, "log the next N surface dirty marks and page-offs");
static bool nvSVDiag() { return gSVDiag > 0 && OSDecrementAtomic(&gSVDiag) > 0; }
static unsigned nvAccelSurfDirty(void *cache, NVResource *res, unsigned plane)
{
    volatile unsigned char *r = (volatile unsigned char *)res;
    unsigned char type = r[0x14];
    unsigned int fl = *(volatile unsigned int *)(r + 0xc);
    volatile unsigned short *valid = *(unsigned short *volatile *)(r + 0x30);
    if (type != 0xc0 || (fl & 0x8000) || !valid || plane > 15) return NVRM_SS_NO_CACHE;
    if (!gNVSVPendLock) gNVSVPendLock = IOSimpleLockAlloc();
    if (!nvSVPend(_ZNK9IOSurface12getSurfaceIDEv(*(void *volatile *)((unsigned char *)cache + 0x10)), 1, res)) return NVRM_SS_NO_CACHE;
    _ZN20IOSurfaceDeviceCache10setCurrentEv(cache);
    valid[6] |= (unsigned short)(1u << plane);
    valid[0] &= (unsigned short)~(1u << plane);
    { NVVidMemory *vm = nvres_vidmem(res); res->fPluginWroteCookie = vm ? vm->fAllocationCookie : 0; }
    return 0;
}
// The caller holds the accelerator family lock. The plugin can still write a
// retained allocation after the family unwires it; make that same backing active
// before marking the GPU copy current. Never allocate fresh memory for this case.
static bool nvAccelRestoreParkedForDirty(NVResource *res, NVVidMemory *vm, unsigned plane)
{
    if (!res || !vm || vm->fRmHandle || !vm->fParkHandle) return true;
    const volatile unsigned char *r = (const volatile unsigned char *)res;
    const unsigned flags = *(const volatile unsigned *)(r + 0xc);
    const volatile unsigned short *valid = *(unsigned short *volatile const *)(r + 0x30);
    const unsigned long long want = *(const volatile unsigned long long *)((const unsigned char *)vm + 0x40);
    if (vm->fScanout || r[0x14] != 0xc0 || (flags & 0x8000) || !valid || plane > 15 ||
        !want || vm->fParkBytes < want || !vm->fParkPhys || !vm->fParkKva)
        return true;  // Preserve the original refusal and CPU-copy fallback.
    void *const handle = vm->fParkHandle;
    void *const mapping = vm->fParkKva;
    const unsigned long long bytes = vm->fParkBytes, phys = vm->fParkPhys, cookie = vm->fParkCookie;
    // IOAccelVidMemory::wire calls allocPhysical and updates family accounting;
    // it does not page CPU pixels in. The size check above selects allocPhysical's
    // retained-allocation branch, which moves the existing backing without copying.
    _ZN16IOAccelVidMemory4wireEv(vm);
    return vm->fRmHandle == handle && vm->fKva == mapping && vm->fPhys == phys &&
        vm->fBytes == bytes && vm->fAllocationCookie == cookie && !vm->fParkHandle;
}
// The marks arrive through NVK's surface escape (NVRM_ESC_SURF_DIRTY with plane NVRM_SS_PLANE_GPU_MARK | pending): the
// WindowServer sandbox denies sysctl writes. Only WindowServer's own marks are taken, so no other process can hold a swap.
static unsigned nvSurfGpuEscape(const struct NVRMSurfShareEsc *p)
{
    if (!gSurfGpuOn) return NVRM_SS_OFF;
    char nm[32] = { 0 };
    proc_selfname(nm, sizeof nm);
    if (strcmp(nm, "WindowServer")) return NVRM_SS_OFF;
    if (p->surfaceID && !nvSurfMark(p->surfaceID, (p->plane & 1u) != 0)) return NVRM_SS_BUSY;
    return 0;
}
static IOReturn nvAccelSurfVram(struct NVRMSurfShareEsc *p, task_t task, unsigned cmd)
{
    if (p->version == NVRM_SURFSHARE_VERSION && cmd == NVRM_ESC_SURF_DIRTY && (p->plane & NVRM_SS_PLANE_GPU_MARK)) {
        p->hSrcClient = p->hSrcMemory = 0;
        p->status = nvSurfGpuEscape(p);
        return kIOReturnSuccess;
    }
    p->hSrcClient = p->hSrcMemory = 0;
    if (p->version != NVRM_SURFSHARE_VERSION) { p->status = NVRM_SS_BAD_VERSION; return kIOReturnSuccess; }
    // The plugin re-marks a surface after its last GPU write on the thread that releases the pending marks. A page-off
    // waiting for one of those marks holds the accelerator lock, so that re-mark must not wait for the lock: it is
    // dropped instead, and the mark taken at commit stands.
    const bool tryOnly = cmd == NVRM_ESC_SURF_DIRTY && (p->plane & NVRM_SS_PLANE_TRYLOCK);
    p->plane &= ~(NVRM_SS_PLANE_TRYLOCK | NVRM_SS_PLANE_GPU_MARK);
    // plane is a full uint32 from the caller and reaches IOGraphicsAccelerator2::deviceCacheForIOSurface
    // below. The plane > 15 refusals further down run after that call, and only on the dirty path.
    if (p->plane > 15) { p->status = NVRM_SS_NO_CACHE; return kIOReturnSuccess; }
    NVAccel::Active activeOwner;
    NVAccel *a = activeOwner.ptr;
    struct NVRMRmHandles h; nvSVZero(&h, sizeof h);
    if (!task || !a || !nvAccelRmHandles(&h)) { p->status = NVRM_SS_OFF; return kIOReturnSuccess; }
    if (!gNVSVRoot) {
        OSDictionary *m = IOService::serviceMatching("IOSurfaceRoot");
        if (m) { gNVSVRoot = IOService::waitForMatchingService(m, 5ULL * 1000 * 1000 * 1000); m->release(); }
        if (!gNVSVRoot) { p->status = NVRM_SS_OFF; return kIOReturnSuccess; }
    }
    void *surf = _ZN13IOSurfaceRoot13lookupSurfaceEjP4task(gNVSVRoot, p->surfaceID, task);
    if (!surf) { p->status = NVRM_SS_NO_SURFACE; gNVSVRefused++; return kIOReturnSuccess; }
    if (!nvFamLock(a, tryOnly)) { ((OSObject *)surf)->release(); p->status = tryOnly ? NVRM_SS_BUSY : NVRM_SS_OFF; return kIOReturnSuccess; }
    void *cache = _ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej((void *)a, surf, p->plane);
    OSObject *ctx = cache ? *(OSObject *volatile *)((unsigned char *)cache + 0x20) : nullptr;
    NVResource *res = OSDynamicCast(NVResource, ctx);
    NVVidMemory *vm = res ? nvres_vidmem(res) : nullptr;
    if (cmd == NVRM_ESC_SURF_DIRTY) {
        const bool sameBacking = nvAccelRestoreParkedForDirty(res, vm, p->plane);
        p->status = (sameBacking && cache && res && vm && vm->fRmHandle)
            ? nvAccelSurfDirty(cache, res, p->plane) : NVRM_SS_NO_CACHE;
        if (p->status == 0) gNVSVDirty++; else gNVSVDirtyRefused++;
        if (nvSVDiag()) ALOG("SVDIAG dirty surface %u plane %u -> %#x (cache %d res %d vm %d)", p->surfaceID, p->plane, p->status,
                             cache ? 1 : 0, res ? 1 : 0, (vm && vm->fRmHandle) ? 1 : 0);
        if (gNVSVDirty + gNVSVDirtyRefused <= 6 || ((gNVSVDirty + gNVSVDirtyRefused) & 4095) == 0)
            ALOG("surfvram dirty: surface %u plane %u type 0x%x -> %#x (dirty %u, refused %u)", p->surfaceID, p->plane,
                 res ? (unsigned)((volatile unsigned char *)res)[0x14] : 0u, p->status, gNVSVDirty, gNVSVDirtyRefused);
        if (cache) ((OSObject *)cache)->release();
        nvFamUnlock(a);
        ((OSObject *)surf)->release();
        return kIOReturnSuccess;
    }
    if (vm && !vm->fRmHandle && !vm->fScanout) _ZN16IOAccelVidMemory4wireEv(vm);
    if (!cache || !res) p->status = NVRM_SS_NO_CACHE;
    else if (!vm || !vm->fRmHandle || !vm->fBytes) p->status = NVRM_SS_NO_VRAM;
    else if (p->size > vm->fBytes) p->status = NVRM_SS_TOO_SMALL;
    else {
        struct NVRMSurfShareRm g; nvSVZero(&g, sizeof g);
        g.version = NVRM_SS_RM_VERSION; g.op = NVRM_SS_RM_SHARE_KAPI;
        g.kapiDevice = h.kapiDevice; g.kapiMemory = vm->fRmHandle; g.target = p->hClient; g.status = NVRM_SS_OFF;
        NVAccel::Active rmOwner;
        IOService *nvrm = nvAccelNVRM(rmOwner);
        const OSSymbol *sym = OSSymbol::withCStringNoCopy(NVRM_SS_FN_RM);
        if (nvrm && sym && nvrm->callPlatformFunction(sym, false, &g, nullptr, nullptr, nullptr) == kIOReturnSuccess) {}
        if (sym) sym->release();
        p->status = g.status; p->hSrcClient = g.hClient; p->hSrcMemory = g.hObject; p->size = vm->fBytes;
    }
    if (p->status == 0) gNVSVOk++; else gNVSVRefused++;
    if (gNVSVOk + gNVSVRefused <= 8 || ((gNVSVOk + gNVSVRefused) & 1023) == 0)
        ALOG("surfvram: surface %u plane %u -> cache %p res %p vidmem %p (%llu B) -> client %#x mem %#x status %#x (ok %u, refused %u)",
             p->surfaceID, p->plane, cache, res, vm, vm ? vm->fBytes : 0ull, p->hSrcClient, p->hSrcMemory, p->status, gNVSVOk, gNVSVRefused);
    if (cache) ((OSObject *)cache)->release();
    nvFamUnlock(a);
    ((OSObject *)surf)->release();
    return kIOReturnSuccess;
}

#include <mach/mach_time.h>
static IOLock *volatile gNVSVStageLock;
static IOBufferMemoryDescriptor *gNVSVStageBuf;
static unsigned gNVSVStaged, gNVSVStageNoBuf, gNVSVStageBackoff;
static IOLock *nvSVStageLock(void)
{
    if (!gNVSVStageLock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gNVSVStageLock)) IOLockFree(l);
    }
    return gNVSVStageLock;
}
static IOBufferMemoryDescriptor *nvSVStage(unsigned long long len)
{
    if (gNVSVStageBuf && gNVSVStageBuf->getLength() >= len) return gNVSVStageBuf;
    if (len > (64ull << 20) || gNVSVStageBackoff) { if (gNVSVStageBackoff) gNVSVStageBackoff--; return nullptr; }
    const unsigned long long want = (len + 0xFFFFFull) & ~0xFFFFFull;
    IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryPhysicallyContiguous,
                                                                      (vm_size_t)want, PAGE_SIZE);
    if (b && b->prepare() != kIOReturnSuccess) { b->release(); b = nullptr; }
    if (!b) {
        gNVSVStageNoBuf++; gNVSVStageBackoff = 1024;
        ALOG("surfvram pageoff: no %llu B physically contiguous staging buffer (miss %u) -- per-page copies for the next 1024", want, gNVSVStageNoBuf);
        return nullptr;
    }
    if (gNVSVStageBuf) { gNVSVStageBuf->complete(); gNVSVStageBuf->release(); }
    gNVSVStageBuf = b;
    ALOG("surfvram pageoff: staging buffer %llu B, physically contiguous", want);
    return b;
}

void NVResource::pageoff(IOAccelEvent *ev, bool a1, bool *out, unsigned long long a3)
{
    volatile unsigned char *r = (volatile unsigned char *)this;
    void *cache = *(void *volatile *)(r + 0xe0);
    NVVidMemory *vm = nvres_vidmem(this);
    struct NVRMRmHandles h; nvSVZero(&h, sizeof h);
    void *surf = (r[0x14] == 0xc0 && cache) ? *(void *volatile *)((unsigned char *)cache + 0x10) : nullptr;
    if (nvSVDiag()) {
        volatile unsigned short *vd = *(unsigned short *volatile *)(r + 0x30);
        ALOG("SVDIAG pageoff surface %u type 0x%x vm %d rm %d scanout %d valid0 %#x valid6 %#x", surf ? _ZNK9IOSurface12getSurfaceIDEv(surf) : 0u,
             (unsigned)r[0x14], vm ? 1 : 0, (vm && vm->fRmHandle) ? 1 : 0, vm ? (int)vm->fScanout : -1, vd ? vd[0] : 0xffff, vd ? vd[6] : 0xffff);
    }
    if (!surf || !vm || !vm->fRmHandle || vm->fScanout || !vm->fBytes || !nvAccelRmHandles(&h)) {
        IOAccelResource2::pageoff(ev, a1, out, a3);
        return;
    }
    // Keep a read lease for the complete pageoff operation. A new GPU submission publishes its pending mark first and
    // waits for readers to release, so the DMA copy below cannot race a later composite into this surface.
    NVSurfReadLease surfaceLease;
    if (!surfaceLease.acquire(_ZNK9IOSurface12getSurfaceIDEv(surf))) {
        if (out) *out = false;
        return;
    }
    IOMemoryDescriptor *md = (IOMemoryDescriptor *)_ZNK9IOSurface19getMemoryDescriptorEv(surf);
    if (!md || md->prepare(kIODirectionNone) != kIOReturnSuccess) {
        gNVSVPageoffFail++;
        ALOG("surfvram pageoff: res %p surface pages could not be wired (md %p) -- family pageoff instead", this, md);
        IOAccelResource2::pageoff(ev, a1, out, a3);
        return;
    }
    bool mayUnwire = true;
    unsigned long long len = md->getLength();
    if (len > vm->fBytes) len = vm->fBytes;
    unsigned long long pages = (len + 4095) >> 12;
    bool ok = false; unsigned st = NVRM_SS_OFF; unsigned long long usec = 0, cpuUs = 0;
    bool staged = false;
    if (IOLock *lk = nvSVStageLock()) {
        IOLockLock(lk);
        IOBufferMemoryDescriptor *sb = nvSVStage(len);
        IOByteCount sl = 0;
        addr64_t sp = sb ? sb->getPhysicalSegment(0, &sl, kIOMemoryMapperNone) : 0;
        unsigned long long *spa = (sp && sl >= len && pages) ? (unsigned long long *)IOMalloc(pages * sizeof *spa) : nullptr;
        if (spa) {
            for (unsigned long long k = 0; k < pages; k++) spa[k] = sp + k * 4096;
            struct NVRMSurfPageoff q; nvSVZero(&q, sizeof q);
            q.version = NVRM_SS_RM_VERSION; q.status = NVRM_SS_OFF; q.kapiDevice = h.kapiDevice; q.kapiMemory = vm->fRmHandle;
            q.pages = spa; q.pageCount = pages; q.length = len;
            NVAccel::Active rmOwner;
            IOService *nvrm = nvAccelNVRM(rmOwner);
            const OSSymbol *sym = OSSymbol::withCStringNoCopy(NVRM_SS_FN_PAGEOFF);
            if (nvrm && sym) nvrm->callPlatformFunction(sym, false, &q, nullptr, nullptr, nullptr);
            if (sym) sym->release();
            st = q.status; usec = q.usec;
            if (st == 0) {
                const uint64_t t0 = mach_absolute_time();
                const IOByteCount w = md->writeBytes(0, sb->getBytesNoCopy(), (IOByteCount)len);
                cpuUs = (mach_absolute_time() - t0) / 1000;
                ok = (w == (IOByteCount)len);
                if (!ok) st = NVRM_SS_TOO_SMALL;
                else gNVSVStaged++;
            } else if (st == 0x65u) {
                ALOG("surfvram pageoff: CE copy TIMED OUT into the staging buffer -- abandoning it (%llu B)", (unsigned long long)sb->getLength());
                gNVSVStageBuf = nullptr;
            }
            staged = true;
            IOFree(spa, pages * sizeof *spa);
        }
        IOLockUnlock(lk);
    }
    unsigned long long *pa = (!staged && pages) ? (unsigned long long *)IOMalloc(pages * sizeof *pa) : nullptr;
    if (pa) {
        unsigned long long i = 0;
        for (IOByteCount off = 0; i < pages; ) {
            IOByteCount seglen = 0;
            addr64_t phys = md->getPhysicalSegment(off, &seglen, kIOMemoryMapperNone);
            if (!phys || !seglen) break;
            for (IOByteCount k = 0; k < seglen && i < pages; k += 4096, off += 4096) pa[i++] = phys + k;
        }
        if (i == pages) {
            struct NVRMSurfPageoff q; nvSVZero(&q, sizeof q);
            q.version = NVRM_SS_RM_VERSION; q.status = NVRM_SS_OFF; q.kapiDevice = h.kapiDevice; q.kapiMemory = vm->fRmHandle;
            q.pages = pa; q.pageCount = pages; q.length = len;
            NVAccel::Active rmOwner;
            IOService *nvrm = nvAccelNVRM(rmOwner);
            const OSSymbol *sym = OSSymbol::withCStringNoCopy(NVRM_SS_FN_PAGEOFF);
            if (nvrm && sym) nvrm->callPlatformFunction(sym, false, &q, nullptr, nullptr, nullptr);
            if (sym) sym->release();
            st = q.status; usec = q.usec; ok = st == 0;
            if (st == 0x65u) mayUnwire = false;
        }
        IOFree(pa, pages * sizeof *pa);
    }
    if (mayUnwire) md->complete(kIODirectionNone);
    else ALOG("surfvram pageoff: res %p CE copy TIMED OUT -- surface pages stay wired (%llu B)", this, len);
    if (ok) {
        nvSVPend(_ZNK9IOSurface12getSurfaceIDEv(surf), 0);
        volatile unsigned short *valid = *(unsigned short *volatile *)(r + 0x30);
        if (valid) valid[0] |= 1;
        gNVSVPageoff++;
    } else gNVSVPageoffFail++;
    if (out) *out = ok;
    if (gNVSVPageoff + gNVSVPageoffFail <= 8 || ((gNVSVPageoff + gNVSVPageoffFail) & 1023) == 0)
        ALOG("surfvram pageoff: res %p %llu B on the copy engine -> %#x in %llu us%s + cpu %llu us (ok %u, failed %u, staged %u)",
             this, len, st, usec, staged ? " (staged)" : " (per page)", cpuUs, gNVSVPageoff, gNVSVPageoffFail, gNVSVStaged);
}

static IOSurface *gIopFlipFront[kNvMaxFB], *gIopFlipPrev[kNvMaxFB];
static uint32_t gIopFlipLeaseFront[kNvMaxFB];
static bool gIopFlipped[kNvMaxFB];
static unsigned gIopFlipLogs;
static bool nvAccelIopFlipNo(int why) { OSAddAtomic64(1, &gCntIopFlipNo[why & 7]); return false; }
struct NVIopFlipCache { IOSurface *s; NVResource *res; NVVidMemory *vm; void *kmem; unsigned long long bytes; unsigned long long use; };
static NVIopFlipCache gIopFlipCache[8];
static IOSimpleLock *gIopFlipCacheLock;
static unsigned long long gIopFlipCacheTick;
static bool nvAccelIopCacheGet(IOSurface *s, NVResource **res, NVVidMemory **vm, void **kmem, unsigned long long *bytes)
{
    if (!gIopFlipCacheLock) return false;
    bool hit = false;
    IOSimpleLockLock(gIopFlipCacheLock);
    for (unsigned i = 0; i < 8; i++) if (gIopFlipCache[i].s == s) {
        NVVidMemory *v = gIopFlipCache[i].vm;
        if (v && v->fRmHandle == gIopFlipCache[i].kmem && v->fBytes == gIopFlipCache[i].bytes) {
            *res = gIopFlipCache[i].res; *vm = v; *kmem = gIopFlipCache[i].kmem; *bytes = gIopFlipCache[i].bytes;
            gIopFlipCache[i].use = ++gIopFlipCacheTick; hit = true;
        }
        break;
    }
    IOSimpleLockUnlock(gIopFlipCacheLock);
    return hit;
}
static void nvAccelIopCachePut(IOSurface *s, NVResource *res, NVVidMemory *vm, void *kmem, unsigned long long bytes)
{
    if (!gIopFlipCacheLock) { IOSimpleLock *l = IOSimpleLockAlloc(); if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gIopFlipCacheLock)) IOSimpleLockFree(l); }
    if (!gIopFlipCacheLock) return;
    IOSurface *drop = nullptr;
    ((OSObject *)s)->retain();
    IOSimpleLockLock(gIopFlipCacheLock);
    unsigned k = 0;
    for (unsigned i = 0; i < 8; i++) {
        if (gIopFlipCache[i].s == s) { k = i; break; }
        if (!gIopFlipCache[i].s) { k = i; break; }
        if (gIopFlipCache[i].use < gIopFlipCache[k].use) k = i;
    }
    drop = gIopFlipCache[k].s;
    gIopFlipCache[k].s = s; gIopFlipCache[k].res = res; gIopFlipCache[k].vm = vm; gIopFlipCache[k].kmem = kmem;
    gIopFlipCache[k].bytes = bytes; gIopFlipCache[k].use = ++gIopFlipCacheTick;
    IOSimpleLockUnlock(gIopFlipCacheLock);
    if (drop) ((OSObject *)drop)->release();
}
extern "C" {
void _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(void *pipe, void *arg);
struct thread_call *thread_call_allocate(void (*func)(void *, void *), void *param0);
int thread_call_enter(struct thread_call *call);
}
// next/nextF: one frame WindowServer presented while the previous flip was still in flight past the bound, taken by
// the worker as soon as that flip lands (guarded by gIopAsLock, like busy's clearing).
struct NVIopAsync { void *pipe; IOService *fb; IOSurface *s; struct NVRMFlipRequest f; volatile SInt32 busy; struct thread_call *call;
                    IOSurface *next; struct NVRMFlipRequest nextF; };
static NVIopAsync gIopAs[kNvMaxFB];
static SInt32 gIopAsyncRefuseRun;
// WindowServer's next present waits here while the previous asynchronous flip is still on its way to the panel. It
// waited in IOSleep(1) steps, each overshooting by a millisecond or more - a large slice of a 6.9 ms frame at 144 Hz,
// where the desktop then ran near half the panel rate. The flip's worker wakes the waiter when it finishes; the busy
// flag is still re-read at least every 250 us. The bound is one refresh period and a quarter, published by the
// framebuffer from its mode (NVRMFlipWaitUs): a flip in flight lands at the next vblank, so a wait past that only
// holds WindowServer's thread; the frame is dropped instead and the next one follows the flip.
static IOLock *gIopAsLock;
static uint64_t nvAccelFlipWaitUs(IOService *fb)
{
    // A retained copy: a mode switch republishes the property, which releases the number getProperty would return.
    OSObject *o = fb ? fb->copyProperty("NVRMFlipWaitUs") : nullptr;
    OSNumber *n = OSDynamicCast(OSNumber, o);
    const uint64_t us = n ? n->unsigned64BitValue() : 0;
    if (o) o->release();
    return us ? us : 50000;   // before the framebuffer has a mode, the old 50 ms
}
// What the framebuffer's answer to a flip means for the frame: on the panel, kept (busy: the flip before it is still
// landing, the next present follows it), or refused (copied, and three in a row turn the asynchronous swap off).
enum { kNvFlipShown = 0, kNvFlipKept = 1, kNvFlipRefused = 2 };
static int nvAccelFlipOutcome(IOReturn rr)
{
    return rr == kIOReturnSuccess ? kNvFlipShown : rr == kIOReturnBusy ? kNvFlipKept : kNvFlipRefused;
}
static bool nvAccelIopAsyncBusy(const void *pipe)
{
    for (unsigned h = 0; h < kNvMaxFB; h++)
        if (gIopAs[h].pipe == pipe && __atomic_load_n(&gIopAs[h].busy, __ATOMIC_ACQUIRE)) return true;
    return false;
}
static void nvAccelIopAsyncRun(void *p0, void *)
{
    NVIopAsync *e = (NVIopAsync *)p0;
    const unsigned head = (unsigned)(e - gIopAs);
    IOSurface *s = e->s; e->s = nullptr;
  again:
    // WindowServer did not wait for this composite. Wait only on this per-head worker, never on the shared display
    // workloop. If the bounded wait expires, drop this frame and retain the last confirmed scanout.
    const bool ready = nvSurfWaitReadyOffWorkloop(s->getSurfaceID());
    IOReturn rr = kIOReturnBusy;
    uint32_t scanoutLease = 0;
    if (ready) {
        const OSSymbol *sym = OSSymbol::withCStringNoCopy("nvFlipToSurfacePure");
        rr = sym ? nvSurfFlipIfReady(s->getSurfaceID(), e->fb, sym, &e->f, &scanoutLease) : kIOReturnNoMemory;
        if (sym) sym->release();
    }
    const int outcome = nvAccelFlipOutcome(rr);
    if (outcome == kNvFlipShown) {
        gIopAsyncRefuseRun = 0;
        if (gIopFlipPrev[head]) ((OSObject *)gIopFlipPrev[head])->release();
        if (gIopFlipLeaseFront[head]) phxAccelSurfaceReadRelease(gIopFlipLeaseFront[head]);
        gIopFlipPrev[head] = gIopFlipFront[head]; gIopFlipFront[head] = s; gIopFlipped[head] = true;
        gIopFlipLeaseFront[head] = scanoutLease;
        const SInt64 n = OSAddAtomic64(1, &gCntIopFlip); OSAddAtomic64(1, &gCntIopAsync);
        if (n < 4 || n == 600 || (n & 0xffff) == 0)
            ALOG("iop: ASYNC swap #%lld head %u: surface 0x%x %ux%u pitch %u scanned out of its own VRAM (flipResult %d)",
                 (long long)n + 1, head, s->getSurfaceID(), e->f.width, e->f.height, e->f.pitch, e->f.flipResult);
    } else if (outcome == kNvFlipKept) {
        OSAddAtomic64(1, &gCntIopLate);
        ((OSObject *)s)->release();
    } else {
        OSAddAtomic64(1, &gCntIopAsyncRefused); OSAddAtomic64(1, &gCntIopFlipNo[7]);
        if (gIopFlipLogs < 8) { gIopFlipLogs++; ALOG("iop: async flip REFUSED (0x%x, flipResult %d) head %u -- that frame is not on the panel",
                                                     (unsigned)rr, e->f.flipResult, head); }
        if (++gIopAsyncRefuseRun >= 3 && gIopAsync) {
            gIopAsync = 0;
            ALOG("iop: b89k 3 async refusals in a row -- debug.nvaccel_iop_async=0 (synchronous flip, which copies on refusal)");
        }
        ((OSObject *)s)->release();
    }
    // A frame queued behind this flip follows it at once; otherwise the worker is free and the waiter is woken.
    IOSurface *queued = nullptr;
    if (gIopAsLock) {
        IOLockLock(gIopAsLock);
        queued = e->next; e->next = nullptr;
        if (queued) { for (unsigned i = 0; i < sizeof e->f; i++) ((volatile unsigned char *)&e->f)[i] = ((const volatile unsigned char *)&e->nextF)[i]; }
        else { __atomic_store_n(&e->busy, 0, __ATOMIC_RELEASE); IOLockWakeup(gIopAsLock, (event_t)&e->busy, false); }
        IOLockUnlock(gIopAsLock);
    } else {
        __atomic_store_n(&e->busy, 0, __ATOMIC_RELEASE);
    }
    _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(e->pipe, nullptr);
    if (queued) { s = queued; goto again; }
}
static bool nvAccelIopAsyncStart(void *pipe, IOService *fb, unsigned head, IOSurface *s, const struct NVRMFlipRequest *f)
{
    NVIopAsync *e = &gIopAs[head];
    if (!gIopAsLock) { IOLock *l = IOLockAlloc(); if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gIopAsLock)) IOLockFree(l); }
    if (__atomic_load_n(&e->busy, __ATOMIC_ACQUIRE)) {
        uint64_t end = 0; clock_interval_to_deadline((uint32_t)nvAccelFlipWaitUs(fb), kMicrosecondScale, &end);
        while (__atomic_load_n(&e->busy, __ATOMIC_ACQUIRE) && mach_absolute_time() < end) {
            if (!gIopAsLock) { IOSleep(1); continue; }
            uint64_t next = 0; clock_interval_to_deadline(250, kMicrosecondScale, &next);
            if (next > end) next = end;
            IOLockLock(gIopAsLock);
            if (__atomic_load_n(&e->busy, __ATOMIC_ACQUIRE))
                IOLockSleepDeadline(gIopAsLock, (event_t)&e->busy, next, THREAD_UNINT);
            IOLockUnlock(gIopAsLock);
        }
    }
    if (__atomic_load_n(&e->busy, __ATOMIC_ACQUIRE) && gIopAsLock) {
        // Still in flight past the bound: this frame is queued for the worker instead of holding WindowServer any
        // longer, replacing an older queued frame (that one is the dropped frame the counter names).
        IOLockLock(gIopAsLock);
        if (__atomic_load_n(&e->busy, __ATOMIC_ACQUIRE) && e->pipe == pipe && e->fb == fb) {
            IOSurface *old = e->next;
            ((OSObject *)s)->retain();
            e->next = s;
            for (unsigned i = 0; i < sizeof *f; i++) ((volatile unsigned char *)&e->nextF)[i] = ((const unsigned char *)f)[i];
            IOLockUnlock(gIopAsLock);
            if (old) { OSAddAtomic64(1, &gCntIopAsyncDrop); ((OSObject *)old)->release(); }
            return true;
        }
        IOLockUnlock(gIopAsLock);
    }
    if (__atomic_load_n(&e->busy, __ATOMIC_ACQUIRE)) {
        OSAddAtomic64(1, &gCntIopAsyncDrop);
        return true;
    }
    if (!e->call) e->call = thread_call_allocate(nvAccelIopAsyncRun, e);
    if (!e->call) return false;
    ((OSObject *)s)->retain();
    e->pipe = pipe; e->fb = fb; e->s = s;
    for (unsigned i = 0; i < sizeof *f; i++) ((volatile unsigned char *)&e->f)[i] = ((const unsigned char *)f)[i];
    __atomic_store_n(&e->busy, 1, __ATOMIC_RELEASE);
    thread_call_enter(e->call);
    return true;
}
static bool nvAccelIopFlip(IOService *fb, unsigned head, IOSurface *s, void *pipe)
{
    if (!gIopFlip || !fb || !s || head >= kNvMaxFB) return false;
    // zero-copy scan-out is an NVIDIA display-engine flip; another vendor's panel (NMIntelFB) always takes the copy
    if (!fb->metaCast("NVRMNVDAFramebuffer")) return false;
    NVAccel::Active activeOwner;
    NVAccel *a = activeOwner.ptr;
    if (!a) return nvAccelIopFlipNo(1);
    if (s->getPixelFormat() != 0x42475241u) return nvAccelIopFlipNo(2);
    NVResource *res = nullptr; NVVidMemory *vm = nullptr; void *kmem = nullptr; unsigned long long bytes = 0;
    if (nvAccelIopCacheGet(s, &res, &vm, &kmem, &bytes)) {
        OSAddAtomic64(1, &gCntIopFlipHit);
    } else {
        if (!nvFamLock(a, true)) return nvAccelIopFlipNo(3);
        void *cache = _ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej((void *)a, (void *)s, 0);
        OSObject *ctx = cache ? *(OSObject *volatile *)((unsigned char *)cache + 0x20) : nullptr;
        res = OSDynamicCast(NVResource, ctx);
        vm = res ? nvres_vidmem(res) : nullptr;
        kmem = (vm && vm->fRmHandle && vm->fBytes && !vm->fScanout) ? vm->fRmHandle : nullptr;
        bytes = vm ? vm->fBytes : 0;
        if (cache) ((OSObject *)cache)->release();
        nvFamUnlock(a);
        OSAddAtomic64(1, &gCntIopFlipMiss);
        if (kmem) nvAccelIopCachePut(s, res, vm, kmem, bytes);
    }
    volatile unsigned short *valid = res ? *(unsigned short *volatile *)((volatile unsigned char *)res + 0x30) : nullptr;
    const bool vramNewest = valid && (valid[6] & 1u);
    if (!kmem) return nvAccelIopFlipNo(4);
    if (!vramNewest) return nvAccelIopFlipNo(5);
    // Checked against the allocation this flip submits (vm, resolved above and cached), not re-resolved from the
    // resource: this runs outside the family lock, and the record must describe the VRAM that is about to be scanned.
    if (!nvAccelIopVramFlippable(vramNewest, nvAccelPluginWrote(res->fPluginWroteCookie, vm->fAllocationCookie))) {
        const SInt64 n = OSAddAtomic64(1, &gCntIopUnwritten);
        if (n < 4 || (n & 0xfff) == 0)
            ALOG("iop: surface 0x%x: VRAM marked newest but the plugin never wrote it -- copying its system memory instead of flipping (%lld so far)",
                 s->getSurfaceID(), (long long)n + 1);
        return false;
    }
    const unsigned long long W = s->getWidth(), H = s->getHeight(), P = s->getBytesPerRow();
    if (!W || !H || P < 4 * W || H * P > bytes) return nvAccelIopFlipNo(6);
    struct NVRMFlipRequest f; nvSVZero(&f, sizeof f);
    f.version = NVRM_FLIP_ABI_VERSION; f.kapiMemory = kmem; f.allocationCookie = vm->fAllocationCookie; f.width = (unsigned)W; f.height = (unsigned)H; f.pitch = (unsigned)P;
    if (gIopAsync && pipe) return nvAccelIopAsyncStart(pipe, fb, head, s, &f);
    const OSSymbol *sym = OSSymbol::withCStringNoCopy("nvFlipToSurfacePure");
    uint32_t scanoutLease = 0;
    IOReturn rr = sym ? nvSurfFlipIfReady(s->getSurfaceID(), fb, sym, &f, &scanoutLease) : kIOReturnNoMemory;
    if (sym) sym->release();
    if (nvAccelFlipOutcome(rr) == kNvFlipKept) { OSAddAtomic64(1, &gCntIopLate); return true; }   // the frame on the panel stays
    if (rr != kIOReturnSuccess) {
        if (gIopFlipLogs < 8) { gIopFlipLogs++; ALOG("iop: flip REFUSED (0x%x, flipResult %d) head %u %llux%llu pitch %llu -- copying",
                                                     (unsigned)rr, f.flipResult, head, W, H, P); }
        return nvAccelIopFlipNo(7);
    }
    ((OSObject *)s)->retain();
    if (gIopFlipPrev[head]) ((OSObject *)gIopFlipPrev[head])->release();
    if (gIopFlipLeaseFront[head]) phxAccelSurfaceReadRelease(gIopFlipLeaseFront[head]);
    gIopFlipPrev[head] = gIopFlipFront[head]; gIopFlipFront[head] = s; gIopFlipped[head] = true;
    gIopFlipLeaseFront[head] = scanoutLease;
    const SInt64 n = OSAddAtomic64(1, &gCntIopFlip);
    if (n < 4 || n == 600 || (n & 0xffff) == 0)
        ALOG("iop: zero-copy swap #%lld head %u: surface 0x%x %llux%llu pitch %llu scanned out of its own VRAM (flipResult %d)",
             (long long)n + 1, head, s->getSurfaceID(), W, H, P, f.flipResult);
    return true;
}
static int nvaccel_crc_sysctl SYSCTL_HANDLER_ARGS
{
    unsigned v = 0;
#ifndef NMX_ACCEL   // PhxAccel: no NVKMS, so no display CRC
    NVAccel::Active activeOwner;
    NVAccel *a = activeOwner.ptr;
    IOService *fb = a ? a->fFB : nullptr;
    IOService *nub = fb ? fb->getProvider() : nullptr;
    OSNumber *n = nub ? OSDynamicCast(OSNumber, nub->getProperty("nvkms-kapi")) : nullptr;
    struct NvKmsKapiFunctionsTable *k = n ? (struct NvKmsKapiFunctionsTable *)(uintptr_t)n->unsigned64BitValue() : nullptr;
    struct NVRMRmHandles h; nvSVZero(&h, sizeof h);
    if (k && k->getCRC32 && gCrcHead >= 0 && gCrcHead < 8 && nvAccelRmHandles(&h) && h.kapiDevice) {
        struct NvKmsKapiCrcs c; nvSVZero(&c, sizeof c);
        if (k->getCRC32((struct NvKmsKapiDevice *)h.kapiDevice, (NvU32)gCrcHead, &c))
            v = c.compositorCrc32.supported ? c.compositorCrc32.value : (c.outputCrc32.supported ? c.outputCrc32.value : 0);
    }
#endif
    int out = (int)v;
    return sysctl_handle_int(oidp, &out, 0, req);
}
static void nvAccelIopHome(IOService *fb, unsigned head)
{
    if (!fb || head >= kNvMaxFB || !gIopFlipped[head] || !fb->metaCast("NVRMNVDAFramebuffer")) return;
    struct NVRMFlipRequest f; nvSVZero(&f, sizeof f);
    f.version = NVRM_FLIP_ABI_VERSION; f.flags = 1u;
    const OSSymbol *sym = OSSymbol::withCStringNoCopy("nvFlipToSurfacePure");
    IOReturn rr = sym ? fb->callPlatformFunction(sym, false, &f, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
    if (sym) sym->release();
    OSAddAtomic64(1, &gCntIopFlipHome);
    // Busy: the flip before HOME is still landing and HOME was not submitted, so the panel is not home yet and the
    // next copied frame tries again. Clearing the flag here left every later copy offscreen behind that flip.
    if (rr != kIOReturnSuccess) {
        if (rr != kIOReturnBusy && gIopFlipLogs < 8) { gIopFlipLogs++; ALOG("iop: HOME flip refused (0x%x) head %u", (unsigned)rr, head); }
        return;
    }
    gIopFlipped[head] = false;
    if (gIopFlipLeaseFront[head]) phxAccelSurfaceReadRelease(gIopFlipLeaseFront[head]);
    gIopFlipLeaseFront[head] = 0;
}
static void nvAccelSurfScanoutSync(IOSurface *s)
{
    NVAccel::Active activeOwner;
    if (!s || !activeOwner.ptr || !nvSVPend(_ZNK9IOSurface12getSurfaceIDEv((void *)s), 2)) return;
    NVAccel *a = activeOwner.ptr;
    if (!nvFamLock(a, true)) {
        if (++gNVSVLockMiss <= 8 || (gNVSVLockMiss & 1023) == 0)
            ALOG("surfvram scanout: accelerator lock busy, surface %u stays pending (misses %u)",
                 _ZNK9IOSurface12getSurfaceIDEv((void *)s), gNVSVLockMiss);
        return;
    }
    void *cache = _ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej((void *)a, (void *)s, 0);
    OSObject *ctx = cache ? *(OSObject *volatile *)((unsigned char *)cache + 0x20) : nullptr;
    NVResource *res = OSDynamicCast(NVResource, ctx);
    bool out = false;
    if (res) res->pageoff(nullptr, true, &out, 0);
    if (!out) nvSVPend(_ZNK9IOSurface12getSurfaceIDEv((void *)s), 0);
    if (cache) ((OSObject *)cache)->release();
    nvFamUnlock(a);
}
// True when the surface's system memory holds its newest pixels, after moving them there if the GPU drew them into VRAM.
// Unlike nvAccelSurfScanoutSync it waits a few ms for the accelerator lock and does not clear the pending mark when the
// page-off fails. At most 4 frames in a row are held back per head: a surface that never syncs is copied as before
// rather than freezing the panel.
static unsigned gIopCopyHeld[kNvMaxFB];
static bool nvAccelSurfCopyReady(IOSurface *s, unsigned head)
{
    NVAccel::Active activeOwner;
    NVAccel *a = activeOwner.ptr;
    if (!s || !a) return true;
    const unsigned id = _ZNK9IOSurface12getSurfaceIDEv((void *)s);
    bool ready = !nvSVPend(id, 2);
    if (!ready) {
        bool locked = false;
        for (unsigned i = 0; i < 8 && !(locked = nvFamLock(a, true)); i++) IOSleep(1);
        if (locked) {
            void *cache = _ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej((void *)a, (void *)s, 0);
            OSObject *ctx = cache ? *(OSObject *volatile *)((unsigned char *)cache + 0x20) : nullptr;
            NVResource *res = OSDynamicCast(NVResource, ctx);
            volatile unsigned short *valid = res ? *(unsigned short *volatile *)((volatile unsigned char *)res + 0x30) : nullptr;
            if (!res || !valid || (valid[0] & 1u)) ready = true;
            else if (!nvAccelIopCopyNeedsPageoff(false, nvAccelResPluginWrote(res))) { ready = true; OSAddAtomic64(1, &gCntIopCopyUnwritten); }
            else { bool out = false; res->pageoff(nullptr, true, &out, 0); ready = out || (valid[0] & 1u); }
            if (ready) nvSVPend(id, 0);
            if (cache) ((OSObject *)cache)->release();
            nvFamUnlock(a);
        }
    }
    if (head >= kNvMaxFB) return true;
    if (ready) { gIopCopyHeld[head] = 0; return true; }
    if (++gIopCopyHeld[head] > 4) { gIopCopyHeld[head] = 0; return true; }
    OSAddAtomic64(1, &gCntIopCopySkip);
    return false;
}

static unsigned nvVaAllocLogged, nvVaMapLogged;

static unsigned long long nvAccelGpuVaAlloc(IOAccelMemoryMap *map,
                                            unsigned long long len, unsigned long long align)
{
    NVMemoryMap *mm = OSDynamicCast(NVMemoryMap, map);
    if (!mm || !len) return 0;
    if (mm->fGpuVa) return mm->fGpuVa;

    struct NVRMRmHandles h;
    if (!nvAccelRmHandles(&h)) return 0;

    struct NVRMGpuVaRequest g;
    nvAccelZero(&g, sizeof g);
    g.version = NVRM_GPUVA_ABI_VERSION;
    g.kapiDevice = h.kapiDevice;
    g.size = len; g.align = align;
    if (nvAccelGpuVaCall(NVRM_GPUVA_FN_ALLOC, &g) != kIOReturnSuccess || !g.gpuva) {
        if (nvVaAllocLogged < 8) { nvVaAllocLogged++;
            ALOG("gpuVaAlloc: RM refused %llu bytes (align %llu) -> status 0x%x", len, align, g.status); }
        return 0;
    }
    mm->fHVirt = g.hVirt; mm->fGpuVa = g.gpuva; mm->fVaLen = len;
    if (nvVaAllocLogged < 8) { nvVaAllocLogged++;
        ALOG("gpuVaAlloc: %llu bytes -> gpuVA 0x%llx (hVirt 0x%x)", len, g.gpuva, g.hVirt); }
    return g.gpuva;
}

static void nvAccelGpuVaFree(IOAccelMemoryMap *map)
{
    NVMemoryMap *mm = OSDynamicCast(NVMemoryMap, map);
    if (!mm || !mm->fHVirt) return;
    struct NVRMRmHandles h;
    if (!nvAccelRmHandles(&h)) return;
    struct NVRMGpuVaRequest g;
    nvAccelZero(&g, sizeof g);
    g.version = NVRM_GPUVA_ABI_VERSION;
    g.kapiDevice = h.kapiDevice;
    g.hVirt = mm->fHVirt; g.hMemory = mm->fMapped ? mm->fHRmMemory : 0; g.size = mm->fVaLen;
    g.gpuva = mm->fGpuVa;
    nvAccelGpuVaCall(NVRM_GPUVA_FN_FREE, &g);
    OSAddAtomic64(1, &gCntMapFree);
    mm->fHVirt = 0; mm->fGpuVa = 0; mm->fVaLen = 0; mm->fMapped = false;
}

bool NVMemoryMap::commitIntoGPUPageTable()
{
    if (fMapped) return true;
    NVVidMemory *vm = OSDynamicCast(NVVidMemory, fMem);
    void *kapiMem = vm ? vm->fRmHandle : nullptr;
    unsigned long long len = fVaLen ? fVaLen : getLength();
    if (!fHVirt || !kapiMem || !len) {
        if (fCommits < 8) { fCommits++;
            ALOG("MM commit: NOT MAPPED -- hVirt 0x%x kapiMem %p len %llu (mem %p%s)",
                 fHVirt, kapiMem, len, fMem, vm ? "" : ", not an NVVidMemory"); }
        return false;
    }
    struct NVRMRmHandles h;
    if (!nvAccelRmHandles(&h)) return false;
    struct NVRMGpuVaRequest g;
    nvAccelZero(&g, sizeof g);
    g.version = NVRM_GPUVA_ABI_VERSION;
    g.kapiDevice = h.kapiDevice; g.kapiMemory = kapiMem;
    g.hVirt = fHVirt; g.size = len;
    g.isVidmem = 1;
    if (nvAccelGpuVaCall(NVRM_GPUVA_FN_MAP, &g) != kIOReturnSuccess) {
        if (fCommits < 8) { fCommits++;
            ALOG("MM commit: MAP_MEMORY_DMA refused gpuVA 0x%llx len %llu -> status 0x%x",
                 fGpuVa, len, g.status); }
        return false;
    }
    fHRmMemory = g.hMemory; fMapped = true;
    OSAddAtomic64(1, &gCntMapCommit);
    if (g.gpuva) fGpuVa = g.gpuva;
    if (fCommits < 8) { fCommits++;
        ALOG("MM commit: MAPPED gpuVA 0x%llx len %llu <- hMem 0x%x  *** the GPU can reach these bytes ***",
             fGpuVa, len, g.hMemory); }
    return true;
}

void NVMemoryMap::releaseFromGPUPageTable()
{
    if (!fMapped || !fHVirt) return;
    struct NVRMRmHandles h;
    if (!nvAccelRmHandles(&h)) return;
    struct NVRMGpuVaRequest g;
    nvAccelZero(&g, sizeof g);
    g.version = NVRM_GPUVA_ABI_VERSION;
    g.kapiDevice = h.kapiDevice;
    g.hVirt = fHVirt; g.hMemory = fHRmMemory; g.size = fVaLen;
    g.gpuva = fGpuVa;
    g.flags = NVRM_GPUVA_FLAG_UNMAP_ONLY;
    nvAccelGpuVaCall(NVRM_GPUVA_FN_FREE, &g);
    fMapped = false;
    OSAddAtomic64(1, &gCntMapRelease);
}

static void nvAccelWriteStamp(int index, unsigned int value)
{
    NVAccel::Active activeOwner;
    NVAccel *a = activeOwner.ptr;
    if (!a || index < 0 || index >= 4096) return;
    auto *stamps = __atomic_load_n(&a->fStamps, __ATOMIC_ACQUIRE);
    if (!stamps) return;
    volatile unsigned int *base = (volatile unsigned int *)stamps->getBytesNoCopy();
    if (!base) return;
    base[index] = value;
}

static unsigned nvFrontSamples, nvFrontFlips;
static unsigned nvFrontLastSum;
static void nvAccelSampleFront(NVVidMemory *vm, unsigned w, unsigned h, unsigned pitch)
{
    if (!vm || !vm->fKva || !pitch || !w || !h) return;
#define NVFRONT_EVERY 10u
    if (++nvFrontFlips % NVFRONT_EVERY) return;
    if (nvFrontSamples >= 40) return;
    nvFrontSamples++;
    const volatile unsigned int *px = (const volatile unsigned int *)vm->fKva;
    const unsigned ppr = pitch / 4;
    unsigned n = 0, nonzero = 0, sum = 0;
    for (unsigned y = 0; y < h; y += 8)
        for (unsigned x = 0; x < w; x += 8) {
            unsigned v = px[y * ppr + x];
            sum = sum * 33u + v; if (v) nonzero++; n++;
        }
    const unsigned p1 = (w > 100  && h > 100)  ? px[100  * ppr + 100]  : 0u;
    const unsigned p2 = (w > 960  && h > 540)  ? px[540  * ppr + 960]  : 0u;
    const unsigned p3 = (w > 1800 && h > 1000) ? px[1000 * ppr + 1800] : 0u;
    const bool moved = (nvFrontSamples > 1) && (sum != nvFrontLastSum);
    ALOG("FRONT SURFACE sample %u: sum 0x%08x %s nonzero %u/%u "
         "px(100,100)=0x%08x px(960,540)=0x%08x px(1800,1000)=0x%08x %ux%u pitch %u",
         nvFrontSamples, sum,
         moved ? "*** MOVED -- A LIVE WRITER IS PAINTING THE SCANNED-OUT SURFACE ***"
               : (nvFrontSamples > 1 ? "(UNCHANGED since last sample -- frozen, not proof of a picture)"
                                     : "(first sample -- motion is the proof, wait for the next)"),
         nonzero, n, p1, p2, p3, w, h, pitch);
    nvFrontLastSum = sum;
}

static unsigned nvSwapProbes;
static void nvAccelResStats(IOAccelResource2 *res, const char *tag)
{
    if (!res) { ALOG("  swap %s: (null)", tag); return; }
    NVVidMemory *vm = nvres_vidmem(res);
    const unsigned char *r = (const unsigned char *)res;
    const unsigned w     = *(const volatile unsigned short *)(r + 0xb0);
    const unsigned h     = *(const volatile unsigned short *)(r + 0xb2);
    const unsigned pitch = *(const volatile unsigned int   *)(r + 0xb8);
    if (!vm || !vm->fKva || !pitch || !w || !h) {
        ALOG("  swap %s: %ux%u pitch %u vm %p kva %p scanout %d -- NOT SAMPLEABLE",
             tag, w, h, pitch, vm, vm ? vm->fKva : nullptr, vm ? (int)vm->fScanout : -1);
        return;
    }
    const volatile unsigned int *px = (const volatile unsigned int *)vm->fKva;
    const unsigned ppr = pitch / 4;
    unsigned n = 0, nonzero = 0, sum = 0;
    for (unsigned y = 0; y < h; y += 8)
        for (unsigned x = 0; x < w; x += 8) {
            unsigned v = px[y * ppr + x];
            sum = sum * 33u + v; if (v) nonzero++; n++;
        }
    ALOG("  swap %s: %ux%u pitch %u scanout %d  sum 0x%08x  nonzero %u/%u  %s",
         tag, w, h, pitch, (int)vm->fScanout, sum, nonzero, n,
         nonzero ? "*** HAS CONTENT -- THIS IS THE SOURCE ***" : "(empty)");
}
bool nvAccelResHasContent(IOAccelResource2 *res)
{
    if (!res) return false;
    NVVidMemory *vm = nvres_vidmem(res);
    if (!vm || !vm->fKva) return false;
    const unsigned char *r = (const unsigned char *)res;
    const unsigned w     = *(const volatile unsigned short *)(r + 0xb0);
    const unsigned h     = *(const volatile unsigned short *)(r + 0xb2);
    const unsigned pitch = *(const volatile unsigned int   *)(r + 0xb8);
    if (!w || !h || pitch < 4) return false;
    const volatile unsigned int *px = (const volatile unsigned int *)vm->fKva;
    const unsigned ppr = pitch / 4;
    for (unsigned iy = 1; iy <= 4; iy++)
        for (unsigned ix = 1; ix <= 4; ix++) {
            const unsigned x = (w * ix) / 5, y = (h * iy) / 5;
            if (x < w && y < h && px[y * ppr + x]) return true;
        }
    return false;
}

void nvAccelSwapProbe(IOAccelResource2 *a1, IOAccelResource2 *a2)
{
    if (nvSwapProbes >= 6) return;
    nvSwapProbes++;
    ALOG("SWAP PROBE %u -- which argument holds the composited frame?", nvSwapProbes);
    nvAccelResStats(a1, "a1");
    nvAccelResStats(a2, "a2");
}

static unsigned nvFlipWhy = 0;
#define NVFLIPWHY(...) do { if (nvFlipWhy < 20) { nvFlipWhy++; ALOG(__VA_ARGS__); } } while (0)

#define NVSCANOUT_COPY_MAX 120
static unsigned nvScanoutCopies = 0;
static bool nvAccelCopyToScanout(IOAccelResource2 *res)
{
    if (nvScanoutCopies >= NVSCANOUT_COPY_MAX) return false;
    if (!res) return false;
    NVAccel::Active activeOwner;
    NVAccel *a = activeOwner.ptr;
    if (!a || !a->fFB) { NVFLIPWHY("copyToScanout: no accelerator/framebuffer"); return false; }
    if (gNvHeadsPiped & (gNvHeadsPiped - 1)) { NVFLIPWHY("copyToScanout: refused -- heads piped 0x%x, no way to tell whose frame this is", gNvHeadsPiped); return false; }
    NVVidMemory *vm = nvres_vidmem(res);
    if (!vm || !vm->fKva) { NVFLIPWHY("copyToScanout: source has no kva"); return false; }

    const unsigned char *rr = (const unsigned char *)res;
    const unsigned w     = *(const volatile unsigned short *)(rr + 0xb0);
    const unsigned h     = *(const volatile unsigned short *)(rr + 0xb2);
    const unsigned pitch = *(const volatile unsigned int   *)(rr + 0xb8);
    if (!w || !h || pitch < 4) { NVFLIPWHY("copyToScanout: source geometry %ux%u pitch %u", w, h, pitch); return false; }

    struct NVRMVramRequest q;
    for (unsigned i = 0; i < sizeof q; i++) ((volatile unsigned char *)&q)[i] = 0;
    q.version = NVRM_VRAM_ABI_VERSION;
    IOReturn ret = a->askFramebufferForScanout(&q);
    if (ret != kIOReturnSuccess || !q.kva || !q.pitch) {
        NVFLIPWHY("copyToScanout: framebuffer would not describe its scanout (0x%x kva %p pitch %u)",
                  (unsigned)ret, q.kva, q.pitch);
        return false;
    }

    const unsigned rows = (h < q.height) ? h : q.height;
    const unsigned rowb = ((pitch < q.pitch) ? pitch : q.pitch) & ~3u;
    const unsigned words = rowb / 4;
    const unsigned spr = pitch / 4, dpr = q.pitch / 4;
    const volatile unsigned int *s = (const volatile unsigned int *)vm->fKva;
    volatile unsigned int *d = (volatile unsigned int *)q.kva;
    for (unsigned y = 0; y < rows; y++) {
        const volatile unsigned int *sp = s + (unsigned long)y * spr;
        volatile unsigned int *dp = d + (unsigned long)y * dpr;
        for (unsigned x = 0; x < words; x++) dp[x] = sp[x];
    }
    nvScanoutCopies++;
    if (nvScanoutCopies <= 3 || nvScanoutCopies == NVSCANOUT_COPY_MAX)
        ALOG("*** COPIED THE COMPOSITED FRAME ONTO THE PANEL *** #%u: %ux%u, %u rows x %u bytes, "
             "src kva %p pitch %u -> scanout kva %p phys 0x%llx pitch %u%s",
             nvScanoutCopies, w, h, rows, rowb, vm->fKva, pitch, q.kva,
             (unsigned long long)q.phys, q.pitch,
             nvScanoutCopies == NVSCANOUT_COPY_MAX ? "  [CAP REACHED -- stopping, panel keeps this frame]" : "");
    return true;
}

static bool nvAccelFlipTo(IOAccelResource2 *res)
{
    if (!res) { NVFLIPWHY("nvAccelFlipTo: no resource"); return false; }
    NVAccel::Active activeOwner;
    NVAccel *a = activeOwner.ptr;
    if (!a || !a->fFB) { NVFLIPWHY("nvAccelFlipTo: accel %p fFB %p", a, a ? a->fFB : nullptr); return false; }
    if (gNvHeadsPiped & (gNvHeadsPiped - 1)) { NVFLIPWHY("nvAccelFlipTo: refused -- heads piped 0x%x, no way to tell whose surface this is", gNvHeadsPiped); return false; }
    NVVidMemory *vm = nvres_vidmem(res);
    if (!vm || !vm->fRmHandle) {
        NVFLIPWHY("nvAccelFlipTo: vm %p fRmHandle %p -- the composited surface has no RM memory to flip to",
                  vm, vm ? vm->fRmHandle : nullptr);
        return false;
    }
    if (vm->fScanout) { NVFLIPWHY("nvAccelFlipTo: already the scanout"); return false; }

    const unsigned char *r = (const unsigned char *)res;
    const unsigned w     = *(const volatile unsigned short *)(r + 0xb0);
    const unsigned h     = *(const volatile unsigned short *)(r + 0xb2);
    const unsigned pitch = *(const volatile unsigned int   *)(r + 0xb8);
    if (!w || !h || !pitch) { NVFLIPWHY("nvAccelFlipTo: geometry %ux%u pitch %u", w, h, pitch); return false; }

    struct NVRMFlipRequest f;
    volatile unsigned char *z = (volatile unsigned char *)&f;
    for (unsigned i = 0; i < sizeof f; i++) z[i] = 0;
    f.version = NVRM_FLIP_ABI_VERSION;
    f.kapiMemory = vm->fRmHandle; f.allocationCookie = vm->fAllocationCookie;
    f.width = w; f.height = h; f.pitch = pitch;

    const OSSymbol *sym = OSSymbol::withCStringNoCopy(NVRM_FLIP_FN);
    if (!sym) { NVFLIPWHY("nvAccelFlipTo: OSSymbol allocation failed"); return false; }
    IOReturn rr = a->fFB->callPlatformFunction(sym, false, &f, nullptr, nullptr, nullptr);
    sym->release();
    if (rr != kIOReturnSuccess) {
        NVFLIPWHY("nvAccelFlipTo: framebuffer refused the flip (0x%x, flipResult %d) for %ux%u pitch %u kapiMemory %p",
                  (unsigned)rr, f.flipResult, w, h, pitch, vm->fRmHandle);
        return false;
    }
    NVFLIPWHY("nvAccelFlipTo: *** FLIPPED *** to %ux%u pitch %u kapiMemory %p (flipResult %d)",
              w, h, pitch, vm->fRmHandle, f.flipResult);
    nvAccelSampleFront(vm, w, h, pitch);
    return true;
}

IOReturn NVAccel::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (fn && p1 && fn->isEqualTo(NVACCEL_SS_FN))
        return nvAccelSurfVram((struct NVRMSurfShareEsc *)p1, (task_t)p2, (unsigned)(uintptr_t)p3);
    return IOService::callPlatformFunction(fn, wait, p1, p2, p3, p4);
}

NM_TAHOE_FWD_DEFS
