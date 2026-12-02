// vcnboot: bring up the Radeon 780M's VCN 4.0.2 unified queue through PhxBringup's existing debug selectors
// (root, phxdebug=1).
//
//   vcnboot plan                    print the start plan; no PhxBringup, no root, no register
//   vcnboot status                  read the VCN status registers
//   vcnboot load <vcn_4_0_2.bin>    hand the firmware to the PSP (LOAD_IP_FW, type 13); prints the address it answers
//   vcnboot powerup                 SMU PowerUpVcn (0x07): the VCN is power-gated by default; then re-read its registers
//   vcnboot powerdown               SMU PowerDownVcn (0x06): the paired way back, after 'stop'
//   vcnboot boot <fw_addr> <crc32>  check the VRAM windows are free, prepare the shared page, run the start plan
//   vcnboot ringtest                one END on the ring, then wait for the read pointer to move
//   vcnboot stop                    run the stop plan
//
// build (on the Mac): clang++ -std=c++17 -O2 -o vcnboot tools/phxctl/vcnboot.cpp src/amd/rdna3_vcn_firmware.cpp -I src -I src/amd \
//            -framework IOKit -framework CoreFoundation
//
// Only selectors PhxBringup already has are used: READREGS (2), VRAM read (102), FW stage (104), LOAD_IP_FW (105),
// register write (108), VRAM write (109) and the SMU mailbox (100, only the two VCN power messages). No queue is
// adopted and no indirect buffer is submitted: nothing here
// reaches MES, the CP or a client's VM. The ring is driven through UVD_RB_WPTR, as Linux does it without a doorbell.
// Not done here: DPG power gating, interrupts, VM flushes, a decode. A passing ringtest shows that the VCPU took
// the ring and consumed one command, and nothing more.
//
// 'powerup' / 'powerdown' go through the debug SMU selector, which is an allow-list; it names exactly the two
// VCN power messages (PowerUpVcn 0x07, PowerDownVcn 0x06) and refuses every other id before the mailbox. An older
// PhxBringup whose allow-list does not name them answers NotPermitted: 'status' and 'boot' then report the block as
// gated and refuse, which is the state 'powerup' is there to fix.

#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "phx_vcn40.h"
#include "rdna3_vcn_firmware.h"

#define UC_TYPE 0x4E34384Eu
#define SEL_HELLO 0
#define SEL_READREGS 2
#define SEL_DBG_VRAM_READ 102
#define SEL_DBG_FW_STAGE 104
#define SEL_DBG_PSP_LOADIPFW 105
#define SEL_DBG_WRITE_REG 108
#define SEL_DBG_VRAM_WRITE 109
#define SEL_DBG_SMU 100

// smu_v13_0_4_ppsmc.h: "PPSMC_MSG_PowerUpVcn 0x07: Power up VCN; VCN is power gated by default". Linux sends it in
// smu_hw_init() (amdgpu_smu.c) on the APU path, as the line after the EnableGfxImu bringup5.sh already sends, for
// every VCN instance with the instance in the argument's upper half. This GPU has one VCN instance: the argument is 0.
static const uint32_t kSmuPowerUpVcn = 0x07u;
static const uint32_t kSmuPowerDownVcn = 0x06u;
static const uint32_t kSmuOk = 0x1u;

// VRAM layout (PhxNativeABI.h and bringup5.sh): the ring, command and fence buffers below 20 MiB, the PSP's TMR at
// [0x8000000, 0xC000000) (64 MiB as bringup5.sh sets it up) and fw_buf at [0x4000000, 0x5000000). The VCN's own
// windows start 4 MiB above the TMR and are checked to read zero before anything is written to them.
#define VCN_WINDOWS_OFFSET 0x0C400000ull
#define VCN_RING_DW 1024
#define VCN_FW_SLOT 0x900000u   // fw_buf offset, above the GFX firmware (whose last payload ends at 0x8C0000)
#define VCN_DPG_SRAM_SLOT 0x980000u
static const uint32_t kPspFwTypeVcn0Ram = 49u; // psp_gfx_if.h GFX_FW_TYPE_VCN0_RAM

static io_connect_t conn;

static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "vcnboot: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

// ---- transport -------------------------------------------------------------------------------

static uint64_t fbMcBase, fbSize, fbAperture;
static uint32_t hdpFlushDword;

// A non-negative integer property PhxBringup published with setProperty(name, value, bits).
static bool serviceProperty(io_service_t svc, const char *name, uint64_t *out) {
    CFStringRef key = CFStringCreateWithCString(NULL, name, kCFStringEncodingASCII);
    CFTypeRef v = key ? IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0) : NULL;
    if (key)
        CFRelease(key);
    if (!v)
        return false;
    SInt64 n = 0;
    const bool ok = CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &n) && n >= 0;
    CFRelease(v);
    if (ok)
        *out = (uint64_t)n;
    return ok;
}

// phx-debug is published as a boolean (setProperty(name, bool)), so it reads back as kCFBooleanTrue, not as 1.
static bool servicePropertyBool(io_service_t svc, const char *name, bool *out) {
    CFStringRef key = CFStringCreateWithCString(NULL, name, kCFStringEncodingASCII);
    CFTypeRef v = key ? IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0) : NULL;
    if (key)
        CFRelease(key);
    if (!v)
        return false;
    const bool isBool = CFGetTypeID(v) == CFBooleanGetTypeID();
    if (isBool)
        *out = CFBooleanGetValue((CFBooleanRef)v);
    CFRelease(v);
    return isBool;
}

