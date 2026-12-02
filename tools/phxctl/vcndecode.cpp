//
//  vcndecode.cpp — dual-mode (simulated + live PhxBringup) VCN 4.0.2 hardware decode tool.
//
//  Modes:
//    --dry-run       Pure CPU simulation over an in-memory VCN 4.0.2 VRAM/MMIO backend (default).
//                    Does not open IOKit, needs no root, touches no live register or VRAM.
//    --probe-live    Read-only PhxBringup probe: verifies IOKit geometry, phx-debug, HDP flush
//                    register, VCN power/boot/ring status, and checks whether the decode VRAM
//                    arena reads zero. Writes nothing to registers or VRAM.
//    --live          Submits decoded pictures to the live VCN 4.0.2 unified ring brought up by
//                    `vcnboot` (requires root, phxdebug=1, powered & booted VCN, enabled idle
//                    ring, and an all-zero VRAM arena). Uses only PhxBringup's existing debug
//                    selectors: HELLO (0), READREGS (2), VRAM_READ (102), WRITE_REG (108),
//                    VRAM_WRITE (109). Adopts no queue, rings no doorbell, touches no SMU/PSP.
//
//  Input & Output:
//    --codec h264|hevc         Codec selection (default: h264)
//    --selftest                Use built-in synthetic H.264 (320x240) or HEVC Main10 (320x256->240)
//                              Annex-B stream (default when --input is omitted)
//    --input <path>            Raw Annex-B (.h264/.264/.h265/.265/.hevc) bitstream file
//    --out-yuv <path>          Write cropped NV12 or P010 output frames (read back from VRAM)
//    --nv12                    Force 10-to-8 NV12 dithering for 10-bit HEVC instead of P010
//    --low-latency             Disable display reorder buffering
//    --timeout-ms <ms>         Per-IB fence wait timeout in ms (default: 2000)
//    --arena-off <hex>         Decode VRAM arena byte offset (default: 0x0C500000)
//    --arena-mb <n>            Decode VRAM arena size in MiB (default: 32; max 56 in BAR0)
//    --no-signature            Omit VCN 4.0 unified-queue IB signature header (on by default)
//    --skip-zero-check         Skip live arena all-zero pre-check (live mode only; opt-in)
//    --max-frames <n>          Stop reading back / dumping after N output frames (0 = all)
//
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#endif

#include "amd/phx_vcn40.h"
#include "amd/phx_vcn_msg.h"
#include "phxbringup/PhxVcnQueue.h"
#include "vcn/phx_bitstream.h"
#include "vcn/phx_vcn_ring_transport.h"
#include "vcn/phx_vcn_vram_device.h"
#include "vcn/phx_video_decoder.h"

