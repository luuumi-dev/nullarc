// phx_vcn_profile.h — VCN 4.0 profile selection, firmware plan and engine allocation plan (780M-Audit V2).
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "rdna3_ip_discovery.h"

namespace phx {
namespace vcn {

enum class Profile : uint8_t { Unsupported = 0, Vcn4_0, Vcn4_0_5 };
enum class Result : uint8_t { None, UnsupportedVersion, UnsupportedInstance, MissingIp, BadFirmware, BadSize, BadPlan };

struct ProfileInfo {
    Profile profile = Profile::Unsupported;
    uint8_t major = 0, minor = 0, revision = 0, instance = 0;
    uint32_t segment[3] = { 0, 0, 0 };   // dword segment bases from IP discovery (segment 0 = VCN0, 1 = VCN1, 2 = JPEG)
    bool valid() const { return profile != Profile::Unsupported; }
};

// Exact version match only (Linux amdgpu_discovery.c:2352-2366): 4.0.0/4.0.2/4.0.4 -> vcn_v4_0, 4.0.5/4.0.6 ->
// vcn_v4_0_5; 4.0.3 and everything else stays Unsupported until its own branch exists. Never derived from PCI id or GC.
Profile profileForVersion(uint8_t major, uint8_t minor, uint8_t revision);
const char *profileName(Profile p);
// First version accepts instance 0 only; any other instance is reported as UnsupportedInstance before any MMIO.
Result selectProfile(const rdna3::IpDiscoveryParser &disc, uint8_t instance, ProfileInfo &out);

// Candidate firmware names, in probe order (Linux amdgpu_vcn.c:98-114 vcn_4_0_0 / vcn_4_0_4 / vcn_4_0_5 style).
size_t firmwareCandidates(Profile p, const char **out, size_t max);

struct PhxVcnFirmwarePlan {
    char name[48] = {};
    uint32_t ucodeVersion = 0;    // raw ucode_version from the header, never rewritten
    uint32_t payloadOffset = 0;   // bytes from the start of the file
    uint32_t payloadBytes = 0;
    uint8_t sha256[32] = {};
    bool valid = false;
};

// Validates the amdgpu firmware header v1_0 (little-endian: size_bytes, header_size_bytes, ucode_version,
// ucode_size_bytes, ucode_off_bytes, reserved[3]; 32 bytes), the payload range and the build-manifest SHA-256.
Result parseFirmware(const char *name, const uint8_t *data, size_t len, const uint8_t *expectedSha256,
                     PhxVcnFirmwarePlan &out);
void sha256(const uint8_t *data, size_t len, uint8_t out[32]);

// Separate allocations for stack, context, FW shared, ring, write-back, fence and service IB; 4 KiB aligned,
// non-overlapping. Offsets are relative to the VCN allocation base; activation order is stack, context, fwShared,
// ring, writeback, fence, ib and a partial plan rolls back in reverse.
struct Allocation { uint64_t offset = 0, size = 0; };
struct PhxVcnEnginePlan {
    Allocation stack, context, fwShared, ring, writeback, fence, ib;
    uint64_t totalBytes = 0;
    bool valid = false;
};
Result buildEnginePlan(uint32_t ringBytes, uint32_t ibBytes, PhxVcnEnginePlan &out);

struct Region { uint64_t offset = 0, size = 0; };
// Checks every plan allocation against forbidden regions (TMR, framebuffer, active rings, previous generations)
// before anything is programmed. Returns true when the plan at 'base' is clear of all of them.
bool planClearOf(const PhxVcnEnginePlan &plan, uint64_t base, const Region *forbidden, size_t count);

} // namespace vcn
} // namespace phx