static void open_kext(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
    bool debug = false;
    if (!svc)
        die("PhxBringup service not found");
    const bool layout = serviceProperty(svc, "phx-fb-mc-base", &fbMcBase) && serviceProperty(svc, "phx-fb-size", &fbSize) &&
                        serviceProperty(svc, "phx-fb-aper-len", &fbAperture) && fbMcBase && fbSize && fbAperture;
    uint64_t hdp = 0;
    if (serviceProperty(svc, "phx-hdp-flush-dword", &hdp))
        hdpFlushDword = (uint32_t)hdp;
    // Refuse before IOServiceOpen when debug is off, so nothing below runs against a kext that would reject it anyway.
    const bool debugKnown = servicePropertyBool(svc, "phx-debug", &debug);
    kern_return_t kr = (layout && debugKnown && debug) ? IOServiceOpen(svc, mach_task_self(), UC_TYPE, &conn)
                                                        : kIOReturnNotPermitted;
    IOObjectRelease(svc);   // the service is not needed past IOServiceOpen
    if (!layout)
        die("cannot read PhxBringup's phx-fb-mc-base / phx-fb-size / phx-fb-aper-len");
    if (!debugKnown)
        die("PhxBringup does not publish phx-debug as a boolean");
    if (!debug)
        die("PhxBringup runs without phxdebug=1: its debug selectors are closed");
    if (kr)
        die("IOServiceOpen: 0x%08x", kr);
    uint64_t in[2] = {1, 1u << 8}, out[4];
    uint32_t n = 4;
    kr = IOConnectCallScalarMethod(conn, SEL_HELLO, in, 2, out, &n);
    if (kr)
        die("Hello: 0x%08x", kr);
}

static uint32_t read_reg(uint32_t reg) {
    uint64_t in[3] = {reg, 1, 0xFFFFFFFFull};
    uint32_t val = 0;
    size_t sz = 4;
    kern_return_t kr = IOConnectCallMethod(conn, SEL_READREGS, in, 3, NULL, 0, NULL, NULL, &val, &sz);
    if (kr)
        die("read register 0x%x: 0x%08x", reg, kr);
    return val;
}

// Returns what the register reads back after the write.
static uint32_t write_reg(uint32_t reg, uint32_t value) {
    uint64_t in[2] = {reg, value}, out[1] = {0};
    uint32_t n = 1;
    kern_return_t kr = IOConnectCallScalarMethod(conn, SEL_DBG_WRITE_REG, in, 2, out, &n);
    if (kr)
        die("write register 0x%x: 0x%08x", reg, kr);
    return (uint32_t)out[0];
}

static void vram_write32(uint64_t byteOff, uint32_t value) {
    uint64_t in[2] = {byteOff, value};
    kern_return_t kr = IOConnectCallScalarMethod(conn, SEL_DBG_VRAM_WRITE, in, 2, NULL, NULL);
    if (kr)
        die("VRAM write at +0x%llx: 0x%08x", (unsigned long long)byteOff, kr);
}

// count dwords from VRAM; false when the call fails (a failed read is never treated as data).
static bool vram_read(uint64_t byteOff, uint32_t count, uint32_t *out) {
    uint64_t in[2] = {byteOff, count};
    size_t sz = count * 4;
    return IOConnectCallMethod(conn, SEL_DBG_VRAM_READ, in, 2, NULL, 0, NULL, NULL, out, &sz) == kIOReturnSuccess &&
           sz == count * 4;
}

// True when every dword of [byteOff, byteOff + bytes) reads zero.
static bool vram_is_zero(uint64_t byteOff, uint64_t bytes) {
    uint32_t buf[256];
    for (uint64_t o = 0; o < bytes; o += sizeof(buf)) {
        const uint32_t n = (uint32_t)((bytes - o < sizeof(buf) ? bytes - o : sizeof(buf)) / 4);
        if (!vram_read(byteOff + o, n, buf))
            return false;
        for (uint32_t i = 0; i < n; i++)
            if (buf[i])
                return false;
    }
    return true;
}

static void hdp_flush(void) {
    if (hdpFlushDword)
        write_reg(hdpFlushDword, 0);
}

static uint32_t dpg_internal_offset(uint32_t seg1Offset) {
    const uint32_t byteAddr = ((phx_vcn40::kSeg1 + seg1Offset) << 2) & 0xFFFFFu;
    static const uint32_t kVidSoc = 0x1fb00u;
    static const uint32_t kAonSoc = 0x1f800u;
    if (byteAddr >= kVidSoc && byteAddr < kVidSoc + 0x2600u)
        return (byteAddr - kVidSoc) >> 2;
    if (byteAddr >= kAonSoc && byteAddr < kAonSoc + 0x600u)
        return ((byteAddr - kAonSoc) + 0x30000u) >> 2;
    die("dpg_internal_offset: register 0x%04x (byte 0x%x) outside VCN VID/AON range",
        phx_vcn40::kSeg1 + seg1Offset, byteAddr);
    return 0;
}

// ---- the VCN's windows -------------------------------------------------------------------------

static const uint64_t kStackOff = VCN_WINDOWS_OFFSET;
static const uint64_t kContextOff = kStackOff + phx_vcn40::kStackBytes;
static const uint64_t kFwSharedOff = kContextOff + phx_vcn40::kContextBytes;
static const uint64_t kRingOff = kFwSharedOff + phx_vcn40::kFwSharedBytes;
static const uint64_t kWindowsBytes = VCN_RING_DW * 4 + phx_vcn40::kStackBytes + phx_vcn40::kContextBytes +
                                      phx_vcn40::kFwSharedBytes;

// `base` is the GPU's FB location in MC space (phx-fb-mc-base): the plan is the same offline and live, only the
// base differs.
static phx_vcn40::BootInput bootInput(uint64_t base, uint64_t fwAddr, uint32_t fwBytes) {
    phx_vcn40::BootInput in{};
    in.vramBase = base;
    in.vramSize = 4ull << 30;                     // this GPU's UMA carve-out (phx-fb-size)
    in.fwTmrMc = fwAddr;
    in.stackMc = base + kStackOff;
    in.contextMc = base + kContextOff;
    in.fwSharedMc = base + kFwSharedOff;
    in.ringMc = base + kRingOff;
    in.ringDw = VCN_RING_DW;
    in.fwBytes = fwBytes;
    in.gbAddrConfig = 0x242;                      // Phoenix GB_ADDR_CONFIG (docs/stage3-acceleration-plan.md, step D)
    return in;
}

// ---- running a plan ------------------------------------------------------------------------------

static bool wait_reg(uint32_t reg, uint32_t mask, uint32_t expected, uint32_t timeoutUs, uint32_t *last) {
    for (uint32_t waited = 0;; waited += 100) {
        const uint32_t v = read_reg(reg);
        if ((v & mask) == expected) {
            *last = v;
            return true;
        }
        if (waited >= timeoutUs) {
            *last = v;
            return false;
        }
        usleep(100);
    }
}