namespace {

using namespace phx_vcn;
using namespace phx_vcn_msg;

// Matches tools/phxctl/vcnboot.cpp's VCN window layout inside BAR0 [0x0C400000, 0x0C4A2000).
// Decode arena defaults to +0x0C500000..+0x0E500000 (32 MiB), cleanly above vcnboot's windows and
// below the 256 MiB BAR0 ceiling (+0x10000000) where the RADV/Metal UMA pool starts.
constexpr uint64_t kVcnWindowsOffset = 0x0C400000ull;
constexpr uint64_t kVcnRingOffset =
    kVcnWindowsOffset + phx_vcn40::kStackBytes + phx_vcn40::kContextBytes + phx_vcn40::kFwSharedBytes;
constexpr uint32_t kVcnRingDwords = 1024u;
constexpr uint64_t kDefaultArenaOffset = 0x0C500000ull;
constexpr uint64_t kDefaultArenaBytes = 32ull << 20;
constexpr uint64_t kSimFbMcBase = 0x8000000000ull;
constexpr uint64_t kSimBar0Bytes = 0x10000000ull;

#if defined(__APPLE__)
constexpr uint32_t kUcType = 0x4E34384Eu;
constexpr uint32_t kSelHello = 0u;
constexpr uint32_t kSelReadRegs = 2u;
constexpr uint32_t kSelDbgVramRead = 102u;
constexpr uint32_t kSelDbgWriteReg = 108u;
constexpr uint32_t kSelDbgVramWrite = 109u;
constexpr uint32_t kGcReadbackBarrierReg = 0x0DE3u;
#endif

enum class RunMode {
    DryRun,
    ProbeLive,
    Live,
};

struct Options {
    RunMode mode = RunMode::DryRun;
    Codec codec = Codec::H264;
    bool useSelfTest = true;
    std::string inputPath;
    std::string outYuvPath;
    bool preferP010 = true;
    bool lowLatency = false;
    bool prependSignature = true;
    bool skipZeroCheck = false;
    bool noReadback = false;
    bool quietFrames = false;
    uint32_t timeoutMs = 2000u;
    uint32_t maxFrames = 0u;
    uint64_t arenaOffset = kDefaultArenaOffset;
    uint64_t arenaBytes = kDefaultArenaBytes;
};

uint64_t monotonicNowMs() {
    struct timespec ts {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return static_cast<uint64_t>(ts.tv_sec) * 1000ull + static_cast<uint64_t>(ts.tv_nsec) / 1000000ull;
}

uint32_t fnv1a32(const uint8_t *data, size_t len, uint32_t seed = 2166136261u) {
    uint32_t hash = seed;
    for (size_t idx = 0; idx < len; idx++) {
        hash ^= data[idx];
        hash *= 16777619u;
    }
    return hash;
}

bool readFileAll(const std::string &path, std::vector<uint8_t> &out) {
    FILE *file = fopen(path.c_str(), "rb");
    if (!file)
        return false;
    struct stat st {};
    if (fstat(fileno(file), &st) != 0 || st.st_size <= 0 || st.st_size > (256ll << 20)) {
        fclose(file);
        return false;
    }
    out.resize(static_cast<size_t>(st.st_size));
    const size_t got = fread(out.data(), 1, out.size(), file);
    fclose(file);
    return got == out.size();
}

// ---- Built-in Annex-B self-test streams (H.264 Main 320x240 and HEVC Main10 320x256->240) ----

struct BitWriter {
    std::vector<uint8_t> bytes;
    uint8_t cur = 0;
    uint32_t bits = 0;

    void bit(uint32_t value) {
        cur = static_cast<uint8_t>((cur << 1) | (value & 1u));
        if (++bits == 8u) {
            bytes.push_back(cur);
            cur = 0;
            bits = 0;
        }
    }
    void u(uint32_t value, uint32_t width) {
        for (uint32_t idx = width; idx-- > 0;)
            bit((value >> idx) & 1u);
    }
    void ue(uint32_t value) {
        const uint32_t code = value + 1u;
        uint32_t len = 0;
        for (uint32_t tmp = code; tmp > 1u; tmp >>= 1)
            len++;
        for (uint32_t idx = 0; idx < len; idx++)
            bit(0);
        u(code, len + 1u);
    }
    void se(int32_t value) {
        const uint32_t mapped =
            (value <= 0) ? static_cast<uint32_t>(-2 * value) : static_cast<uint32_t>(2 * value - 1);
        ue(mapped);
    }
    void trailingBits() {
        bit(1);
        while (bits != 0)
            bit(0);
    }
};

std::vector<uint8_t> rbspWithEmulation(const std::vector<uint8_t> &rbsp) {
    std::vector<uint8_t> out;
    out.reserve(rbsp.size() + 8);
    uint32_t zeros = 0;
    for (uint8_t byte : rbsp) {
        if (zeros == 2 && byte <= 3) {
            out.push_back(0x03);
            zeros = 0;
        }
        out.push_back(byte);
        zeros = (byte == 0) ? (zeros + 1u) : 0u;
    }
    return out;
}

void appendAnnexB(std::vector<uint8_t> &dst, const std::vector<uint8_t> &nal) {
    dst.push_back(0x00);
    dst.push_back(0x00);
    dst.push_back(0x00);
    dst.push_back(0x01);
    dst.insert(dst.end(), nal.begin(), nal.end());
}

// 4-frame H.264 320x240 stream (IDR + P + B + P) exercising POC reordering and references.
std::vector<uint8_t> buildSelfTestH264Stream() {
    std::vector<uint8_t> stream;
    // SPS (High profile 100, level 3.1, 320x240, maxNumRefFrames=2)
    {
        BitWriter bw;
        bw.u(100, 8);
        bw.u(0, 8);
        bw.u(31, 8);
        bw.ue(0);
        bw.ue(1);
        bw.ue(0);
        bw.ue(0);
        bw.bit(0);
        bw.bit(0);
        bw.ue(0);
        bw.ue(0);
        bw.ue(0);
        bw.ue(2);
        bw.bit(0);
        bw.ue(19);
        bw.ue(14);
        bw.bit(1);
        bw.bit(1);
        bw.bit(0);
        bw.bit(0);
        bw.trailingBits();
        std::vector<uint8_t> nal = {0x67};
        const auto ebsp = rbspWithEmulation(bw.bytes);
        nal.insert(nal.end(), ebsp.begin(), ebsp.end());
        appendAnnexB(stream, nal);
    }
    // PPS
    {
        BitWriter bw;
        bw.ue(0);
        bw.ue(0);
        bw.bit(1);
        bw.bit(0);
        bw.ue(0);
        bw.ue(1);
        bw.ue(0);
        bw.bit(0);
        bw.u(0, 2);
        bw.se(0);
        bw.se(0);
        bw.se(0);
        bw.bit(1);
        bw.bit(0);
        bw.bit(0);
        bw.trailingBits();
        std::vector<uint8_t> nal = {0x68};
        const auto ebsp = rbspWithEmulation(bw.bytes);
        nal.insert(nal.end(), ebsp.begin(), ebsp.end());
        appendAnnexB(stream, nal);
    }
    auto emitSlice = [&](uint8_t nalHeader, uint32_t sliceType, uint32_t frameNum, uint32_t pocLsb, bool isIdr,
                         bool isRef) {
        BitWriter bw;
        bw.ue(0);
        bw.ue(sliceType);
        bw.ue(0);
        bw.u(frameNum, 4);
        if (isIdr)
            bw.ue(0);
        bw.u(pocLsb, 4);
        if (sliceType == 1u)
            bw.bit(1);
        if (sliceType == 0u || sliceType == 1u)
            bw.bit(0);
        if (sliceType == 0u)
            bw.bit(0);
        else if (sliceType == 1u) {
            bw.bit(0);
            bw.bit(0);
        }
        if (isIdr) {
            bw.bit(0);
            bw.bit(0);
        } else if (isRef) {
            bw.bit(0);
        }
        bw.trailingBits();
        std::vector<uint8_t> nal = {nalHeader};
        const auto ebsp = rbspWithEmulation(bw.bytes);
        nal.insert(nal.end(), ebsp.begin(), ebsp.end());
        appendAnnexB(stream, nal);
    };
    // Decode order: IDR(poc=0), P(poc=4), B(poc=2, non-ref), P(poc=6)
    emitSlice(0x65, 2, 0, 0, true, true);
    emitSlice(0x41, 0, 1, 4, false, true);
    emitSlice(0x01, 1, 2, 2, false, false);
    emitSlice(0x41, 0, 2, 6, false, true);
    return stream;
}

// 4-frame HEVC Main10 320x256 (cropped to 320x240) stream (IDR + P + B + P).
std::vector<uint8_t> buildSelfTestHevcStream() {
    std::vector<uint8_t> stream;
    auto emitHevc = [&](uint8_t nalType, const std::vector<uint8_t> &rbsp) {
        std::vector<uint8_t> nal;
        nal.push_back(static_cast<uint8_t>((nalType & 0x3fu) << 1));
        nal.push_back(0x01);
        const auto ebsp = rbspWithEmulation(rbsp);
        nal.insert(nal.end(), ebsp.begin(), ebsp.end());
        appendAnnexB(stream, nal);
    };
    // VPS
    {
        BitWriter bw;
        bw.u(0, 4);
        bw.bit(1);
        bw.bit(1);
        bw.u(0, 6);
        bw.u(0, 3);
        bw.bit(1);
        bw.u(0xffffu, 16);
        bw.u(0, 2);
        bw.bit(0);
        bw.u(2, 5);
        bw.u(0x60000000u, 32);
        bw.u(0, 32);
        bw.u(0, 16);
        bw.u(93, 8);
        bw.bit(0);
        bw.ue(2);
        bw.ue(1);
        bw.ue(0);
        bw.u(0, 6);
        bw.ue(0);
        bw.bit(0);
        bw.bit(0);
        bw.trailingBits();
        emitHevc(32, bw.bytes);
    }
    // SPS (Main10, 320x256 cropped to 320x240, 2 short-term RPS entries)
    {
        BitWriter bw;
        bw.u(0, 4);
        bw.u(0, 3);
        bw.bit(1);
        bw.u(0, 2);
        bw.bit(0);
        bw.u(2, 5);
        bw.u(0x60000000u, 32);
        bw.u(0, 32);
        bw.u(0, 16);
        bw.u(93, 8);
        bw.ue(0);
        bw.ue(1);
        bw.ue(320);
        bw.ue(256);
        bw.bit(1);
        bw.ue(0);
        bw.ue(0);
        bw.ue(0);
        bw.ue(8);
        bw.ue(2);
        bw.ue(2);
        bw.ue(4);
        bw.bit(0);
        bw.ue(3);
        bw.ue(1);
        bw.ue(0);
        bw.ue(0);
        bw.ue(3);
        bw.ue(0);
        bw.ue(3);
        bw.ue(2);
        bw.ue(2);
        bw.bit(0);
        bw.bit(1);
        bw.bit(1);
        bw.bit(0);
        bw.ue(2);
        // RPS 0: P referencing poc-2
        bw.ue(1);
        bw.ue(0);
        bw.ue(1);
        bw.bit(1);
        // RPS 1: B referencing poc-1 and poc+1
        bw.bit(0);
        bw.ue(1);
        bw.ue(1);
        bw.ue(0);
        bw.bit(1);
        bw.ue(0);
        bw.bit(1);
        bw.bit(0);
        bw.bit(1);
        bw.bit(1);
        bw.bit(0);
        bw.bit(0);
        bw.trailingBits();
        emitHevc(33, bw.bytes);
    }
    // PPS
    {
        BitWriter bw;
        bw.ue(0);
        bw.ue(0);
        bw.bit(0);
        bw.bit(0);
        bw.u(0, 3);
        bw.bit(0);
        bw.bit(0);
        bw.ue(0);
        bw.ue(0);
        bw.se(0);
        bw.bit(0);
        bw.bit(0);
        bw.bit(0);
        bw.se(0);
        bw.se(0);
        bw.bit(0);
        bw.bit(0);
        bw.bit(0);
        bw.bit(0);
        bw.bit(0);
        bw.bit(1);
        bw.bit(0);
        bw.bit(0);
        bw.bit(0);
        bw.bit(0);
        bw.ue(0);
        bw.bit(0);
        bw.bit(0);
        bw.trailingBits();
        emitHevc(34, bw.bytes);
    }
    // IDR (poc=0)
    {
        BitWriter bw;
        bw.bit(1);
        bw.bit(0);
        bw.ue(0);
        bw.ue(2);
        bw.trailingBits();
        emitHevc(19, bw.bytes);
    }
    // P (poc=2, RPS 0)
    {
        BitWriter bw;
        bw.bit(1);
        bw.ue(0);
        bw.ue(1);
        bw.u(2, 8);
        bw.bit(1);
        bw.u(0, 1);
        bw.trailingBits();
        emitHevc(1, bw.bytes);
    }
    // B (poc=1, RPS 1)
    {
        BitWriter bw;
        bw.bit(1);
        bw.ue(0);
        bw.ue(0);
        bw.u(1, 8);
        bw.bit(1);
        bw.u(1, 1);
        bw.trailingBits();
        emitHevc(0, bw.bytes);
    }
    // P (poc=4, RPS 0)
    {
        BitWriter bw;
        bw.bit(1);
        bw.ue(0);
        bw.ue(1);
        bw.u(4, 8);
        bw.bit(1);
        bw.u(0, 1);
        bw.trailingBits();
        emitHevc(1, bw.bytes);
    }
    return stream;
}

// ---- Pure CPU simulated VCN 4.0.2 VRAM + MMIO backend (for --dry-run) ----

class SimulatedVcnVramBackend final : public VramBackend {
public:
    SimulatedVcnVramBackend(uint64_t fbMcBase, uint64_t arenaOffset, uint64_t arenaBytes)
        : fbMcBase_(fbMcBase),
          arenaOffset_(arenaOffset),
          arenaBytes_(arenaBytes),
          ringMem_(kVcnRingDwords, 0),
          arenaMem_(static_cast<size_t>(arenaBytes / 4u), 0) {}

    int readVramDwords(uint64_t vramByteOff, uint32_t *out, uint32_t dwordCount) override {
        if ((vramByteOff & 3u) != 0 || !out || dwordCount == 0 || dwordCount > 256u)
            return -EINVAL;
        const uint64_t bytes = static_cast<uint64_t>(dwordCount) * 4u;
        if (vramByteOff >= kVcnRingOffset && vramByteOff + bytes <= kVcnRingOffset + kVcnRingDwords * 4ull) {
            const size_t base = static_cast<size_t>((vramByteOff - kVcnRingOffset) / 4u);
            memcpy(out, ringMem_.data() + base, bytes);
            return 0;
        }
        if (vramByteOff >= arenaOffset_ && vramByteOff + bytes <= arenaOffset_ + arenaBytes_) {
            const size_t base = static_cast<size_t>((vramByteOff - arenaOffset_) / 4u);
            memcpy(out, arenaMem_.data() + base, bytes);
            return 0;
        }
        return -EFAULT;
    }

    int writeVramDwords(uint64_t vramByteOff, const uint32_t *in, uint32_t dwordCount) override {
        if ((vramByteOff & 3u) != 0 || !in || dwordCount == 0 || dwordCount > 256u)
            return -EINVAL;
        const uint64_t bytes = static_cast<uint64_t>(dwordCount) * 4u;
        if (vramByteOff >= kVcnRingOffset && vramByteOff + bytes <= kVcnRingOffset + kVcnRingDwords * 4ull) {
            const size_t base = static_cast<size_t>((vramByteOff - kVcnRingOffset) / 4u);
            memcpy(ringMem_.data() + base, in, bytes);
            return 0;
        }
        if (vramByteOff >= arenaOffset_ && vramByteOff + bytes <= arenaOffset_ + arenaBytes_) {
            const size_t base = static_cast<size_t>((vramByteOff - arenaOffset_) / 4u);
            memcpy(arenaMem_.data() + base, in, bytes);
            return 0;
        }
        return -EFAULT;
    }

    int flushHdp() override {
        hdpFlushes_++;
        return 0;
    }

    int readReg32(uint32_t regIndex, uint32_t &valueOut) override {
        if (regIndex == phx_vcn40::reg1(phx_vcn40::kUvdRbRptr)) {
            valueOut = rptr_;
            return 0;
        }
        if (regIndex == phx_vcn40::reg1(phx_vcn40::kUvdRbWptr)) {
            valueOut = wptr_;
            return 0;
        }
        if (regIndex == phx_vcn40::reg1(phx_vcn40::kUvdStatus)) {
            valueOut = phx_vcn40::kStatusVcpuBooted;
            return 0;
        }
        if (regIndex == phx_vcn40::reg1(phx_vcn40::kVcnRbEnable)) {
            valueOut = phx_vcn40::kRbEnableRbEn;
            return 0;
        }
        if (regIndex == phx_vcn40::reg1(0x0002u)) {
            valueOut = 0x101u;
            return 0;
        }
        valueOut = 0;
        return 0;
    }

    int writeReg32(uint32_t regIndex, uint32_t value) override {
        if (regIndex != phx_vcn40::reg1(phx_vcn40::kUvdRbWptr))
            return -EINVAL;
        wptr_ = value & (kVcnRingDwords - 1u);
        return executeRing();
    }

    uint64_t nowMs() override { return clockMs_; }
    void sleepMs(uint32_t ms) override { clockMs_ += ms; }

    uint32_t ibsExecuted() const { return ibsExecuted_; }
    uint32_t createCmds() const { return createCmds_; }
    uint32_t decodeCmds() const { return decodeCmds_; }
    uint32_t signaturesVerified() const { return signaturesVerified_; }
    uint32_t hdpFlushes() const { return hdpFlushes_; }

private:
    uint8_t *arenaPtr(uint64_t va, uint64_t len) {
        if (va < fbMcBase_ + arenaOffset_)
            return nullptr;
        const uint64_t off = va - (fbMcBase_ + arenaOffset_);
        if (off > arenaBytes_ || len > arenaBytes_ - off)
            return nullptr;
        return reinterpret_cast<uint8_t *>(arenaMem_.data()) + off;
    }

    int executeRing() {
        uint32_t cur = rptr_;
        const uint32_t mask = kVcnRingDwords - 1u;
        auto rd = [&](uint32_t idx) -> uint32_t { return ringMem_[idx & mask]; };

        while (cur != wptr_) {
            const uint32_t cmd = rd(cur);
            if (cmd == kUnifiedNoop || cmd == kUnifiedEnd || cmd == kUnifiedTrap) {
                cur = (cur + 1u) & mask;
                continue;
            }
            if (cmd == kUnifiedIndirectBuffer) {
                const uint32_t vmid = rd(cur + 1u);
                const uint64_t ibVa =
                    static_cast<uint64_t>(rd(cur + 2u)) | (static_cast<uint64_t>(rd(cur + 3u)) << 32);
                const uint32_t ibDw = rd(cur + 4u);
                if (vmid > kVmidMax)
                    return -EINVAL;
                const int rc = executeIb(ibVa, ibDw);
                if (rc != 0)
                    return rc;
                ibsExecuted_++;
                cur = (cur + 5u) & mask;
                continue;
            }
            if (cmd == kUnifiedFence) {
                const uint64_t fenceVa =
                    static_cast<uint64_t>(rd(cur + 1u)) | (static_cast<uint64_t>(rd(cur + 2u)) << 32);
                const uint32_t fenceVal = rd(cur + 3u);
                uint8_t *dst = arenaPtr(fenceVa, 4u);
                if (!dst)
                    return -EFAULT;
                memcpy(dst, &fenceVal, 4u);
                cur = (cur + 4u) & mask;
                continue;
            }
            return -EBADMSG;
        }
        rptr_ = cur;
        return 0;
    }

    int executeIb(uint64_t ibVa, uint32_t ibDw) {
        if (ibDw < 4u)
            return -EINVAL;
        uint8_t *raw = arenaPtr(ibVa, static_cast<uint64_t>(ibDw) * 4u);
        if (!raw)
            return -EFAULT;
        const uint32_t *dw = reinterpret_cast<const uint32_t *>(raw);
        uint32_t pos = 0;

        if (dw[0] == kSignatureSize && dw[1] == kSignature) {
            if (ibDw < 8u || dw[3] != ibDw - 4u)
                return -EBADMSG;
            uint32_t checksum = 0;
            for (uint32_t idx = 4u; idx < ibDw; idx++)
                checksum += dw[idx];
            if (checksum != dw[2])
                return -EBADMSG;
            signaturesVerified_++;
            pos = 4u;
        }

        if (pos + 4u > ibDw || dw[pos] != kEngineInfoSize || dw[pos + 1u] != kEngineInfo ||
            dw[pos + 2u] != kEngineTypeDecode)
            return -EBADMSG;
        const uint32_t engineTotalBytes = dw[pos + 3u];
        if (engineTotalBytes != (ibDw - pos) * 4u)
            return -EBADMSG;
        pos += 4u;

        if (pos + 2u > ibDw || dw[pos + 1u] != kIbParamDecodeBuffer)
            return -EBADMSG;
        const uint32_t pkgBytes = dw[pos];
        if (pkgBytes < sizeof(DecodeIbPackage) + sizeof(DecodeBuffer) || pos + (pkgBytes / 4u) > ibDw)
            return -EBADMSG;

        DecodeBuffer db{};
        memcpy(&db, raw + (pos + 2u) * 4u, sizeof(db));
        if ((db.validBufFlag & kFlagMsgBuffer) == 0)
            return -EBADMSG;

        const uint64_t msgVa =
            static_cast<uint64_t>(db.msgBufferAddressLo) | (static_cast<uint64_t>(db.msgBufferAddressHi) << 32);
        uint8_t *msgPtr = arenaPtr(msgVa, sizeof(MessageHeader));
        if (!msgPtr)
            return -EFAULT;
        MessageHeader hdr{};
        memcpy(&hdr, msgPtr, sizeof(hdr));
        if (hdr.headerSize != sizeof(MessageHeader) || hdr.numBuffers == 0 || hdr.numBuffers > 8u)
            return -EBADMSG;

        const uint64_t totalMsgBytes = hdr.totalSize;
        msgPtr = arenaPtr(msgVa, totalMsgBytes);
        if (!msgPtr)
            return -EFAULT;

        if (hdr.msgType == kMsgCreate) {
            createCmds_++;
            return 0;
        }
        if (hdr.msgType != kMsgDecode)
            return -EBADMSG;

        decodeCmds_++;
        MessageDecode decMsg{};
        MessageDynamicDpb dpbMsg{};
        MessageHevc hevcMsg{};
        bool haveDec = false;
        bool haveDpb = false;
        bool haveHevc = false;
        for (uint32_t idx = 0; idx < hdr.numBuffers; idx++) {
            MessageIndex entry{};
            const size_t entryOff = offsetof(MessageHeader, index) + static_cast<size_t>(idx) * sizeof(MessageIndex);
            if (entryOff + sizeof(MessageIndex) > totalMsgBytes)
                return -EBADMSG;
            memcpy(&entry, msgPtr + entryOff,
                   sizeof(entry));
            if (entry.messageId == kMessageDecode && entry.offset + sizeof(MessageDecode) <= totalMsgBytes) {
                memcpy(&decMsg, msgPtr + entry.offset, sizeof(decMsg));
                haveDec = true;
            } else if (entry.messageId == kMessageDynamicDpb &&
                       entry.offset + sizeof(MessageDynamicDpb) <= totalMsgBytes) {
                memcpy(&dpbMsg, msgPtr + entry.offset, sizeof(dpbMsg));
                haveDpb = true;
            } else if (entry.messageId == kMessageHevc &&
                       entry.offset + sizeof(MessageHevc) <= totalMsgBytes) {
                memcpy(&hevcMsg, msgPtr + entry.offset, sizeof(hevcMsg));
                haveHevc = true;
            }
        }
        if (!haveDec || !haveDpb)
            return -EBADMSG;

        const uint64_t lumaVa =
            static_cast<uint64_t>(db.targetBufferAddressLo) | (static_cast<uint64_t>(db.targetBufferAddressHi) << 32);
        const bool isP010 = haveHevc && (hevcMsg.p010Mode != 0);
        const uint32_t pitch = decMsg.dtPitch * (isP010 ? 2u : 1u);
        const uint32_t height = dpbMsg.dpbLumaAlignedHeight;
        const uint32_t chromaH = dpbMsg.dpbChromaAlignedHeight;
        const uint32_t chromaOff = decMsg.dtChromaTopOffset;
        if (pitch == 0 || height == 0 || chromaH == 0 || chromaOff == 0)
            return -EBADMSG;

        const uint64_t totalSurface = static_cast<uint64_t>(chromaOff) + static_cast<uint64_t>(pitch) * chromaH;
        uint8_t *surf = arenaPtr(lumaVa, totalSurface);
        if (!surf)
            return -EFAULT;

        const uint32_t frameTag = decodeCmds_;
        for (uint32_t rowIdx = 0; rowIdx < decMsg.heightInSamples && rowIdx < height; rowIdx++) {
            uint8_t *row = surf + static_cast<size_t>(rowIdx) * pitch;
            if (isP010) {
                for (uint32_t colIdx = 0; colIdx < decMsg.widthInSamples && (colIdx + 1u) * 2u <= pitch; colIdx++) {
                    const uint16_t sample10 =
                        static_cast<uint16_t>(((colIdx + rowIdx + frameTag * 17u) & 0x3ffu) << 6);
                    row[colIdx * 2u] = static_cast<uint8_t>(sample10 & 0xffu);
                    row[colIdx * 2u + 1u] = static_cast<uint8_t>(sample10 >> 8);
                }
            } else {
                for (uint32_t colIdx = 0; colIdx < decMsg.widthInSamples && colIdx < pitch; colIdx++)
                    row[colIdx] = static_cast<uint8_t>((colIdx + rowIdx + frameTag * 23u) & 0xffu);
            }
        }
        uint8_t *chroma = surf + chromaOff;
        const uint32_t uvRows = std::min<uint32_t>(chromaH, (decMsg.heightInSamples + 1u) / 2u);
        for (uint32_t rowIdx = 0; rowIdx < uvRows; rowIdx++) {
            uint8_t *row = chroma + static_cast<size_t>(rowIdx) * pitch;
            if (isP010) {
                for (uint32_t colIdx = 0; colIdx < decMsg.widthInSamples && (colIdx + 1u) * 2u <= pitch; colIdx++) {
                    const uint16_t sample10 =
                        static_cast<uint16_t>((((colIdx & 1u) ? 512u : 384u) + frameTag * 9u) << 6);
                    row[colIdx * 2u] = static_cast<uint8_t>(sample10 & 0xffu);
                    row[colIdx * 2u + 1u] = static_cast<uint8_t>(sample10 >> 8);
                }
            } else {
                for (uint32_t colIdx = 0; colIdx < decMsg.widthInSamples && colIdx < pitch; colIdx++)
                    row[colIdx] = static_cast<uint8_t>((colIdx & 1u) ? (128u + frameTag * 3u) : (96u + frameTag * 5u));
            }
        }
        return 0;
    }

    uint64_t fbMcBase_ = 0;
    uint64_t arenaOffset_ = 0;
    uint64_t arenaBytes_ = 0;
    uint32_t wptr_ = 0;
    uint32_t rptr_ = 0;
    uint64_t clockMs_ = 1000;
    uint32_t ibsExecuted_ = 0;
    uint32_t createCmds_ = 0;
    uint32_t decodeCmds_ = 0;
    uint32_t signaturesVerified_ = 0;
    uint32_t hdpFlushes_ = 0;
    std::vector<uint32_t> ringMem_;
    std::vector<uint32_t> arenaMem_;
};

// ---- Live PhxBringup IOKit VRAM + MMIO backend (macOS only; read-only in --probe-live) ----

#if defined(__APPLE__)
class PhxBringupVramBackend final : public VramBackend {
public:
    struct LiveInfo {
        uint64_t fbMcBase = 0;
        uint64_t fbSize = 0;
        uint64_t fbAperture = 0;
        uint32_t hdpFlushDword = 0;
        bool debugEnabled = false;
        uint32_t uvdPowerStatus = 0xffffffffu;
        uint32_t uvdStatus = 0xffffffffu;
        uint32_t vcnRbEnable = 0xffffffffu;
        uint32_t rbBaseLo = 0xffffffffu;
        uint32_t rbBaseHi = 0xffffffffu;
        uint32_t rbSize = 0xffffffffu;
        uint32_t rbRptr = 0xffffffffu;
        uint32_t rbWptr = 0xffffffffu;
    };

    PhxBringupVramBackend() = default;
    ~PhxBringupVramBackend() override { close(); }

    int open(bool allowWrites, LiveInfo &infoOut, std::string &errOut) {
        if (conn_ != IO_OBJECT_NULL)
            return -EALREADY;
        allowWrites_ = allowWrites;
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
        if (svc == IO_OBJECT_NULL) {
            errOut = "PhxBringup service not found in IORegistry";
            return -ENOENT;
        }

        uint64_t hdpDw = 0;
        const bool haveLayout = readPropU64(svc, "phx-fb-mc-base", info_.fbMcBase) &&
                                readPropU64(svc, "phx-fb-size", info_.fbSize) &&
                                readPropU64(svc, "phx-fb-aper-len", info_.fbAperture) &&
                                info_.fbMcBase != 0 && info_.fbSize != 0 && info_.fbAperture != 0;
        const bool haveDebug = readPropBool(svc, "phx-debug", info_.debugEnabled);
        if (readPropU64(svc, "phx-hdp-flush-dword", hdpDw) && hdpDw <= 0xffffffffull)
            info_.hdpFlushDword = static_cast<uint32_t>(hdpDw);

        kern_return_t kr = (haveLayout && haveDebug && info_.debugEnabled)
                               ? IOServiceOpen(svc, mach_task_self(), kUcType, &conn_)
                               : kIOReturnNotPermitted;
        IOObjectRelease(svc);

        if (!haveLayout) {
            errOut = "cannot read phx-fb-mc-base / phx-fb-size / phx-fb-aper-len";
            return -EINVAL;
        }
        if (!haveDebug) {
            errOut = "PhxBringup does not publish phx-debug as a boolean";
            return -EINVAL;
        }
        if (!info_.debugEnabled) {
            errOut = "PhxBringup is running without phxdebug=1 (debug selectors closed)";
            return -EPERM;
        }
        if (kr != kIOReturnSuccess) {
            char buf[96];
            snprintf(buf, sizeof(buf), "IOServiceOpen failed: 0x%08x", static_cast<unsigned>(kr));
            errOut = buf;
            conn_ = IO_OBJECT_NULL;
            return -EACCES;
        }

        uint64_t in[2] = {1u, 1u << 8};
        uint64_t out[4] = {};
        uint32_t outCount = 4u;
        kr = IOConnectCallScalarMethod(conn_, kSelHello, in, 2, out, &outCount);
        if (kr != kIOReturnSuccess) {
            char buf[96];
            snprintf(buf, sizeof(buf), "PHXN_SEL_HELLO failed: 0x%08x", static_cast<unsigned>(kr));
            errOut = buf;
            close();
            return -EIO;
        }

        const int rc = refreshStatus();
        if (rc != 0) {
            if (rc == -EPERM) {
                errOut = "PhxBringup READREGS refused (kIOReturnNotPrivileged): run with sudo";
            } else {
                char buf[96];
                snprintf(buf, sizeof(buf), "failed reading live VCN status registers (err=%d)", rc);
                errOut = buf;
            }
            close();
            return rc;
        }
        infoOut = info_;
        return 0;
    }

    void close() {
        if (conn_ != IO_OBJECT_NULL) {
            IOServiceClose(conn_);
            conn_ = IO_OBJECT_NULL;
        }
    }

    int refreshStatus() {
        int rc = readReg32(phx_vcn40::reg1(0x0002u), info_.uvdPowerStatus);
        if (rc != 0) return rc;
        rc = readReg32(phx_vcn40::reg1(phx_vcn40::kUvdStatus), info_.uvdStatus);
        if (rc != 0) return rc;
        rc = readReg32(phx_vcn40::reg1(phx_vcn40::kVcnRbEnable), info_.vcnRbEnable);
        if (rc != 0) return rc;
        rc = readReg32(phx_vcn40::reg1(phx_vcn40::kUvdRbBaseLo), info_.rbBaseLo);
        if (rc != 0) return rc;
        rc = readReg32(phx_vcn40::reg1(phx_vcn40::kUvdRbBaseHi), info_.rbBaseHi);
        if (rc != 0) return rc;
        rc = readReg32(phx_vcn40::reg1(phx_vcn40::kUvdRbSize), info_.rbSize);
        if (rc != 0) return rc;
        rc = readReg32(phx_vcn40::reg1(phx_vcn40::kUvdRbRptr), info_.rbRptr);
        if (rc != 0) return rc;
        rc = readReg32(phx_vcn40::reg1(phx_vcn40::kUvdRbWptr), info_.rbWptr);
        if (rc != 0) return rc;
        return 0;
    }

    bool checkVramRangeZero(uint64_t vramByteOff, uint64_t bytes, uint64_t &firstNonZeroOff,
                            uint32_t &firstNonZeroVal) {
        firstNonZeroOff = 0;
        firstNonZeroVal = 0;
        uint32_t chunk[256];
        for (uint64_t off = 0; off < bytes; off += sizeof(chunk)) {
            const uint32_t dwords =
                static_cast<uint32_t>(std::min<uint64_t>(bytes - off, sizeof(chunk)) / 4u);
            if (readVramDwords(vramByteOff + off, chunk, dwords) != 0) {
                firstNonZeroOff = vramByteOff + off;
                firstNonZeroVal = 0xffffffffu;
                return false;
            }
            for (uint32_t idx = 0; idx < dwords; idx++) {
                if (chunk[idx] != 0) {
                    firstNonZeroOff = vramByteOff + off + static_cast<uint64_t>(idx) * 4u;
                    firstNonZeroVal = chunk[idx];
                    return false;
                }
            }
        }
        return true;
    }

    int readVramDwords(uint64_t vramByteOff, uint32_t *out, uint32_t dwordCount) override {
        if (conn_ == IO_OBJECT_NULL || (vramByteOff & 3u) != 0 || !out || dwordCount == 0 || dwordCount > 256u)
            return -EINVAL;
        if (vramByteOff > 0xffffffffull)
            return -EINVAL;
        uint64_t in[2] = {vramByteOff, dwordCount};
        size_t outBytes = static_cast<size_t>(dwordCount) * 4u;
        const kern_return_t kr =
            IOConnectCallMethod(conn_, kSelDbgVramRead, in, 2, nullptr, 0, nullptr, nullptr, out, &outBytes);
        if (kr != kIOReturnSuccess || outBytes != static_cast<size_t>(dwordCount) * 4u)
            return -EIO;
        return 0;
    }

    int writeVramDwords(uint64_t vramByteOff, const uint32_t *in, uint32_t dwordCount) override {
        if (!allowWrites_)
            return -EPERM;
        if (conn_ == IO_OBJECT_NULL || (vramByteOff & 3u) != 0 || !in || dwordCount == 0 || dwordCount > 256u)
            return -EINVAL;
        if (vramByteOff + static_cast<uint64_t>(dwordCount) * 4u > 0xffffffffull)
            return -EINVAL;
        for (uint32_t idx = 0; idx < dwordCount; idx++) {
            uint64_t args[2] = {vramByteOff + static_cast<uint64_t>(idx) * 4u, in[idx]};
            const kern_return_t kr = IOConnectCallScalarMethod(conn_, kSelDbgVramWrite, args, 2, nullptr, nullptr);
            if (kr != kIOReturnSuccess)
                return -EIO;
        }
        return 0;
    }

    int flushHdp() override {
        if (!allowWrites_)
            return -EPERM;
        if (info_.hdpFlushDword != 0) {
            const int rc = writeReg32(info_.hdpFlushDword, 0u);
            if (rc != 0)
                return rc;
        }
        uint32_t barrier = 0;
        return readReg32(kGcReadbackBarrierReg, barrier);
    }

    int readReg32(uint32_t regIndex, uint32_t &valueOut) override {
        valueOut = 0;
        if (conn_ == IO_OBJECT_NULL)
            return -EINVAL;
        uint64_t in[3] = {regIndex, 1u, 0xffffffffull};
        uint32_t val = 0;
        size_t sz = sizeof(val);
        const kern_return_t kr =
            IOConnectCallMethod(conn_, kSelReadRegs, in, 3, nullptr, 0, nullptr, nullptr, &val, &sz);
        if (kr == kIOReturnNotPrivileged || kr == kIOReturnNotPermitted)
            return -EPERM;
        if (kr != kIOReturnSuccess || sz != sizeof(val))
            return -EIO;
        valueOut = val;
        return 0;
    }

    int writeReg32(uint32_t regIndex, uint32_t value) override {
        if (!allowWrites_)
            return -EPERM;
        if (conn_ == IO_OBJECT_NULL)
            return -EINVAL;
        uint64_t in[2] = {regIndex, value};
        uint64_t out[1] = {0};
        uint32_t outCount = 1u;
        const kern_return_t kr = IOConnectCallScalarMethod(conn_, kSelDbgWriteReg, in, 2, out, &outCount);
        if (kr != kIOReturnSuccess || outCount != 1u)
            return -EIO;
        return 0;
    }

    uint64_t nowMs() override { return monotonicNowMs(); }
    void sleepMs(uint32_t ms) override { usleep(static_cast<useconds_t>(ms) * 1000u); }

    const LiveInfo &info() const { return info_; }

private:
    static bool readPropU64(io_service_t svc, const char *name, uint64_t &out) {
        CFStringRef key = CFStringCreateWithCString(nullptr, name, kCFStringEncodingASCII);
        CFTypeRef val = key ? IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0) : nullptr;
        if (key)
            CFRelease(key);
        if (!val)
            return false;
        SInt64 num = 0;
        const bool ok = CFGetTypeID(val) == CFNumberGetTypeID() &&
                        CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberSInt64Type, &num) && num >= 0;
        CFRelease(val);
        if (ok)
            out = static_cast<uint64_t>(num);
        return ok;
    }

