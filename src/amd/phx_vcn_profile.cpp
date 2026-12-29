// phx_vcn_profile.cpp — host-testable VCN profile/firmware/allocation planning (780M-Audit V2).
#include "phx_vcn_profile.h"
#include <string.h>

namespace phx {
namespace vcn {

namespace {

constexpr uint64_t alignUp(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

constexpr uint32_t kAlign = 4096;
constexpr uint64_t kStackBytes = 0x4000;      // VCN stack (per Linux vcn_v4_0.c)
constexpr uint64_t kContextBytes = 0x10000;   // context block
constexpr uint64_t kFwSharedBytes = 0x2000;   // FW shared data
constexpr uint64_t kWritebackBytes = 0x1000;  // rptr write-back page
constexpr uint64_t kFenceBytes = 0x1000;

} // namespace

Profile profileForVersion(uint8_t major, uint8_t minor, uint8_t revision) {
    if (major != 4 || minor != 0) return Profile::Unsupported;
    switch (revision) {
    case 0: case 2: case 4: return Profile::Vcn4_0;
    case 5: case 6: return Profile::Vcn4_0_5;
    default: return Profile::Unsupported;   // 4.0.3 and future revisions need their own branch
    }
}

const char *profileName(Profile p) {
    switch (p) {
    case Profile::Vcn4_0: return "vcn_v4_0";
    case Profile::Vcn4_0_5: return "vcn_v4_0_5";
    default: return "unsupported";
    }
}

Result selectProfile(const rdna3::IpDiscoveryParser &disc, uint8_t instance, ProfileInfo &out) {
    out = ProfileInfo{};
    // One verified instance for the first version; a second one is refused before any MMIO.
    if (instance != 0) return Result::UnsupportedInstance;
    rdna3::IpEntry e{};
    if (!disc.find_ip(rdna3::HwId::Vcn, instance, e)) return Result::MissingIp;
    const Profile p = profileForVersion(e.major, e.minor, e.revision);
    if (p == Profile::Unsupported) return Result::UnsupportedVersion;
    out.profile = p; out.major = e.major; out.minor = e.minor; out.revision = e.revision; out.instance = instance;
    for (unsigned i = 0; i < 3; i++) out.segment[i] = i < e.num_bases ? e.bases[i] : 0;
    // Segment 0 (VCN0 register block) must be present and inside the 1 MiB MMIO window (dword address < 0x100000).
    if (!out.segment[0] || out.segment[0] >= 0x100000) return Result::MissingIp;
    for (unsigned i = 1; i < 3; i++)
        if (out.segment[i] >= 0x100000) return Result::MissingIp;
    return Result::None;
}

size_t firmwareCandidates(Profile p, const char **out, size_t max) {
    static const char *const v4_0[] = { "amdgpu/vcn_4_0_0.bin", "amdgpu/vcn_4_0_2.bin", "amdgpu/vcn_4_0_4.bin" };
    static const char *const v4_0_5[] = { "amdgpu/vcn_4_0_5.bin", "amdgpu/vcn_4_0_6.bin" };
    const char *const *list = p == Profile::Vcn4_0 ? v4_0 : p == Profile::Vcn4_0_5 ? v4_0_5 : nullptr;
    const size_t n = p == Profile::Vcn4_0 ? 3 : p == Profile::Vcn4_0_5 ? 2 : 0;
    if (!out || !list) return 0;
    const size_t k = n < max ? n : max;
    for (size_t i = 0; i < k; i++) out[i] = list[i];
    return k;
}

// Compact SHA-256 (public domain style, no allocations) — enough to verify the firmware against the manifest.
void sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    static const uint32_t K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
    uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    auto rotr = [](uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); };
    uint8_t block[64];
    auto process = [&](const uint8_t *b) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)b[i*4]<<24 | (uint32_t)b[i*4+1]<<16 | (uint32_t)b[i*4+2]<<8 | b[i*4+3];
        for (int i = 16; i < 64; i++) {
            const uint32_t s0 = rotr(w[i-15],7) ^ rotr(w[i-15],18) ^ (w[i-15]>>3);
            const uint32_t s1 = rotr(w[i-2],17) ^ rotr(w[i-2],19) ^ (w[i-2]>>10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h[0],c=h[2],e=h[4],g=h[6],b0=h[1],d=h[3],f=h[5],h0=h[7];
        for (int i = 0; i < 64; i++) {
            const uint32_t S1 = rotr(e,6) ^ rotr(e,11) ^ rotr(e,25), ch = (e & f) ^ (~e & g);
            const uint32_t t1 = h0 + S1 + ch + K[i] + w[i];
            const uint32_t S0 = rotr(a,2) ^ rotr(a,13) ^ rotr(a,22), maj = (a & b0) ^ (a & c) ^ (b0 & c);
            const uint32_t t2 = S0 + maj;
            h0 = g; g = f; f = e; e = d + t1; d = c; c = b0; b0 = a; a = t1 + t2;
        }
        h[0]+=a; h[1]+=b0; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=h0;
    };
    size_t i = 0;
    for (; i + 64 <= len; i += 64) process(data + i);
    size_t rem = len - i;
    memset(block, 0, sizeof block);
    if (rem) memcpy(block, data + i, rem);
    block[rem] = 0x80;
    if (rem >= 56) { process(block); memset(block, 0, sizeof block); }
    const uint64_t bits = (uint64_t)len * 8;
    for (int k = 0; k < 8; k++) block[63 - k] = (uint8_t)(bits >> (8 * k));
    process(block);
    for (int k = 0; k < 8; k++) { out[k*4] = (uint8_t)(h[k] >> 24); out[k*4+1] = (uint8_t)(h[k] >> 16); out[k*4+2] = (uint8_t)(h[k] >> 8); out[k*4+3] = (uint8_t)h[k]; }
}

Result parseFirmware(const char *name, const uint8_t *data, size_t len, const uint8_t *expectedSha256, PhxVcnFirmwarePlan &out) {
    out = PhxVcnFirmwarePlan{};
    if (!data || len < 32) return Result::BadSize;
    auto le32 = [&](size_t off) { return (uint32_t)data[off] | (uint32_t)data[off+1] << 8 | (uint32_t)data[off+2] << 16 | (uint32_t)data[off+3] << 24; };
    const uint32_t sizeBytes = le32(0), headerBytes = le32(4), ucodeVersion = le32(8), ucodeSize = le32(12), ucodeOff = le32(16);
    if (sizeBytes != len || headerBytes < 32 || headerBytes > len) return Result::BadFirmware;
    if (!ucodeSize || ucodeOff < headerBytes || (uint64_t)ucodeOff + ucodeSize > len) return Result::BadFirmware;
    sha256(data, len, out.sha256);
    if (expectedSha256 && memcmp(expectedSha256, out.sha256, 32) != 0) return Result::BadFirmware;
    if (name) { strncpy(out.name, name, sizeof(out.name) - 1); }
    out.ucodeVersion = ucodeVersion; out.payloadOffset = ucodeOff; out.payloadBytes = ucodeSize; out.valid = true;
    return Result::None;
}

Result buildEnginePlan(uint32_t ringBytes, uint32_t ibBytes, PhxVcnEnginePlan &out) {
    out = PhxVcnEnginePlan{};
    if (!ringBytes || !ibBytes) return Result::BadPlan;
    uint64_t off = 0;
    auto place = [&](Allocation &a, uint64_t bytes) { off = alignUp(off, kAlign); a.offset = off; a.size = bytes; off += bytes; };
    place(out.stack, kStackBytes);
    place(out.context, kContextBytes);
    place(out.fwShared, kFwSharedBytes);
    place(out.ring, ringBytes);
    place(out.writeback, kWritebackBytes);
    place(out.fence, kFenceBytes);
    place(out.ib, ibBytes);
    out.totalBytes = alignUp(off, kAlign);
    out.valid = true;
    return Result::None;
}

bool planClearOf(const PhxVcnEnginePlan &plan, uint64_t base, const Region *forbidden, size_t count) {
    if (!plan.valid) return false;
    if (!forbidden) count = 0;
    if (base + plan.totalBytes < base) return false;   // overflow
    const Allocation *all[7] = { &plan.stack, &plan.context, &plan.fwShared, &plan.ring,
                                 &plan.writeback, &plan.fence, &plan.ib };
    for (int i = 0; i < 7; i++) {
        const uint64_t a0 = base + all[i]->offset, a1 = a0 + all[i]->size;
        if (a1 < a0) return false;
        for (size_t j = 0; j < count; j++) {
            const uint64_t b0 = forbidden[j].offset, b1 = b0 + forbidden[j].size;
            if (b1 < b0) return false;
            if (a0 < b1 && b0 < a1) return false;
        }
    }
    return true;
}

} // namespace vcn
} // namespace phx