// Runs a plan step by step. Every write is checked against its read-back: the bits the step means to set are set,
// the bits it means to clear are clear, and no other bit moved. Stops at the first step that fails.
// Returns false with *failedAt = the step and *lastValue = what the register last read.
static bool run_plan(const phx_vcn40::BootPlan &plan, uint32_t *failedAt, uint32_t *lastValue) {
    for (uint32_t i = 0; i < plan.count; i++) {
        const phx_vcn40::Step &s = plan.steps[i];
        const uint32_t r = s.reg;   // plan registers are absolute (kSeg1 + offset) already
        const uint32_t before = (s.op == phx_vcn40::Op::Rmw) ? read_reg(r) : 0;
        uint32_t back = 0;
        bool ok = true;
        switch (s.op) {
        case phx_vcn40::Op::Write:
            back = write_reg(r, s.a);
            ok = back == s.a;
            break;
        case phx_vcn40::Op::Rmw: {
            const uint32_t target = (before & ~s.a) | s.b;
            back = write_reg(r, target);
            ok = (back & s.b) == s.b && (back & (s.a & ~s.b)) == 0;
            break;
        }
        case phx_vcn40::Op::Clear:
            back = write_reg(r, 0);
            ok = back == 0;
            break;
        case phx_vcn40::Op::Poll:
        case phx_vcn40::Op::Stall:
        case phx_vcn40::Op::WaitAll: {
            const uint32_t expected = s.op == phx_vcn40::Op::WaitAll ? s.a : s.b;
            ok = wait_reg(r, s.a, expected, s.timeoutUs, &back);
            break;
        }
        }
        if (!ok) {
            *failedAt = i;
            *lastValue = back;
            return false;
        }
    }
    return true;
}

static void print_step(uint32_t i, const phx_vcn40::Step &s) {
    const char *op = s.op == phx_vcn40::Op::Write ? "write  " : s.op == phx_vcn40::Op::Rmw ? "rmw    " :
                     s.op == phx_vcn40::Op::Poll ? "poll   " : s.op == phx_vcn40::Op::Stall ? "stall  " :
                     s.op == phx_vcn40::Op::WaitAll ? "waitall" : "clear  ";
    printf("%2u %s 0x%04x a=0x%08x b=0x%08x t=%u\n", i, op, s.reg, s.a, s.b, s.timeoutUs);
}

static void print_reg(const char *name, uint32_t offset) {
    printf("%-20s 0x%04x: 0x%08x\n", name, phx_vcn40::kSeg1 + offset, read_reg(phx_vcn40::kSeg1 + offset));
}

// Registers outside the VCN that answer on a healthy chip (the SMUIO GOLDEN_TSC counts, the SMU response register
// holds the last reply, GRBM_STATUS reads 0xa800302c on this Mac). A VCN register block that reads all-ones means
// nothing on its own: the same read through the same path has to come back sane somewhere else.
static void print_raw(const char *name, uint32_t reg) {
    printf("%-20s 0x%05x: 0x%08x\n", name, reg, read_reg(reg));
}

static void print_control_registers(void) {
    print_raw("GC readback reg", 0x0DE3);   // the register the kext reads back as a barrier (not GRBM_STATUS)
    print_raw("GRBM_STATUS", 0x2004);       // GC 11.0.1 segment 0 (0x1260) + 0x0da4
    print_raw("GOLDEN_TSC_LO", 0x16a2e);
    print_raw("GOLDEN_TSC_HI", 0x16a2d);
    print_raw("SMU_RESP_REG", 0x1629A);
    print_raw("SMU_MSG_REG", 0x16282);
}

// The only SMU messages this tool sends: PowerUpVcn / PowerDownVcn. Returns the SMU's reply, 0 when none arrived.
// A refusal by the kext itself (NotPermitted: the allow-list does not name the message) is reported separately, so an
// older kext is not mistaken for a silent SMU.
static uint32_t vcn_smu(bool up) {
    uint64_t in[2] = {up ? kSmuPowerUpVcn : kSmuPowerDownVcn, 0}, out[2] = {0, 0};
    uint32_t n = 2;
    kern_return_t kr = IOConnectCallScalarMethod(conn, SEL_DBG_SMU, in, 2, out, &n);
    if (kr == kIOReturnNotPermitted)
        fprintf(stderr,
                "vcnboot: PhxBringup refused the VCN power message (NotPermitted): this PhxBringup's debug SMU allow-list "
                "does not name it; update the kext to one that does.\n");
    else if (kr == kIOReturnTimeout)
        fprintf(stderr, "vcnboot: the SMU did not answer the VCN power message\n");
    else if (kr)
        fprintf(stderr, "vcnboot: SMU mailbox call failed: 0x%08x\n", kr);
    if (kr || n != 2)
        return 0;
    return (uint32_t)out[0];
}

// UVD_POWER_STATUS as the VCN's own "is the block there" probe: it read 0x101 on this APU under Linux before any
// other VCN access, and 0xffffffff on this Mac while the block was still gated (2026-11-28).
static bool vcn_domain_answers(uint32_t *powerStatus) {
    const uint32_t v = read_reg(phx_vcn40::kSeg1 + 0x0002);
    if (powerStatus)
        *powerStatus = v;
    return v != 0xFFFFFFFFu;
}

static void print_vcn_power_registers(void) {
    print_reg("UVD_PGFSM_CONFIG", 0x0000);
    print_reg("UVD_PGFSM_STATUS", 0x0001);
    print_raw("VCN seg0 +0", phx_vcn40::kSeg0);
    print_raw("VCN seg0 +1", phx_vcn40::kSeg0 + 1);
    print_reg("UVD_POWER_STATUS", 0x0002);
    print_reg("UVD_JPEG_POWER_STATUS", 0x0003);
    print_reg("UVD_STATUS", phx_vcn40::kUvdStatus);
}