    static bool readPropBool(io_service_t svc, const char *name, bool &out) {
        CFStringRef key = CFStringCreateWithCString(nullptr, name, kCFStringEncodingASCII);
        CFTypeRef val = key ? IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0) : nullptr;
        if (key)
            CFRelease(key);
        if (!val)
            return false;
        const bool ok = CFGetTypeID(val) == CFBooleanGetTypeID();
        if (ok)
            out = CFBooleanGetValue(static_cast<CFBooleanRef>(val));
        CFRelease(val);
        return ok;
    }

    io_connect_t conn_ = IO_OBJECT_NULL;
    bool allowWrites_ = false;
    LiveInfo info_{};
};
#endif

// ---- Cropped NV12 / P010 frame readback, hashing, and optional raw YUV dump ----

struct FrameSummary {
    uint32_t index = 0;
    int32_t poc = 0;
    uint32_t decodeOrder = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t lumaHash = 0;
    uint32_t chromaHash = 0;
    PixelFormat format = PixelFormat::Nv12;
};

int readBackAndExportFrame(VramRingDevice &vramDev, const VideoFrame &vf, FILE *yuvFile, FrameSummary &summaryOut) {
    const DecodedFrame &frame = vf.frame;
    if (frame.bufferHandle == 0 || !frame.cpu || frame.surface.lumaPitch == 0 || frame.surface.chromaPitch == 0)
        return -EINVAL;

    const uint32_t bytesPerSample = (vf.format == PixelFormat::P010) ? 2u : 1u;
    const uint64_t chromaOffset = frame.surface.chromaVa - frame.surface.lumaVa;
    const uint64_t lumaBytes = frame.surface.totalSize;
    const uint64_t chromaBytes = frame.surface.chromaTotalSize;
    if (chromaOffset + chromaBytes > frame.bufferSize)
        return -EINVAL;

    Transport::Buffer buf{};
    buf.handle = frame.bufferHandle;
    buf.va = frame.surface.lumaVa;
    buf.size = frame.bufferSize;

    int rc = vramDev.readBackBuffer(buf, 0, lumaBytes);
    if (rc != 0)
        return rc;
    rc = vramDev.readBackBuffer(buf, chromaOffset, chromaBytes);
    if (rc != 0)
        return rc;

    const uint32_t cropX = frame.crop.left;
    const uint32_t cropY = frame.crop.top;
    const uint32_t cropW = frame.crop.width;
    const uint32_t cropH = frame.crop.height;
    if (cropW == 0 || cropH == 0)
        return -EINVAL;

    const size_t lumaRowBytes = static_cast<size_t>(cropW) * bytesPerSample;
    const size_t lumaStartX = static_cast<size_t>(cropX) * bytesPerSample;
    uint32_t yHash = 2166136261u;
    for (uint32_t row = 0; row < cropH; row++) {
        const size_t off = static_cast<size_t>(cropY + row) * frame.surface.lumaPitch + lumaStartX;
        if (off + lumaRowBytes > lumaBytes)
            return -EINVAL;
        const uint8_t *src = frame.cpu + off;
        yHash = fnv1a32(src, lumaRowBytes, yHash);
        if (yuvFile && fwrite(src, 1, lumaRowBytes, yuvFile) != lumaRowBytes)
            return -EIO;
    }

    const uint32_t uvCropX = cropX & ~1u;
    const uint32_t uvCropY = cropY / 2u;
    const uint32_t uvRows = (cropH + 1u) / 2u;
    const size_t uvRowBytes = static_cast<size_t>((cropW + 1u) & ~1u) * bytesPerSample;
    const size_t uvStartX = static_cast<size_t>(uvCropX) * bytesPerSample;
    uint32_t uvHash = 2166136261u;
    for (uint32_t row = 0; row < uvRows; row++) {
        const size_t off = static_cast<size_t>(uvCropY + row) * frame.surface.chromaPitch + uvStartX;
        if (off + uvRowBytes > chromaBytes)
            return -EINVAL;
        const uint8_t *src = frame.cpu + chromaOffset + off;
        uvHash = fnv1a32(src, uvRowBytes, uvHash);
        if (yuvFile && fwrite(src, 1, uvRowBytes, yuvFile) != uvRowBytes)
            return -EIO;
    }

    summaryOut.poc = frame.poc;
    summaryOut.decodeOrder = frame.decodeOrder;
    summaryOut.width = cropW;
    summaryOut.height = cropH;
    summaryOut.lumaHash = yHash;
    summaryOut.chromaHash = uvHash;
    summaryOut.format = vf.format;
    return 0;
}

