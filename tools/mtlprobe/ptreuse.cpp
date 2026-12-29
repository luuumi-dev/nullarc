// One 4 KiB BO, sequential or simultaneous mappings, no GPU submissions.
// clang++ -std=c++17 -framework IOKit ptreuse.cpp -o ptreuse
#include <IOKit/IOKitLib.h>
#include <cstdio>
#include <cstring>
#include <sys/sysctl.h>
#include <initializer_list>
#include "../../src/phxbringup/PhxNativeABI.h"

static void poolStats(const char *phase) {
    uint64_t alloc = 0, freed = 0;
    size_t n = sizeof(alloc);
    if (!sysctlbyname("debug.phxb_pt_allocated", &alloc, &n, nullptr, 0) &&
        !sysctlbyname("debug.phxb_pt_returned", &freed, &n, nullptr, 0))
        printf("%s global_chunks allocated=%llu returned=%llu\n", phase,
               (unsigned long long)alloc, (unsigned long long)freed);
}

static int run(io_connect_t c, bool live) {
    uint64_t hello[] = {PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR}, out[4]{};
    uint32_t count = 4;
    if (IOConnectCallScalarMethod(c, PHXN_SEL_HELLO, hello, 2, out, &count)) return 2;
    phxn_gem_create_in req{4096,4096,PHX_AMDGPU_GEM_DOMAIN_GTT,0};
    count = 4;
    if (IOConnectCallMethod(c, PHXN_SEL_BOCREATE, nullptr, 0, &req, sizeof(req),
                            out, &count, nullptr, nullptr) || count != 4) return 3;
    phxn_gem_va v{};
    v.handle = out[0];
    v.map_size = 4096;
    int status = 0;
    unsigned held = 0;
    for (unsigned i = 0; i < 2048; ++i) {
        v.va_address = (1ull << 32) + (uint64_t(i) << 21);
        for (auto op : {PHX_AMDGPU_VA_OP_MAP, PHX_AMDGPU_VA_OP_UNMAP}) {
            if (live && op == PHX_AMDGPU_VA_OP_UNMAP) break;
            v.operation = op;
            auto kr = IOConnectCallMethod(c, PHXN_SEL_GEMVA, nullptr, 0, &v, sizeof(v),
                                          nullptr, nullptr, nullptr, nullptr);
            if (kr) {
                printf("completed=%u op=%u kr=0x%x\n", i, op, kr);
                status = 4;
                break;
            }
        }
        if (status) break;
        if (live) ++held;
    }
    if (live) {
        poolStats("mapped");
        printf("simultaneous=%u\n", held);
        v.operation = PHX_AMDGPU_VA_OP_UNMAP;
        while (held) {
            v.va_address = (1ull << 32) + (uint64_t(--held) << 21);
            if (IOConnectCallMethod(c, PHXN_SEL_GEMVA, nullptr, 0, &v, sizeof(v),
                                    nullptr, nullptr, nullptr, nullptr)) return 6;
        }
    }
    if (live) poolStats("unmapped");
    if (IOConnectCallScalarMethod(c, PHXN_SEL_BOFREE, out, 1, nullptr, nullptr)) return 5;
    if (!status) puts("completed=2048");
    return status;
}
int main(int argc, char **argv) {
    auto svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
    if (!svc) return 1;
    io_connect_t c = 0;
    auto kr = IOServiceOpen(svc, mach_task_self(), PHXN_UC_TYPE, &c);
    IOObjectRelease(svc);
    if (kr) return 1;
    poolStats("before");
    int rc = run(c, argc == 2 && !std::strcmp(argv[1], "live"));
    IOServiceClose(c);
    poolStats("closed");
    return rc;
}