static int cmd_power(bool up) {
    open_kext();
    uint32_t before = 0;
    const bool answeredBefore = vcn_domain_answers(&before);
    printf("UVD_POWER_STATUS before: 0x%08x (%s)\n", before, answeredBefore ? "the VCN answers" : "all ones: gated");
    const uint32_t resp = vcn_smu(up);
    printf("SMU %sVcn -> reply 0x%x\n", up ? "PowerUp" : "PowerDown", resp);
    if (resp != kSmuOk) {
        printf("%s FAILED: the SMU did not acknowledge (expected 0x%x)\n", up ? "powerup" : "powerdown", kSmuOk);
        return 5;
    }
    // The block takes a moment to leave its gated state; Linux simply proceeds, so poll briefly, read-only.
    uint32_t after = 0;
    bool answered = false;
    for (uint32_t waited = 0;; waited += 1000) {
        answered = vcn_domain_answers(&after);
        if (answered || waited >= 100000)
            break;
        usleep(1000);
    }
    print_vcn_power_registers();
    if (up && !answered) {
        printf("powerup FAILED: UVD_POWER_STATUS still reads 0x%08x after 100 ms\n", after);
        return 6;
    }
    printf("%s: UVD_POWER_STATUS 0x%08x -> 0x%08x\n", up ? "powerup" : "powerdown", before, after);
    return 0;
}

// ---- commands ------------------------------------------------------------------------------------

static int cmd_plan(void) {
    const uint64_t base = 0x8000000000ull;   // this GPU's FB location (phx-fb-mc-base); 'status' prints the live one
    phx_vcn40::BootPlan plan;
    const phx_vcn40::BootInput in = bootInput(base, base + 0x8000000, 403600);   // the TMR start; vcn_4_0_2.bin payload (0x62890)
    if (!phx_vcn40::buildBootPlan(in, plan))
        die("the start plan does not validate offline");
    printf("fw_cache_bytes 0x%x\n", plan.fwCacheBytes);
    for (uint32_t i = 0; i < plan.count; i++)
        print_step(i, plan.steps[i]);
    return 0;
}

static int cmd_status(void) {
    open_kext();
    printf("vram mc base 0x%llx size 0x%llx aperture 0x%llx\n", (unsigned long long)fbMcBase, (unsigned long long)fbSize,
           (unsigned long long)fbAperture);
    print_control_registers();
    print_vcn_power_registers();
    printf("VCN domain: %s\n", vcn_domain_answers(NULL) ? "answers (powered)" :
           "reads all ones (power-gated: run 'vcnboot powerup')");
    print_reg("UVD_VCPU_CNTL", phx_vcn40::kUvdVcpuCntl);
    print_reg("UVD_MASTINT_EN", phx_vcn40::kUvdMastintEn);
    print_reg("UVD_LMI_STATUS", phx_vcn40::kUvdLmiStatus);
    print_reg("UVD_RB_BASE_LO", phx_vcn40::kUvdRbBaseLo);
    print_reg("UVD_RB_SIZE", phx_vcn40::kUvdRbSize);
    print_reg("UVD_RB_RPTR", phx_vcn40::kUvdRbRptr);
    print_reg("UVD_RB_WPTR", phx_vcn40::kUvdRbWptr);
    print_reg("VCN_RB_ENABLE", phx_vcn40::kVcnRbEnable);
    return 0;
}

// Reads the whole file; *data must be freed by the caller.
static bool read_file(const char *path, uint8_t **data, size_t *size) {
    FILE *f = fopen(path, "rb");
    struct stat st;
    if (!f || fstat(fileno(f), &st) != 0 || st.st_size <= 0 || st.st_size > 64 << 20) {
        if (f)
            fclose(f);
        return false;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)st.st_size);
    const size_t got = buf ? fread(buf, 1, (size_t)st.st_size, f) : 0;
    fclose(f);
    if (!buf || got != (size_t)st.st_size) {
        free(buf);
        return false;
    }
    *data = buf;
    *size = got;
    return true;
}