int runDecodeSession(VramBackend &backend, uint64_t fbMcBase, uint32_t initialRptrDw, uint32_t initialWptrDw,
                     const Options &opt, const std::vector<uint8_t> &bitstream, uint32_t &framesOutCount,
                     uint32_t &picturesDecodedOut) {
    framesOutCount = 0;
    picturesDecodedOut = 0;

    VramRingDevice vramDev(backend);
    VramRingDevice::Config devCfg{};
    devCfg.fbMcBase = fbMcBase;
    devCfg.arenaVramOffset = opt.arenaOffset;
    devCfg.arenaBytes = opt.arenaBytes;
    devCfg.ringVramOffset = kVcnRingOffset;
    devCfg.ringDw = kVcnRingDwords;
    devCfg.wrapWptrToRing = true;
    devCfg.zeroVramOnAllocate = (opt.mode == RunMode::DryRun);

    int rc = vramDev.open(devCfg);
    if (rc != 0) {
        fprintf(stderr, "vcndecode: VramRingDevice::open failed: %d\n", rc);
        return rc;
    }

    UnifiedRingTransport transport(vramDev);
    UnifiedRingTransport::Config trCfg{};
    trCfg.ringDw = kVcnRingDwords;
    trCfg.vmid = 0u;
    trCfg.allowVmid0Bringup = true;
    trCfg.prependSignature = opt.prependSignature;
    trCfg.externalRing = vramDev.externalRingBuffer();
    trCfg.initialRptrDw = initialRptrDw;
    trCfg.initialWptrDw = initialWptrDw;

    rc = transport.open(trCfg);
    if (rc != 0) {
        fprintf(stderr, "vcndecode: UnifiedRingTransport::open failed: %d\n", rc);
        (void)vramDev.close();
        return rc;
    }

    FILE *yuvFile = nullptr;
    if (!opt.outYuvPath.empty()) {
        yuvFile = fopen(opt.outYuvPath.c_str(), "wb");
        if (!yuvFile) {
            fprintf(stderr, "vcndecode: cannot open --out-yuv %s for writing\n", opt.outYuvPath.c_str());
            (void)transport.close();
            (void)vramDev.close();
            return -EIO;
        }
    }

    VideoDecoder::Config decCfg{};
    decCfg.codec = opt.codec;
    decCfg.streamHandle = (opt.codec == Codec::H264) ? 0x1001u : 0x2001u;
    decCfg.waitTimeoutMs = opt.timeoutMs;
    decCfg.preferP010For10Bit = opt.preferP010;
    decCfg.lowLatency = opt.lowLatency;

    const uint64_t tStartMs = monotonicNowMs();
    uint64_t readbackTotalMs = 0;
    int callbackRc = 0;

    auto onFrame = [&](const VideoFrame &vf) {
        if (callbackRc != 0)
            return;
        if (opt.maxFrames != 0u && framesOutCount >= opt.maxFrames)
            return;
        if (opt.noReadback && !yuvFile) {
            if (!opt.quietFrames) {
                printf("frame[%u]: poc=%d decode_order=%u %ux%u fmt=%s (readback skipped)\n",
                       framesOutCount, vf.frame.poc, vf.frame.decodeOrder, vf.frame.crop.width,
                       vf.frame.crop.height, vf.format == PixelFormat::P010 ? "p010" : "nv12");
            }
            framesOutCount++;
            return;
        }
        const uint64_t rbStart = monotonicNowMs();
        FrameSummary sum{};
        sum.index = framesOutCount;
        const int exportRc = readBackAndExportFrame(vramDev, vf, yuvFile, sum);
        readbackTotalMs += monotonicNowMs() - rbStart;
        if (exportRc != 0) {
            callbackRc = exportRc;
            return;
        }
        if (!opt.quietFrames) {
            printf("frame[%u]: poc=%d decode_order=%u %ux%u fmt=%s y_fnv32=0x%08x uv_fnv32=0x%08x\n",
                   sum.index, sum.poc, sum.decodeOrder, sum.width, sum.height,
                   sum.format == PixelFormat::P010 ? "p010" : "nv12", sum.lumaHash, sum.chromaHash);
        }
        framesOutCount++;
    };

    VideoDecoder decoder(transport, decCfg, onFrame);

    int feedRc = 0;
    const std::vector<NalUnit> nals = splitAnnexB(bitstream.data(), bitstream.size());
    const size_t nalCount = nals.size();
    for (const NalUnit &nal : nals) {
        feedRc = decoder.feedNal(nal.data, nal.size);
        if (feedRc != 0)
            break;
        if (callbackRc != 0) {
            feedRc = callbackRc;
            break;
        }
    }
    if (feedRc == 0 && nalCount == 0) {
        fprintf(stderr, "vcndecode: no Annex-B NAL units found in input (%zu bytes)\n", bitstream.size());
        feedRc = -EINVAL;
    }
    if (feedRc == 0)
        feedRc = decoder.flush();
    if (feedRc == 0 && callbackRc != 0)
        feedRc = callbackRc;

    const uint64_t totalMs = monotonicNowMs() - tStartMs;
    const uint64_t decodeOnlyMs = (totalMs >= readbackTotalMs) ? (totalMs - readbackTotalMs) : 0;
    picturesDecodedOut = decoder.picturesDecoded();
    const int closeDecRc = decoder.close();
    const int closeTrRc = transport.close();
    const int closeDevRc = vramDev.close();
    if (yuvFile)
        fclose(yuvFile);

    if (feedRc != 0) {
        fprintf(stderr, "vcndecode: decode failed: %d (decoder fault=%d, transport fault=%d, vram io=%d)\n", feedRc,
                decoder.fault(), transport.fault(), vramDev.lastIoError());
        return feedRc;
    }
    if (closeDecRc != 0 || closeTrRc != 0 || closeDevRc != 0) {
        fprintf(stderr, "vcndecode: clean teardown failed (dec=%d, transport=%d, vram=%d, live_allocs=%zu)\n",
                closeDecRc, closeTrRc, closeDevRc, vramDev.liveAllocationCount());
        return closeDecRc != 0 ? closeDecRc : (closeTrRc != 0 ? closeTrRc : closeDevRc);
    }

    printf("summary: codec=%s nals=%zu pictures=%u frames=%u retired_seq=%u wptr_dw=%" PRIu64 " rptr_dw=%" PRIu64 "\n",
           opt.codec == Codec::H264 ? "h264" : "hevc", nalCount, picturesDecodedOut, framesOutCount,
           transport.retiredSeq(), transport.wptrDw(), transport.rptrDw());
    const double decodeFps =
        (decodeOnlyMs > 0) ? (static_cast<double>(picturesDecodedOut) * 1000.0 / static_cast<double>(decodeOnlyMs))
                           : 0.0;
    printf("timing: total_ms=%" PRIu64 " decode_ms=%" PRIu64 " readback_ms=%" PRIu64 " decode_fps=%.1f\n",
           totalMs, decodeOnlyMs, readbackTotalMs, decodeFps);
    return 0;
}

