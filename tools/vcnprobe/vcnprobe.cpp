// vcnprobe — host-side VCN planning tool (780M-Audit V2/V4). No hardware access: it verifies the profile
// mapping, a firmware file's header/SHA-256 and the engine allocation plan before anything is deployed.
//
// usage:
//   vcnprobe profile <major> <minor> <revision>
//   vcnprobe fw <file> [expected-sha256-hex]
//   vcnprobe plan <ring-bytes> <ib-bytes> [base-offset]
#include "../../src/amd/phx_vcn_profile.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace phx::vcn;

static int usage() {
    std::fprintf(stderr, "usage: vcnprobe profile <maj> <min> <rev> | fw <file> [sha256] | plan <ring> <ib> [base]\n");
    return 2;
}

static bool hex32(const char *s, uint8_t out[32]) {
    if (std::strlen(s) != 64) return false;
    for (int i = 0; i < 32; i++) {
        auto hv = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int hi = hv(s[i * 2]), lo = hv(s[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>(hi << 4 | lo);
    }
    return true;
}

int main(int argc, char **argv) {
    if (argc < 2) return usage();
    if (!std::strcmp(argv[1], "profile")) {
        if (argc != 5) return usage();
        const long mj = std::strtol(argv[2], nullptr, 0), mn = std::strtol(argv[3], nullptr, 0),
                   rv = std::strtol(argv[4], nullptr, 0);
        if (mj < 0 || mj > 255 || mn < 0 || mn > 255 || rv < 0 || rv > 255) return 2;
        const Profile p = profileForVersion(static_cast<uint8_t>(mj), static_cast<uint8_t>(mn), static_cast<uint8_t>(rv));
        std::printf("%u.%u.%u -> %s\n", static_cast<unsigned>(mj), static_cast<unsigned>(mn),
                    static_cast<unsigned>(rv), profileName(p));
        return p == Profile::Unsupported ? 1 : 0;
    }
    if (!std::strcmp(argv[1], "fw")) {
        if (argc != 3 && argc != 4) return usage();
        FILE *f = std::fopen(argv[2], "rb");
        if (!f) { std::perror(argv[2]); return 1; }
        std::vector<uint8_t> data;
        uint8_t buf[4096];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) data.insert(data.end(), buf, buf + n);
        std::fclose(f);
        uint8_t expect[32];
        const uint8_t *exp = nullptr;
        if (argc == 4) {
            if (!hex32(argv[3], expect)) { std::fprintf(stderr, "bad sha256 hex\n"); return 2; }
            exp = expect;
        }
        PhxVcnFirmwarePlan plan;
        const Result r = parseFirmware(argv[2], data.data(), data.size(), exp, plan);
        if (r != Result::None) {
            std::printf("rejected (result %u)\n", static_cast<unsigned>(r));
            return 1;
        }
        std::printf("name=%s ucode_version=0x%08x payload_off=%u payload_bytes=%u sha256=", plan.name,
                    plan.ucodeVersion, plan.payloadOffset, plan.payloadBytes);
        for (int i = 0; i < 32; i++) std::printf("%02x", plan.sha256[i]);
        std::printf("\n");
        return 0;
    }
    if (!std::strcmp(argv[1], "plan")) {
        if (argc != 4 && argc != 5) return usage();
        const unsigned long ring = std::strtoul(argv[2], nullptr, 0), ib = std::strtoul(argv[3], nullptr, 0);
        const unsigned long long base = argc == 5 ? std::strtoull(argv[4], nullptr, 0) : 0x4000000ull;
        PhxVcnEnginePlan p;
        if (buildEnginePlan(ring, ib, p) != Result::None) { std::printf("bad plan\n"); return 1; }
        const Allocation *a[7] = { &p.stack, &p.context, &p.fwShared, &p.ring, &p.writeback, &p.fence, &p.ib };
        const char *names[7] = { "stack", "context", "fwShared", "ring", "writeback", "fence", "ib" };
        for (int i = 0; i < 7; i++)
            std::printf("%-9s off=0x%05llx size=0x%05llx\n", names[i],
                        static_cast<unsigned long long>(a[i]->offset), static_cast<unsigned long long>(a[i]->size));
        std::printf("total=0x%llx base=0x%llx\n", static_cast<unsigned long long>(p.totalBytes), base);
        // Fixed forbidden ranges from src/phxbringup/PhxNativeABI.h: console framebuffer and TMR.
        Region forb[2] = { { 0, 0xFA0000 }, { 0x1400000, 0x1000000 } };
        const bool clear = planClearOf(p, base, forb, 2);
        std::printf("clear_of_framebuffer_and_tmr=%s\n", clear ? "yes" : "NO");
        return clear ? 0 : 1;
    }
    return usage();
}