// CRC-32 (IEEE, as the firmware headers' crc32 field), over [data, data + size).
static uint32_t crc32(const uint8_t *data, size_t size) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; i++) {
        c ^= data[i];
        for (int b = 0; b < 8; b++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static int cmd_load(const char *path) {
    uint8_t *data = NULL;
    size_t size = 0;
    if (!read_file(path, &data, &size))
        die("cannot read %s", path);
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    // The same checks the kext-side parser applies: the exact file name and IP 4.0.2, a valid payload range.
    const rdna3::VcnFirmwareProfile profile{{4, 0, 2}, "vcn_4_0_2.bin"};
    rdna3::VcnFirmwareImage image{};
    if (!rdna3::vcn_firmware_image_parse(base, data, size, profile, image))
        die("%s is not the VCN 4.0.2 firmware this tool loads (vcn_4_0_2.bin)", path);
    const uint32_t fileCrc = data[28] | data[29] << 8 | data[30] << 16 | (uint32_t)data[31] << 24;
    const uint32_t crc = crc32(data + image.payload_offset, image.payload_size);
    printf("firmware %s version 0x%08x payload %u bytes at 0x%x header_crc32 0x%08x computed_crc32 0x%08x\n", path,
           image.version, image.payload_size, image.payload_offset, fileCrc, crc);
    if (image.payload_size > phx_vcn40::kMaxFwBytes - VCN_FW_SLOT)
        die("payload of %u bytes does not fit fw_buf slot 0x%x", image.payload_size, VCN_FW_SLOT);
    open_kext();
    // The PSP ring must exist (bringup5.sh creates it); LOAD_IP_FW is the same call the GFX firmware went through.
    uint32_t staged = 0;
    while (staged < image.payload_size) {
        const uint32_t chunk = image.payload_size - staged > 4096 ? 4096 : image.payload_size - staged;
        uint64_t in[1] = {VCN_FW_SLOT + staged};
        kern_return_t kr = IOConnectCallMethod(conn, SEL_DBG_FW_STAGE, in, 1, data + image.payload_offset + staged, chunk,
                                               NULL, NULL, NULL, NULL);
        if (kr)
            die("stage at fw_buf+0x%x: 0x%08x", VCN_FW_SLOT + staged, kr);
        staged += chunk;
    }
    uint64_t lin[3] = {phx_vcn40::kPspFwTypeVcn, VCN_FW_SLOT, staged}, out[4] = {0, 0, 0, 0};
    uint32_t n = 4;
    kern_return_t kr = IOConnectCallScalarMethod(conn, SEL_DBG_PSP_LOADIPFW, lin, 3, out, &n);
    free(data);
    if (kr)
        die("LOAD_IP_FW (VCN): 0x%08x", kr);
    printf("loadfw fwtype %u size %u -> status 0x%08x  %llu us  fw_addr 0x%08x%08x\n", phx_vcn40::kPspFwTypeVcn, staged,
           (uint32_t)out[0], (unsigned long long)out[1], (uint32_t)out[3], (uint32_t)out[2]);
    if (out[0] != 0 || !(out[2] | out[3]))
        fprintf(stderr, "vcnboot: the PSP did not place the firmware (status 0x%08x)\n", (uint32_t)out[0]);
    return (out[0] == 0 && (out[2] | out[3])) ? 0 : 2;
}

static void disable_static_power_gating(void) {
    // Linux vcn_v4_0_disable_static_power_gating() non-PG path (VCN 4.0.2 inst 0):
    // power up all 14 VCN tiles (skipping bits 22..23 UVDJ), wait for PGFSM status == 0,
    // then clear UVD_POWER_STATUS[8,1:0] (~0x103).
    static const uint32_t kPgfsmConfig = phx_vcn40::kSeg1 + 0x0000;
    static const uint32_t kPgfsmStatus = phx_vcn40::kSeg1 + 0x0001;
    static const uint32_t kPowerStatus = phx_vcn40::kSeg1 + 0x0002;
    static const uint32_t kAllTilesOn = 0x15155555u;
    static const uint32_t kPgfsmMask = 0x3F3FFFFFu;
    const uint32_t stBefore = read_reg(kPgfsmStatus);
    if ((stBefore & kPgfsmMask) != 0) {
        printf("pgfsm: powering up VCN tiles (UVD_PGFSM_STATUS=0x%08x)\n", stBefore);
        write_reg(kPgfsmConfig, kAllTilesOn);
        uint32_t st = stBefore;
        for (uint32_t waited = 0; waited <= 200000; waited += 100) {
            st = read_reg(kPgfsmStatus);
            if ((st & kPgfsmMask) == 0)
                break;
            usleep(100);
        }
        if ((st & kPgfsmMask) != 0)
            die("PGFSM power-up timed out (UVD_PGFSM_STATUS=0x%08x)", st);
        printf("pgfsm: tiles powered up (UVD_PGFSM_STATUS=0x%08x)\n", st);
    }
    const uint32_t pwr = read_reg(kPowerStatus);
    write_reg(kPowerStatus, pwr & ~0x103u);
    printf("pgfsm: UVD_POWER_STATUS 0x%08x -> 0x%08x\n", pwr, read_reg(kPowerStatus));
}

static int cmd_boot(uint64_t fwAddr, uint32_t fwBytes, bool zeroWindows) {
    open_kext();
    if (kStackOff + kWindowsBytes > fbAperture)
        die("the CPU aperture (0x%llx) does not cover the VCN windows at +0x%llx", (unsigned long long)fbAperture,
            (unsigned long long)kStackOff);
    // Every step of the start plan is checked against its read-back, and nothing can be read back from a gated block.
    if (!vcn_domain_answers(NULL))
        die("the VCN registers read all ones (power-gated): run 'vcnboot powerup' first");
    disable_static_power_gating();
    const uint32_t statusNow = read_reg(phx_vcn40::kSeg1 + phx_vcn40::kUvdStatus);
    if (statusNow != 0xdeadbeefu && (statusNow & phx_vcn40::kStatusVcpuBooted))
        die("the VCPU already reports up (UVD_STATUS=0x%08x): run 'vcnboot stop' first", statusNow);
    if (zeroWindows) {
        for (uint64_t o = 0; o < kWindowsBytes; o += 4)
            vram_write32(kStackOff + o, 0);
    }
    // Nothing else is known to use this region; that is checked here rather than assumed.
    for (uint64_t o = 0; o < kWindowsBytes; o += 4096)
        if (!vram_is_zero(kStackOff + o, 4096))
            die("VRAM +0x%llx is in use (does not read zero): not overwriting it (pass --zero-windows to clear cold DRAM)",
                (unsigned long long)(kStackOff + o));
    const phx_vcn40::BootInput in = bootInput(fbMcBase, fwAddr, fwBytes);
    phx_vcn40::BootPlan plan;
    if (!phx_vcn40::buildBootPlan(in, plan))
        die("the start plan does not validate for this firmware address and this VRAM");
    // The shared structure, matching Linux vcn_v4_0_fw_shared_init() for VCN 4.0.2 APU:
    // UNIFIED_QUEUE (1<<2) | DRM_KEY_INJECT (1<<4) | SMU_DPM_INTERFACE_FLAG (1<<11),
    // sq.is_enabled = 1 (+16), smu_dpm_interface.smu_interface_type = APU (1, +120),
    // drm_key_wa.method = ASD_HANDSHAKING (2, +124).
    const uint32_t sharedFlags = (1u << 2) | (1u << 4) | (1u << 11);
    vram_write32(kFwSharedOff, sharedFlags);
    vram_write32(kFwSharedOff + 16, 1u);
    vram_write32(kFwSharedOff + 120, 1u);
    vram_write32(kFwSharedOff + 124, 2u);
    uint32_t readBack[2];
    if (!vram_read(kFwSharedOff, 2, readBack) || readBack[0] != sharedFlags || readBack[1] != 0)
        die("the shared page does not read back what was written");
    if (!vram_read(kFwSharedOff + 16, 1, readBack) || readBack[0] != 1)
        die("the shared page does not read back what was written");
    printf("windows stack +0x%llx context +0x%llx shared +0x%llx ring +0x%llx (%u dwords)\n", (unsigned long long)kStackOff,
           (unsigned long long)kContextOff, (unsigned long long)kFwSharedOff, (unsigned long long)kRingOff, VCN_RING_DW);
    uint32_t failedAt = 0, last = 0;
    if (!run_plan(plan, &failedAt, &last)) {
        printf("start plan stopped at step %u of %u (register 0x%04x reads 0x%08x):\n", failedAt, plan.count,
               plan.steps[failedAt].reg, last);
        print_step(failedAt, plan.steps[failedAt]);
        print_reg("UVD_STATUS", phx_vcn40::kUvdStatus);
        print_vcn_power_registers();
        return 3;
    }
    // VCN 4.0.2 unified queue uses VCN_RB_ENABLE__RB1_EN (bit 2 = 0x4) + FW_QUEUE_RING_RESET handshake.
    const uint32_t rbEnReg = phx_vcn40::kSeg1 + phx_vcn40::kVcnRbEnable;
    const uint32_t rptrReg = phx_vcn40::kSeg1 + phx_vcn40::kUvdRbRptr;
    const uint32_t wptrReg = phx_vcn40::kSeg1 + phx_vcn40::kUvdRbWptr;
    const uint32_t rbEnCur = read_reg(rbEnReg);
    write_reg(rbEnReg, rbEnCur & ~0x4u);
    vram_write32(kFwSharedOff + 16, 1u | (1u << 8));   // sq.is_enabled=1, sq.queue_mode=FW_QUEUE_RING_RESET
    write_reg(rptrReg, 0);
    write_reg(wptrReg, 0);
    write_reg(wptrReg, read_reg(rptrReg));
    write_reg(rbEnReg, rbEnCur | 0x4u);
    vram_write32(kFwSharedOff + 16, 1u);               // clear FW_QUEUE_RING_RESET
    printf("start plan complete: VCPU up, ring enabled\n");
    print_reg("UVD_STATUS", phx_vcn40::kUvdStatus);
    print_reg("VCN_RB_ENABLE", phx_vcn40::kVcnRbEnable);
    print_reg("UVD_RB_RPTR", phx_vcn40::kUvdRbRptr);
    print_reg("UVD_RB_WPTR", phx_vcn40::kUvdRbWptr);
    return 0;
}

static int cmd_boot_dpg(bool zeroWindows) {
    open_kext();
    if (kStackOff + kWindowsBytes > fbAperture)
        die("the CPU aperture (0x%llx) does not cover the VCN windows at +0x%llx", (unsigned long long)fbAperture,
            (unsigned long long)kStackOff);
    if (!vcn_domain_answers(NULL))
        die("the VCN registers read all ones (power-gated): run 'vcnboot powerup' first");
    if (zeroWindows) {
        for (uint64_t o = 0; o < kWindowsBytes; o += 4)
            vram_write32(kStackOff + o, 0);
        hdp_flush();
    }
    for (uint64_t o = 0; o < kWindowsBytes; o += 4096)
        if (!vram_is_zero(kStackOff + o, 4096))
            die("VRAM +0x%llx is in use (does not read zero): pass --zero-windows to clear cold DRAM",
                (unsigned long long)(kStackOff + o));

    // Linux vcn_v4_0_fw_shared_init() for VCN 4.0.2 APU.
    const uint32_t sharedFlags = (1u << 2) | (1u << 4) | (1u << 11);
    vram_write32(kFwSharedOff, sharedFlags);
    vram_write32(kFwSharedOff + 16, 1u);   // sq.is_enabled = 1
    vram_write32(kFwSharedOff + 120, 1u);  // smu_interface_type = APU
    vram_write32(kFwSharedOff + 124, 2u);  // drm_key_wa.method = ASD_HANDSHAKING
    hdp_flush();

    // Linux vcn_v4_0_start_dpg_mode(adev, 0, indirect = true):
    const uint32_t pwrReg = phx_vcn40::kSeg1 + 0x0002;
    uint32_t pwr = read_reg(pwrReg);
    pwr = (pwr & ~0x3u) | 1u;
    write_reg(pwrReg, pwr);
    pwr = read_reg(pwrReg);
    pwr |= (1u << 2) | (1u << 8); // UVD_PG_MODE | UVD_PG_EN -> 0x105
    write_reg(pwrReg, pwr);
    printf("dpg: UVD_POWER_STATUS=0x%08x\n", read_reg(pwrReg));

    uint32_t sram[128];
    uint32_t nw = 0;
    auto emit = [&](uint32_t seg1Offset, uint32_t value) {
        sram[nw++] = dpg_internal_offset(seg1Offset);
        sram[nw++] = value;
    };

    // vcn_v4_0_disable_clock_gating_dpg_mode
    emit(phx_vcn40::kUvdCgcCtrl, (1u << 2) | (4u << 6));
    emit(phx_vcn40::kUvdCgcGate, 0u);
    emit(phx_vcn40::kUvdSuvdCgcGate, 1u);
    emit(phx_vcn40::kUvdSuvdCgcCtrl, 0u);

    // enable VCPU clock while holding BLK_RST
    emit(phx_vcn40::kUvdVcpuCntl, (0xFFu << 20) | phx_vcn40::kVcpuCntlClkEn | phx_vcn40::kVcpuCntlBlkRst);
    emit(phx_vcn40::kUvdMastintEn, 0u);
    emit(phx_vcn40::kUvdLmiCtrl,
         phx_vcn40::kLmiCtrlWriteCleanTimerEn | 0x00000200u | 0x00004000u |
             phx_vcn40::kLmiCtrlMaskMcUrgent | phx_vcn40::kLmiCtrlDataCoherencyEn |
             phx_vcn40::kLmiCtrlVcpuDataCoherencyEn | 8u | 0x00100000u);
    emit(phx_vcn40::kUvdMpcCntl, 2u << 3);
    emit(phx_vcn40::kUvdMpcSetMuxa0, (1u << 6) | (2u << 12) | (3u << 18) | (4u << 24));
    emit(phx_vcn40::kUvdMpcSetMuxb0, (1u << 6) | (2u << 12) | (3u << 18) | (4u << 24));
    emit(phx_vcn40::kUvdMpcSetMux, (0u << 0) | (1u << 3) | (2u << 6));

    // vcn_v4_0_mc_resume_dpg_mode(..., indirect = true):
    // PSP fills CACHE0 and CACHE1 base/offset when loading GFX_FW_TYPE_VCN0_RAM.
    emit(phx_vcn40::kUvdLmiVcpuCacheBarLo, 0u);
    emit(phx_vcn40::kUvdLmiVcpuCacheBarHi, 0u);
    emit(phx_vcn40::kUvdVcpuCacheOffset0, 0u);
    emit(phx_vcn40::kUvdVcpuCacheSize0, 0u);
    emit(phx_vcn40::kUvdLmiVcpuCache1BarLo, 0u);
    emit(phx_vcn40::kUvdLmiVcpuCache1BarHi, 0u);
    emit(phx_vcn40::kUvdVcpuCacheOffset1, 0u);
    emit(phx_vcn40::kUvdVcpuCacheSize1, phx_vcn40::kStackBytes);
    const uint64_t ctxMc = fbMcBase + kContextOff;
    emit(phx_vcn40::kUvdLmiVcpuCache2BarLo, (uint32_t)ctxMc);
    emit(phx_vcn40::kUvdLmiVcpuCache2BarHi, (uint32_t)(ctxMc >> 32));
    emit(phx_vcn40::kUvdVcpuCacheOffset2, 0u);
    emit(phx_vcn40::kUvdVcpuCacheSize2, phx_vcn40::kContextBytes);
    const uint64_t shMc = fbMcBase + kFwSharedOff;
    emit(phx_vcn40::kUvdLmiVcpuNc0BarLo, (uint32_t)shMc);
    emit(phx_vcn40::kUvdLmiVcpuNc0BarHi, (uint32_t)(shMc >> 32));
    emit(phx_vcn40::kUvdVcpuNoncacheOffset0, 0u);
    emit(phx_vcn40::kUvdVcpuNoncacheSize0, phx_vcn40::kFwSharedBytes);
    emit(phx_vcn40::kUvdGfx10AddrConfig, 0x00000242u);

    // Release VCPU BLK_RST, enable LMI UMC, enable master interrupt
    emit(phx_vcn40::kUvdVcpuCntl, (0xFFu << 20) | phx_vcn40::kVcpuCntlClkEn);
    emit(phx_vcn40::kUvdLmiCtrl2, 0x1fu << 17);
    emit(phx_vcn40::kUvdMastintEn, phx_vcn40::kMastintEnVcpuEn);

    const uint32_t sramBytes = nw * 4u;
    const uint64_t stageIn[1] = {VCN_DPG_SRAM_SLOT};
    kern_return_t kr = IOConnectCallMethod(conn, SEL_DBG_FW_STAGE, stageIn, 1, sram, sramBytes, NULL, NULL, NULL, NULL);
    if (kr != KERN_SUCCESS)
        die("FW_STAGE (VCN0_RAM) failed: 0x%08x", kr);
    const uint64_t loadIn[3] = {kPspFwTypeVcn0Ram, VCN_DPG_SRAM_SLOT, sramBytes};
    uint64_t loadOut[4] = {};
    uint32_t outCount = 4;
    kr = IOConnectCallScalarMethod(conn, SEL_DBG_PSP_LOADIPFW, loadIn, 3, loadOut, &outCount);
    if (kr != KERN_SUCCESS || outCount != 4)
        die("LOAD_IP_FW (VCN0_RAM) failed: 0x%08x", kr);
    printf("dpg: LOAD_IP_FW VCN0_RAM (%u bytes, %u pairs) -> status 0x%08x %llu us\n", sramBytes, nw / 2u,
           (uint32_t)loadOut[0], (unsigned long long)loadOut[1]);
    if (loadOut[0] != 0)
        die("PSP rejected VCN0_RAM (status 0x%08x)", (uint32_t)loadOut[0]);

    // Program unified ring (ring_enc[0], VCN_RB_ENABLE__RB1_EN = 0x4)
    const uint64_t ringMc = fbMcBase + kRingOff;
    write_reg(phx_vcn40::kSeg1 + phx_vcn40::kUvdRbBaseLo, (uint32_t)ringMc);
    write_reg(phx_vcn40::kSeg1 + phx_vcn40::kUvdRbBaseHi, (uint32_t)(ringMc >> 32));
    write_reg(phx_vcn40::kSeg1 + phx_vcn40::kUvdRbSize, VCN_RING_DW);

    const uint32_t rbEnReg = phx_vcn40::kSeg1 + phx_vcn40::kVcnRbEnable;
    const uint32_t rptrReg = phx_vcn40::kSeg1 + phx_vcn40::kUvdRbRptr;
    const uint32_t wptrReg = phx_vcn40::kSeg1 + phx_vcn40::kUvdRbWptr;
    write_reg(rbEnReg, read_reg(rbEnReg) & ~0x4u);
    vram_write32(kFwSharedOff + 16, 1u | (1u << 8)); // FW_QUEUE_RING_RESET
    hdp_flush();
    write_reg(rptrReg, 0);
    write_reg(wptrReg, 0);
    write_reg(wptrReg, read_reg(rptrReg));
    write_reg(rbEnReg, read_reg(rbEnReg) | 0x4u);
    vram_write32(kFwSharedOff + 16, 1u); // clear FW_QUEUE_RING_RESET
    hdp_flush();

    printf("dpg boot complete: unified ring armed\n");
    print_reg("UVD_POWER_STATUS", 0x0002);
    print_reg("UVD_STATUS", phx_vcn40::kUvdStatus);
    print_reg("VCN_RB_ENABLE", phx_vcn40::kVcnRbEnable);
    print_reg("UVD_RB_BASE_LO", phx_vcn40::kUvdRbBaseLo);
    print_reg("UVD_RB_BASE_HI", phx_vcn40::kUvdRbBaseHi);
    print_reg("UVD_RB_SIZE", phx_vcn40::kUvdRbSize);
    print_reg("UVD_RB_RPTR", phx_vcn40::kUvdRbRptr);
    print_reg("UVD_RB_WPTR", phx_vcn40::kUvdRbWptr);
    return 0;
}

static int cmd_ringtest(void) {
    open_kext();
    const uint32_t rptrReg = phx_vcn40::kSeg1 + phx_vcn40::kUvdRbRptr, wptrReg = phx_vcn40::kSeg1 + phx_vcn40::kUvdRbWptr;
    const uint32_t pwr = read_reg(phx_vcn40::kSeg1 + 0x0002);
    const bool dpgMode = (pwr & (1u << 2)) != 0;
    if (!dpgMode && !(read_reg(phx_vcn40::kSeg1 + phx_vcn40::kUvdStatus) & phx_vcn40::kStatusVcpuBooted))
        die("the VCPU is not up: run 'vcnboot boot' first");
    if (!(read_reg(phx_vcn40::kSeg1 + phx_vcn40::kVcnRbEnable) & (phx_vcn40::kRbEnableRbEn | 0x4u)))
        die("the ring is not enabled");
    const uint32_t rptr = read_reg(rptrReg), wptr = read_reg(wptrReg);
    if (rptr != wptr)
        die("the ring is not idle (rptr %u, wptr %u)", rptr, wptr);
    // amdgpu_vcn_enc_ring_test_ring: one END, commit, and the read pointer must move. A frame is padded to 64 dwords.
    for (uint32_t i = 0; i < 64; i++)
        vram_write32(kRingOff + ((wptr + i) % VCN_RING_DW) * 4, i == 0 ? 0x1u : 0x0u);   // VCN_ENC_CMD_END, then NO_OP
    hdp_flush();
    const uint32_t target = (wptr + 64) % VCN_RING_DW;
    write_reg(wptrReg, target);
    uint32_t v = 0;
    if (!wait_reg(rptrReg, 0xFFFFFFFFu, target, 1000000, &v)) {
        printf("ringtest FAILED: rptr 0x%08x after 1 s (expected %u), UVD_STATUS 0x%08x\n", v, target,
               read_reg(phx_vcn40::kSeg1 + phx_vcn40::kUvdStatus));
        return 4;
    }
    printf("ringtest passed: rptr %u -> %u\n", rptr, v);
    return 0;
}

static int cmd_stop(void) {
    open_kext();
    phx_vcn40::BootPlan plan;
    if (!phx_vcn40::buildStopPlan(plan))
        die("the stop plan does not validate offline");
    // Linux sets FW_QUEUE_DPG_HOLD_OFF in the shared structure first (VRAM, not a register).
    uint32_t sq = 0;
    if (!vram_read(kFwSharedOff + 16, 1, &sq))
        die("cannot read the shared page at +0x%llx", (unsigned long long)kFwSharedOff);
    vram_write32(kFwSharedOff + 16, sq | 2u);
    uint32_t failedAt = 0, last = 0;
    if (!run_plan(plan, &failedAt, &last)) {
        printf("stop plan stopped at step %u of %u (register 0x%04x reads 0x%08x)\n", failedAt, plan.count,
               plan.steps[failedAt].reg, last);
        print_step(failedAt, plan.steps[failedAt]);
        return 3;
    }
    printf("stop plan complete\n");
    print_reg("UVD_STATUS", phx_vcn40::kUvdStatus);
    return 0;
}

// Read-only: dwords of VRAM at a byte offset, to see where the PSP actually put a firmware image.
static int cmd_peek(const char *offArg, const char *countArg) {
    char *end = NULL;
    const unsigned long long off = strtoull(offArg, &end, 0);
    if (!end || *end || (off & 3))
        die("peek: <vram_byte_offset> must be a dword-aligned byte offset");
    const uint32_t count = countArg ? (uint32_t)strtoul(countArg, NULL, 0) : 16;
    if (count < 1 || count > 256)
        die("peek: the dword count is 1..256");
    open_kext();
    uint32_t buf[256];
    if (!vram_read(off, count, buf))
        die("cannot read %u dwords at VRAM +0x%llx", count, off);
    for (uint32_t i = 0; i < count; i += 8) {
        printf("+0x%08llx:", (unsigned long long)(off + i * 4));
        for (uint32_t j = i; j < count && j < i + 8; j++)
            printf(" %08x", buf[j]);
        printf("\n");
    }
    return 0;
}

static int usage(void) {
    fprintf(stderr, "usage: vcnboot plan | status | peek <vram_byte_offset> [dwords] | "
                    "load <vcn_4_0_2.bin> | powerup | powerdown | boot-dpg [--zero-windows] | "
                    "boot [--zero-windows] <fw_addr> <payload_bytes> | ringtest | stop\n");
    return 2;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "plan"))
        return cmd_plan();
    if (argc == 2 && !strcmp(argv[1], "status"))
        return cmd_status();
    if (argc == 2 && !strcmp(argv[1], "powerup"))
        return cmd_power(true);
    if (argc == 2 && !strcmp(argv[1], "powerdown"))
        return cmd_power(false);
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "peek"))
        return cmd_peek(argv[2], argc == 4 ? argv[3] : NULL);
    if (argc == 2 && !strcmp(argv[1], "ringtest"))
        return cmd_ringtest();
    if (argc == 2 && !strcmp(argv[1], "stop"))
        return cmd_stop();
    if (argc == 3 && !strcmp(argv[1], "load"))
        return cmd_load(argv[2]);
    if ((argc == 2 || (argc == 3 && !strcmp(argv[2], "--zero-windows"))) && !strcmp(argv[1], "boot-dpg"))
        return cmd_boot_dpg(argc == 3);
    if ((argc == 4 || (argc == 5 && !strcmp(argv[2], "--zero-windows"))) && !strcmp(argv[1], "boot")) {
        // <fw_addr>: the MC address LOAD_IP_FW answered with; <payload_bytes>: the size it printed.
        const bool zeroWindows = (argc == 5);
        const char *addrArg = zeroWindows ? argv[3] : argv[2];
        const char *bytesArg = zeroWindows ? argv[4] : argv[3];
        char *end = NULL, *end2 = NULL;
        const unsigned long long fwAddr = strtoull(addrArg, &end, 0);
        const unsigned long long fwBytes = strtoull(bytesArg, &end2, 0);
        if (addrArg[0] == '\0' || !end || *end || bytesArg[0] == '\0' || !end2 || *end2)
            return usage();
        // VRAM on this GPU lives at 0x8000000000 and above; the firmware is some MiB, never 4 GiB.
        if (fwAddr < 0x8000000000ull || fwAddr > 0xFFFFFFFFFFull || !fwBytes || fwBytes > (64ull << 20))
            return usage();
        return cmd_boot(fwAddr, (uint32_t)fwBytes, zeroWindows);
    }
    return usage();
}