void printUsage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --dry-run              Simulate VCN 4.0.2 VRAM/MMIO decode in CPU memory (default)\n"
            "  --probe-live           Read-only PhxBringup + VCN status + VRAM arena check\n"
            "  --live                 Run decode on live VCN 4.0.2 ring (requires vcnboot up)\n"
            "  --codec h264|hevc      Codec to decode (default: h264)\n"
            "  --selftest             Use built-in 4-frame Annex-B test stream (default)\n"
            "  --input <path>         Decode raw Annex-B bitstream file\n"
            "  --out-yuv <path>       Write cropped NV12 or P010 output frames\n"
            "  --nv12                 Dither 10-bit HEVC to 8-bit NV12\n"
            "  --low-latency          Disable display reorder queue\n"
            "  --timeout-ms <ms>      Fence wait timeout per IB (default: 2000)\n"
            "  --arena-off <hex>      Decode VRAM arena offset (default: 0x0C500000)\n"
            "  --arena-mb <n>         Decode VRAM arena size in MiB (default: 32)\n"
            "  --no-signature         Do not prepend VCN 4.0 IB signature header\n"
            "  --skip-zero-check      Skip live arena all-zero check (--live only)\n"
            "  --no-readback          Skip VRAM frame readback (for decode throughput benchmark)\n"
            "  --quiet                Suppress per-frame output lines\n"
            "  --max-frames <n>       Limit dumped/counted frames (0 = unlimited)\n",
            prog);
}

bool parseU64(const char *str, uint64_t &out) {
    if (!str || !*str)
        return false;
    char *end = nullptr;
    errno = 0;
    const unsigned long long val = strtoull(str, &end, 0);
    if (errno != 0 || !end || *end != '\0')
        return false;
    out = static_cast<uint64_t>(val);
    return true;
}

bool parseArgs(int argc, char **argv, Options &opt) {
    for (int idx = 1; idx < argc; idx++) {
        const char *arg = argv[idx];
        if (strcmp(arg, "--dry-run") == 0) {
            opt.mode = RunMode::DryRun;
        } else if (strcmp(arg, "--probe-live") == 0) {
            opt.mode = RunMode::ProbeLive;
        } else if (strcmp(arg, "--live") == 0) {
            opt.mode = RunMode::Live;
        } else if (strcmp(arg, "--selftest") == 0) {
            opt.useSelfTest = true;
            opt.inputPath.clear();
        } else if (strcmp(arg, "--nv12") == 0) {
            opt.preferP010 = false;
        } else if (strcmp(arg, "--low-latency") == 0) {
            opt.lowLatency = true;
        } else if (strcmp(arg, "--no-signature") == 0) {
            opt.prependSignature = false;
        } else if (strcmp(arg, "--skip-zero-check") == 0) {
            opt.skipZeroCheck = true;
        } else if (strcmp(arg, "--no-readback") == 0) {
            opt.noReadback = true;
        } else if (strcmp(arg, "--quiet") == 0) {
            opt.quietFrames = true;
        } else if (strcmp(arg, "--codec") == 0 && idx + 1 < argc) {
            const char *val = argv[++idx];
            if (strcmp(val, "h264") == 0 || strcmp(val, "avc") == 0)
                opt.codec = Codec::H264;
            else if (strcmp(val, "hevc") == 0 || strcmp(val, "h265") == 0)
                opt.codec = Codec::Hevc;
            else
                return false;
        } else if (strcmp(arg, "--input") == 0 && idx + 1 < argc) {
            opt.inputPath = argv[++idx];
            opt.useSelfTest = false;
        } else if (strcmp(arg, "--out-yuv") == 0 && idx + 1 < argc) {
            opt.outYuvPath = argv[++idx];
        } else if (strcmp(arg, "--timeout-ms") == 0 && idx + 1 < argc) {
            uint64_t val = 0;
            if (!parseU64(argv[++idx], val) || val == 0 || val > 60000u)
                return false;
            opt.timeoutMs = static_cast<uint32_t>(val);
        } else if (strcmp(arg, "--arena-off") == 0 && idx + 1 < argc) {
            uint64_t val = 0;
            if (!parseU64(argv[++idx], val) || (val & 0xfffu) != 0)
                return false;
            opt.arenaOffset = val;
        } else if (strcmp(arg, "--arena-mb") == 0 && idx + 1 < argc) {
            uint64_t mb = 0;
            if (!parseU64(argv[++idx], mb) || mb == 0 || mb > 60u)
                return false;
            opt.arenaBytes = mb << 20;
        } else if (strcmp(arg, "--max-frames") == 0 && idx + 1 < argc) {
            uint64_t count = 0;
            if (!parseU64(argv[++idx], count) || count > 1000000u)
                return false;
            opt.maxFrames = static_cast<uint32_t>(count);
        } else if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            printUsage(argv[0]);
            exit(0);
        } else {
            return false;
        }
    }
    if (opt.arenaOffset + opt.arenaBytes > kSimBar0Bytes) {
        fprintf(stderr, "vcndecode: arena [0x%" PRIx64 ", 0x%" PRIx64 ") exceeds 256 MiB BAR0 aperture\n",
                opt.arenaOffset, opt.arenaOffset + opt.arenaBytes);
        return false;
    }
    return true;
}

#if defined(__APPLE__)
void printLiveProbe(const PhxBringupVramBackend::LiveInfo &info, const Options &opt) {
    const uint64_t rbBase = (static_cast<uint64_t>(info.rbBaseHi) << 32) | info.rbBaseLo;
    const uint64_t expectedRbBase = info.fbMcBase + kVcnRingOffset;
    const bool powered = (info.uvdPowerStatus != 0xffffffffu);
    const bool dpgMode = powered && ((info.uvdPowerStatus & (1u << 2)) != 0);
    const bool vcpuUp = powered && (dpgMode || (info.uvdStatus != 0xdeadbeefu &&
                                                (info.uvdStatus & phx_vcn40::kStatusVcpuBooted) != 0));
    const bool rbEnabled = powered && ((info.vcnRbEnable & (phx_vcn40::kRbEnableRbEn | 0x4u)) != 0);
    const bool rbMatches = rbEnabled && (rbBase == expectedRbBase) && (info.rbSize == kVcnRingDwords);
    const bool rbIdle = rbEnabled && (info.rbRptr == info.rbWptr) && (info.rbRptr < kVcnRingDwords);

    printf("live_probe: fb_mc_base=0x%" PRIx64 " fb_size=0x%" PRIx64 " bar0=0x%" PRIx64 " hdp_flush_dw=0x%x debug=%u\n",
           info.fbMcBase, info.fbSize, info.fbAperture, info.hdpFlushDword, info.debugEnabled ? 1u : 0u);
    printf("live_probe: UVD_POWER_STATUS=0x%08x UVD_STATUS=0x%08x VCN_RB_ENABLE=0x%08x\n", info.uvdPowerStatus,
           info.uvdStatus, info.vcnRbEnable);
    printf("live_probe: RB_BASE=0x%" PRIx64 " (expected 0x%" PRIx64 ") RB_SIZE=%u (expected %u) RPTR=%u WPTR=%u\n",
           rbBase, expectedRbBase, info.rbSize, kVcnRingDwords, info.rbRptr, info.rbWptr);
    printf("live_probe: arena=[+0x%" PRIx64 ", +0x%" PRIx64 ") powered=%s vcpu_up=%s rb_enabled=%s rb_matches=%s rb_idle=%s\n",
           opt.arenaOffset, opt.arenaOffset + opt.arenaBytes, powered ? "yes" : "no", vcpuUp ? "yes" : "no",
           rbEnabled ? "yes" : "no", rbMatches ? "yes" : "no", rbIdle ? "yes" : "no");
}
#endif

} // namespace

int main(int argc, char **argv) {
    Options opt{};
    if (!parseArgs(argc, argv, opt)) {
        printUsage(argv[0]);
        return 2;
    }

    if (opt.mode == RunMode::DryRun) {
        std::vector<uint8_t> bitstream;
        if (opt.useSelfTest) {
            bitstream = (opt.codec == Codec::H264) ? buildSelfTestH264Stream() : buildSelfTestHevcStream();
        } else if (!readFileAll(opt.inputPath, bitstream)) {
            fprintf(stderr, "vcndecode: cannot read input bitstream %s\n", opt.inputPath.c_str());
            return 2;
        }

        SimulatedVcnVramBackend sim(kSimFbMcBase, opt.arenaOffset, opt.arenaBytes);
        uint32_t frames = 0;
        uint32_t pics = 0;
        const int rc = runDecodeSession(sim, kSimFbMcBase, 0u, 0u, opt, bitstream, frames, pics);
        if (rc != 0)
            return 1;
        printf("dry_run: ibs=%u create=%u decode=%u signatures_verified=%u hdp_flushes=%u\n", sim.ibsExecuted(),
               sim.createCmds(), sim.decodeCmds(), sim.signaturesVerified(), sim.hdpFlushes());
        return 0;
    }

#if !defined(__APPLE__)
    fprintf(stderr, "vcndecode: --probe-live and --live require macOS IOKit\n");
    return 3;
#else
    PhxBringupVramBackend liveBackend;
    PhxBringupVramBackend::LiveInfo info{};
    std::string openErr;
    const bool allowWrites = (opt.mode == RunMode::Live);
    if (liveBackend.open(allowWrites, info, openErr) != 0) {
        fprintf(stderr, "vcndecode: live open failed: %s\n", openErr.c_str());
        return 3;
    }
    printLiveProbe(info, opt);

    if (opt.arenaOffset + opt.arenaBytes > info.fbAperture) {
        fprintf(stderr, "vcndecode: arena exceeds live BAR0 aperture (0x%" PRIx64 ")\n", info.fbAperture);
        return 4;
    }

    if (opt.mode == RunMode::ProbeLive) {
        uint64_t badOff = 0;
        uint32_t badVal = 0;
        const uint64_t sampleBytes = std::min<uint64_t>(opt.arenaBytes, 65536ull);
        const bool headZero = liveBackend.checkVramRangeZero(opt.arenaOffset, sampleBytes, badOff, badVal);
        bool tailZero = true;
        if (headZero && opt.arenaBytes > sampleBytes) {
            tailZero = liveBackend.checkVramRangeZero(opt.arenaOffset + opt.arenaBytes - sampleBytes, sampleBytes,
                                                      badOff, badVal);
        }
        if (headZero && tailZero) {
            printf("live_probe: arena head/tail 64 KiB read zero\n");
        } else {
            printf("live_probe: arena non-zero at +0x%" PRIx64 " (0x%08x)\n", badOff, badVal);
        }
        return 0;
    }

    if (info.uvdPowerStatus == 0xffffffffu) {
        fprintf(stderr, "vcndecode: VCN domain reads all ones (power-gated); run 'vcnboot powerup' first\n");
        return 5;
    }
    const bool dpgMode = (info.uvdPowerStatus & (1u << 2)) != 0;
    const bool vcpuUp = dpgMode || (info.uvdStatus != 0xdeadbeefu &&
                                    (info.uvdStatus & phx_vcn40::kStatusVcpuBooted) != 0);
    if (!vcpuUp) {
        fprintf(stderr, "vcndecode: VCN VCPU is not booted (UVD_STATUS=0x%08x); run 'vcnboot boot-dpg' first\n",
                info.uvdStatus);
        return 5;
    }
    if ((info.vcnRbEnable & (phx_vcn40::kRbEnableRbEn | 0x4u)) == 0) {
        fprintf(stderr, "vcndecode: VCN ring is not enabled (VCN_RB_ENABLE=0x%08x)\n", info.vcnRbEnable);
        return 5;
    }
    const uint64_t rbBase = (static_cast<uint64_t>(info.rbBaseHi) << 32) | info.rbBaseLo;
    const uint64_t expectedRbBase = info.fbMcBase + kVcnRingOffset;
    if (rbBase != expectedRbBase || info.rbSize != kVcnRingDwords) {
        fprintf(stderr, "vcndecode: unexpected ring geometry (base=0x%" PRIx64 " size=%u, expected 0x%" PRIx64 "/%u)\n",
                rbBase, info.rbSize, expectedRbBase, kVcnRingDwords);
        return 5;
    }
    if (info.rbRptr != info.rbWptr || info.rbRptr >= kVcnRingDwords) {
        fprintf(stderr, "vcndecode: VCN ring is not idle (rptr=%u wptr=%u)\n", info.rbRptr, info.rbWptr);
        return 5;
    }
    if (!opt.skipZeroCheck) {
        uint64_t badOff = 0;
        uint32_t badVal = 0;
        if (!liveBackend.checkVramRangeZero(opt.arenaOffset, opt.arenaBytes, badOff, badVal)) {
            fprintf(stderr,
                    "vcndecode: live arena is not zero at +0x%" PRIx64 " (0x%08x); refusing to overwrite "
                    "(pass --skip-zero-check only if re-using a previously allocated arena)\n",
                    badOff, badVal);
            return 6;
        }
    }

    std::vector<uint8_t> bitstream;
    if (opt.useSelfTest) {
        bitstream = (opt.codec == Codec::H264) ? buildSelfTestH264Stream() : buildSelfTestHevcStream();
    } else if (!readFileAll(opt.inputPath, bitstream)) {
        fprintf(stderr, "vcndecode: cannot read input bitstream %s\n", opt.inputPath.c_str());
        return 2;
    }

    uint32_t frames = 0;
    uint32_t pics = 0;
    const int rc = runDecodeSession(liveBackend, info.fbMcBase, info.rbRptr, info.rbWptr, opt, bitstream, frames, pics);
    return rc == 0 ? 0 : 1;
#endif
}
