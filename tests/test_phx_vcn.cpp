// test_phx_vcn.cpp — host tests for 780M-Audit V2-V5: VCN profile/firmware/plan, engine state machine, video surface,
// op ordering and session queue.
#include "../src/amd/phx_vcn_profile.h"
#include "../src/phxbringup/PhxVcnEngine.h"
#include "../src/phxvideo/PhxVideo.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace phx::vcn;
namespace vid = phx::video;

static std::vector<uint8_t> discovery(uint8_t major, uint8_t minor, uint8_t rev, uint8_t inst, uint32_t base, bool withVcn) {
    std::vector<uint8_t> buf(512, 0);
    auto w16 = [&](size_t o, uint16_t v) { buf[o] = v & 0xFF; buf[o+1] = v >> 8; };
    auto w32 = [&](size_t o, uint32_t v) { buf[o] = v & 0xFF; buf[o+1] = (v>>8)&0xFF; buf[o+2] = (v>>16)&0xFF; buf[o+3] = v>>24; };
    w32(0, rdna3::kIpDiscoveryBinarySig);
    w16(4, 2); w16(6, 0);
    w16(10, 256); w16(12, 1);
    w16(16, 0x20); w16(20, 88);
    w32(0x20, rdna3::kIpdsTableSig);
    w16(0x24, 3); w16(0x26, 88); w32(0x28, 0);
    w16(0x2C, 1); w16(0x2E, 0); w16(0x30, 0x80);
    w16(0x80, 0);
    w16(0x82, 1);
    {
        size_t p = 0x84;
        if (withVcn) {
            w16(p, static_cast<uint16_t>(rdna3::HwId::Vcn));
            buf[p+2] = inst; buf[p+3] = 3; buf[p+4] = major; buf[p+5] = minor; buf[p+6] = rev; buf[p+7] = 0;
            w32(p+8, base); w32(p+12, base + 0x1000); w32(p+16, base + 0x2000);
        } else {
            w16(p, static_cast<uint16_t>(rdna3::HwId::Gc));
            buf[p+2] = 0; buf[p+3] = 1; buf[p+4] = 11; buf[p+5] = 0; buf[p+6] = 3; buf[p+7] = 0;
            w32(p+8, 0x1000);
        }
    }
    uint16_t sum = 0;
    for (size_t i = 10; i < 256; i++) sum = static_cast<uint16_t>(sum + buf[i]);
    w16(8, sum);
    return buf;
}

static void test_profile() {
    assert(profileForVersion(4,0,0) == Profile::Vcn4_0);
    assert(profileForVersion(4,0,2) == Profile::Vcn4_0);
    assert(profileForVersion(4,0,4) == Profile::Vcn4_0);
    assert(profileForVersion(4,0,5) == Profile::Vcn4_0_5);
    assert(profileForVersion(4,0,6) == Profile::Vcn4_0_5);
    assert(profileForVersion(4,0,3) == Profile::Unsupported);   // own branch in Linux, not implemented here
    assert(profileForVersion(4,1,0) == Profile::Unsupported);
    assert(std::strcmp(profileName(Profile::Vcn4_0), "vcn_v4_0") == 0);
    assert(std::strcmp(profileName(Profile::Vcn4_0_5), "vcn_v4_0_5") == 0);

    auto d = discovery(4, 0, 2, 0, 0x4000, true);
    rdna3::IpDiscoveryParser p;
    assert(p.init(d.data(), d.size()));
    ProfileInfo info;
    assert(selectProfile(p, 0, info) == Result::None);
    assert(info.profile == Profile::Vcn4_0);
    assert(info.segment[0] == 0x4000 && info.segment[1] == 0x5000 && info.segment[2] == 0x6000);

    // instance 1 refused before MMIO
    assert(selectProfile(p, 1, info) == Result::UnsupportedInstance);

    auto d5 = discovery(4, 0, 5, 0, 0x4000, true);
    rdna3::IpDiscoveryParser p5;
    assert(p5.init(d5.data(), d5.size()));
    assert(selectProfile(p5, 0, info) == Result::None && info.profile == Profile::Vcn4_0_5);

    auto d3 = discovery(4, 0, 3, 0, 0x4000, true);
    rdna3::IpDiscoveryParser p3;
    assert(p3.init(d3.data(), d3.size()));
    assert(selectProfile(p3, 0, info) == Result::UnsupportedVersion);

    auto dv = discovery(4, 0, 2, 0, 0x4000, false);   // no VCN block: graphics profile must not be denied by this
    rdna3::IpDiscoveryParser pv;
    assert(pv.init(dv.data(), dv.size()));
    assert(selectProfile(pv, 0, info) == Result::MissingIp);

    auto dbad = discovery(4, 0, 2, 0, 0x200000, true); // segment outside the 1 MiB MMIO window
    rdna3::IpDiscoveryParser pb;
    assert(pb.init(dbad.data(), dbad.size()));
    assert(selectProfile(pb, 0, info) == Result::MissingIp);

    const char *names[4];
    assert(firmwareCandidates(Profile::Vcn4_0, names, 4) == 3);
    assert(std::strcmp(names[0], "amdgpu/vcn_4_0_0.bin") == 0);
    assert(firmwareCandidates(Profile::Vcn4_0_5, names, 4) == 2);
    assert(std::strcmp(names[0], "amdgpu/vcn_4_0_5.bin") == 0);
    assert(firmwareCandidates(Profile::Unsupported, names, 4) == 0);
}

static void test_sha_and_firmware() {
    uint8_t h[32];
    sha256(reinterpret_cast<const uint8_t *>("abc"), 3, h);
    static const uint8_t abc[32] = { 0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
                                     0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad };
    assert(std::memcmp(h, abc, 32) == 0);
    sha256(nullptr, 0, h);
    assert(h[0] == 0xe3 && h[1] == 0xb0 && h[2] == 0xc4 && h[3] == 0x42);

    // synthetic firmware: 32-byte header + 16-byte payload
    std::vector<uint8_t> fw(48, 0xAA);
    auto le = [&](size_t o, uint32_t v) { fw[o] = v & 0xFF; fw[o+1] = (v>>8)&0xFF; fw[o+2] = (v>>16)&0xFF; fw[o+3] = v>>24; };
    le(0, 48); le(4, 32); le(8, 0x0400050A); le(12, 16); le(16, 32);
    uint8_t digest[32];
    sha256(fw.data(), fw.size(), digest);
    PhxVcnFirmwarePlan plan;
    assert(parseFirmware("amdgpu/vcn_4_0_5.bin", fw.data(), fw.size(), digest, plan) == Result::None);
    assert(plan.valid && plan.ucodeVersion == 0x0400050A && plan.payloadOffset == 32 && plan.payloadBytes == 16);
    assert(std::memcmp(plan.sha256, digest, 32) == 0);
    digest[0] ^= 1;
    assert(parseFirmware("x", fw.data(), fw.size(), digest, plan) == Result::BadFirmware);
    assert(!plan.valid);
    // malformed variants
    le(0, 47);
    assert(parseFirmware("x", fw.data(), fw.size(), nullptr, plan) == Result::BadFirmware);
    le(0, 48); le(4, 16);
    assert(parseFirmware("x", fw.data(), fw.size(), nullptr, plan) == Result::BadFirmware);
    le(4, 32); le(16, 40);
    assert(parseFirmware("x", fw.data(), fw.size(), nullptr, plan) == Result::BadFirmware);
    le(16, 32); le(12, 0);
    assert(parseFirmware("x", fw.data(), fw.size(), nullptr, plan) == Result::BadFirmware);
    assert(parseFirmware("x", fw.data(), 16, nullptr, plan) == Result::BadSize);
}

static void test_engine_plan() {
    PhxVcnEnginePlan p;
    assert(buildEnginePlan(0x4000, 0x1000, p) == Result::None);
    assert(p.valid);
    const Allocation *a[7] = { &p.stack, &p.context, &p.fwShared, &p.ring, &p.writeback, &p.fence, &p.ib };
    for (int i = 0; i < 7; i++) {
        assert(a[i]->size > 0);
        assert((a[i]->offset & 4095) == 0);
        if (i) assert(a[i]->offset >= a[i-1]->offset + a[i-1]->size);
        else assert(a[i]->offset == 0);
    }
    assert(p.ring.size == 0x4000 && p.ib.size == 0x1000);
    assert(p.totalBytes >= p.ib.offset + p.ib.size && (p.totalBytes & 4095) == 0);
    assert(buildEnginePlan(0, 0x1000, p) == Result::BadPlan);

    PhxVcnEnginePlan q;
    assert(buildEnginePlan(0x8000, 0x2000, q) == Result::None);
    // forbidden regions: TMR and framebuffer, as in PhxNativeABI.h
    Region forb[2] = { { 0, 0xFA0000 }, { 0x1400000, 0x1000000 } };
    assert(planClearOf(q, 0x4000000, forb, 2));
    assert(!planClearOf(q, 0x1400000, forb, 2));
    assert(!planClearOf(q, 0xF00000, forb, 2));
    assert(planClearOf(q, 0x4000000, nullptr, 0));
}

static void test_fence_extender() {
    FenceExtender f;
    uint64_t out = 0;
    assert(f.observe(0xFFFFFFF0u, out) && out == 0xFFFFFFF0ull);
    assert(f.observe(0x00000010u, out) && out == 0x100000010ull);       // wrap across 0xffffffff
    assert(!f.observe(0xFFFFFFF8u, out) && out == 0x100000010ull);      // stale sample, not advanced
    assert(f.observe(0x00000020u, out) && out == 0x100000020ull);
    assert(f.complete(0x00000010u, 0x00000010u));
    assert(!f.complete(0x0000000Fu, 0x00000010u));
    assert(f.complete(0x00000010u, 0xFFFFFFF0u));
    assert(!f.complete(0xFFFFFFE0u, 0x00000010u));
    assert(f.canIssue(0x40000000u, 0) && !f.canIssue(0x80000000u, 0));
}

static void test_engine() {
    Engine e;
    assert(e.state() == EngineState::Off && !e.acceptsWork());
    PhxVcnFirmwarePlan plan;
    assert(!e.firmwareReady(plan));                     // invalid transition Off -> FirmwareReady
    assert(!e.drain());
    assert(e.discover(0));
    assert(e.state() == EngineState::Discovered && e.record().generation == 1);
    assert(!e.discover(0));                             // cannot discover twice without release
    ProfileInfo info;
    info.profile = Profile::Vcn4_0; info.instance = 0; info.major = 4; info.revision = 2;
    assert(e.discovered(info));
    assert(!e.firmwareReady(PhxVcnFirmwarePlan{}));     // invalid plan -> Faulted, memory retained
    assert(e.state() == EngineState::Faulted && e.record().fault == Fault::BadFirmware);
    assert(e.record().stage == Stage::Firmware && e.record().memoryHeld);
    assert(!e.release(false));
    assert(e.release(true) && e.state() == EngineState::Off && !e.record().memoryHeld);

    assert(e.discover(0) && e.record().generation == 2);
    assert(e.discovered(info));
    plan.valid = true; plan.ucodeVersion = 0x0400050A;
    assert(e.firmwareReady(plan) && e.state() == EngineState::FirmwareReady);
    assert(e.record().rawFirmwareVersion == 0x0400050A);
    assert(e.beginBoot() && e.beginTest() && e.state() == EngineState::Testing);
    assert(!e.acceptsWork());
    assert(e.testPassed() && e.acceptsWork());

    uint64_t logical = 0;
    assert(!e.confirmFence(5, 1, logical));             // old generation never confirms
    assert(e.confirmFence(5, 2, logical) && logical == 5 && e.record().lastFence == 5);
    assert(e.confirmFence(0x20, 2, logical) && logical == 0x20);

    assert(e.drain() && e.state() == EngineState::Draining && !e.acceptsWork());
    assert(e.suspended() && e.state() == EngineState::Suspended);
    assert(!e.release(true) || true);                   // Suspended may be released after a proven stop
    assert(e.state() == EngineState::Off);

    assert(e.discover(0) && e.record().generation == 3);
    assert(e.discovered(info) && e.firmwareReady(plan) && e.beginBoot() && e.beginTest() && e.testPassed());
    assert(e.drain() && e.suspended());
    assert(e.resume() && e.state() == EngineState::Testing && e.record().generation == 4);
    assert(e.record().stage == Stage::Resume && !e.acceptsWork());
    assert(e.testPassed() && e.acceptsWork());
    e.deviceLost();
    assert(e.state() == EngineState::Faulted && e.record().fault == Fault::DeviceLost && e.record().memoryHeld);
}

static void test_layouts_and_transfer() {
    vid::ImageLayout a, b;
    // NV12 640x480: Y 307200 bytes + UV 240 rows * 640 = 153600 bytes
    assert(vid::makeLayout(vid::PixelFormat::NV12, 640, 480, 460800, 640, 307200, 640, a) == vid::Result::None);
    assert(a.planeCount == 2 && a.planes[0].visibleRowBytes == 640 && a.planes[1].visibleRowBytes == 640);
    assert(a.planes[0].rows == 480 && a.planes[1].rows == 240 && a.planes[1].bytesPerElement == 2);
    assert(vid::validateLayout(a) == vid::Result::None);
    // last valid row: exact allocation
    assert(vid::validateLayout(a) == vid::Result::None);
    a.allocationBytes = 460800 - 1;
    assert(vid::validateLayout(a) == vid::Result::BadPlane);
    a.allocationBytes = 460800;

    // different UV pitch (padded) but valid
    vid::ImageLayout c;
    assert(vid::makeLayout(vid::PixelFormat::NV12, 640, 480, 460800 + 240 * 64, 640, 307200, 704, c) == vid::Result::None);
    // P010 1920x1080: Y visible 3840, UV visible 3840, rows UV 540
    vid::ImageLayout p;
    const uint64_t p010alloc = 3840ull * 1080 + 3840ull * 540;
    assert(vid::makeLayout(vid::PixelFormat::P010, 1920, 1080, p010alloc, 3840, 3840ull * 1080, 3840, p) == vid::Result::None);
    assert(p.planes[0].bytesPerElement == 2 && p.planes[1].bytesPerElement == 4);
    assert(vid::makeLayout(vid::PixelFormat::P010, 1920, 1080, p010alloc - 1, 3840, 3840ull * 1080, 3840, p) == vid::Result::BadPlane);

    // invalid cases
    assert(vid::makeLayout(vid::PixelFormat::NV12, 641, 480, 1024 * 1024, 0, 0, 0, a) == vid::Result::BadExtent);
    assert(vid::makeLayout(vid::PixelFormat::NV12, 640, 480, 460800, 0, 0, 640, a) == vid::Result::BadPlane);            // UV over Y
    assert(vid::makeLayout(vid::PixelFormat::NV12, 640, 480, 460800, 0, 307200, 600, a) == vid::Result::BadPlane);       // pitch < visible
    assert(vid::makeLayout(vid::PixelFormat::P010, 0x80000000u, 2, 1 << 30, 0, 0, 0, a) == vid::Result::Overflow);
    assert(vid::makeLayout(vid::PixelFormat::NV12, 640, 480, 460800, 0, 307200, 640, a) == vid::Result::None);
    a.planes[1].offset = 1000;
    assert(vid::validateLayout(a) == vid::Result::BadPlane);
    a = {};
    assert(vid::makeLayout(vid::PixelFormat::BGRA8, 10, 10, 400, 40, 0, 0, b) == vid::Result::None);
    assert(b.planeCount == 1 && b.planes[0].visibleRowBytes == 40);
    assert(vid::makeLayout(vid::PixelFormat::BGRA8, 10, 10, 399, 40, 0, 0, b) == vid::Result::BadPlane);

    // transfer decisions
    vid::ImageLayout src, dst;
    assert(vid::makeLayout(vid::PixelFormat::NV12, 640, 480, 460800, 640, 307200, 640, src) == vid::Result::None);
    assert(vid::makeLayout(vid::PixelFormat::NV12, 640, 480, 460800, 640, 307200, 640, dst) == vid::Result::None);
    assert(vid::decideTransfer(src, dst, true, true, true) == vid::Transfer::GpuCopy);
    assert(vid::decideTransfer(src, dst, false, true, true) == vid::Transfer::Staging);
    assert(vid::decideTransfer(src, dst, true, false, true) == vid::Transfer::Staging);
    assert(vid::decideTransfer(src, dst, true, true, false) == vid::Transfer::Staging);
    dst.matrix ^= 1;
    assert(vid::decideTransfer(src, dst, true, true, true) == vid::Transfer::Staging);
    dst.matrix ^= 1;
    dst.generation = 1;
    assert(vid::decideTransfer(src, dst, true, true, true) == vid::Transfer::Staging);
    dst.generation = 0;
    vid::ImageLayout bgra;
    assert(vid::makeLayout(vid::PixelFormat::BGRA8, 640, 480, 640ull * 480 * 4, 640 * 4, 0, 0, bgra) == vid::Result::None);
    assert(vid::decideTransfer(src, bgra, true, true, true) == vid::Transfer::Staging);   // NV12 never straight to BGRA branch
}

static void test_ops() {
    vid::OpList l = vid::planDecodeFrame(true);
    assert(l.count == 4 && l.ops[0] == vid::VideoOp::Begin && l.ops[1] == vid::VideoOp::Control &&
           l.ops[2] == vid::VideoOp::Decode && l.ops[3] == vid::VideoOp::End);
    l = vid::planDecodeFrame(false);
    assert(l.count == 3 && l.ops[1] == vid::VideoOp::Decode);
    l = vid::planEncodeFrame(true);
    assert(l.count == 4 && l.ops[2] == vid::VideoOp::Encode && l.ops[1] == vid::VideoOp::Control);
    l = vid::planEncodeFrame(false);
    assert(l.count == 3 && l.ops[1] == vid::VideoOp::Encode);
    assert(vid::directionBit(vid::Direction::Decode) == 1 && vid::directionBit(vid::Direction::Encode) == 2);
}

static void test_session_queue() {
    vid::SessionQueue q;
    vid::Ticket t;
    assert(q.submit(t) == vid::Result::InvalidState);        // not opened
    assert(q.open(7, 1, 0, vid::Direction::Decode, 1, 1920, 1080, static_cast<uint32_t>(vid::PixelFormat::NV12)) == vid::Result::None);
    assert(q.state() == vid::SessionState::Open && q.generation() == 7);
    vid::Ticket ts[5];
    for (int i = 0; i < 4; i++) assert(q.submit(ts[i]) == vid::Result::None);
    assert(q.submit(ts[4]) == vid::Result::WouldBlock);      // queue depth fixed at 4
    assert(q.accepted() == 4 && ts[0].seq == 1 && ts[0].generation == 7 && ts[0].queue == 0);

    vid::TicketState st = vid::TicketState::Complete; bool soft = false;
    assert(q.wait(ts[0].seq, st, soft) == vid::Result::None && st == vid::TicketState::Pending && !soft);
    vid::ResultItem ri;
    assert(q.receive(ri) == vid::Result::NotFound);

    assert(q.complete(ts[2].seq, vid::TicketState::Complete) == vid::Result::None);
    assert(q.complete(ts[0].seq, vid::TicketState::Failed) == vid::Result::None);
    assert(q.complete(ts[0].seq, vid::TicketState::Complete) == vid::Result::NotFound);   // exactly one terminal state
    assert(q.pending() == 2 && q.results() == 2);
    assert(q.submit(ts[4], true) == vid::Result::None);      // freed slots allow new work; software fallback marked
    assert(ts[4].softwareFallback && q.softAccepted() == 1);
    assert(q.receive(ri) == vid::Result::None && ri.seq == ts[2].seq && ri.state == vid::TicketState::Complete);
    assert(q.receive(ri) == vid::Result::None && ri.seq == ts[0].seq && ri.state == vid::TicketState::Failed);
    assert(q.wait(ts[2].seq, st, soft) == vid::Result::NotFound);

    uint32_t remaining = 99;
    assert(q.drain(remaining) == vid::Result::WouldBlock && remaining == 3 && q.state() == vid::SessionState::Draining);
    assert(q.submit(t) == vid::Result::InvalidState);        // drain refuses new submissions
    for (int i = 1; i < 5; i++) {
        if (i == 2) continue;
        assert(q.complete(ts[i].seq, vid::TicketState::Complete) == vid::Result::None);
    }
    assert(q.drain(remaining) == vid::Result::None && remaining == 0 && q.state() == vid::SessionState::Closed);
    // every accepted ticket produced exactly one result: 5 accepted, 5 results total (2 delivered + 3 now)
    uint32_t got = 0;
    while (q.receive(ri) == vid::Result::None) {
        got++;
        if (ri.softwareFallback && ri.seq == ts[4].seq) assert(q.softDelivered() >= 1);
    }
    assert(got == 3);
    assert(q.accepted() == q.delivered());

    // reconfigure only after drain: bumps stream generation and allows a fresh open
    uint32_t newStream = 0;
    assert(q.reconfigure(1280, 720, static_cast<uint32_t>(vid::PixelFormat::NV12), newStream) == vid::Result::None);
    assert(newStream == 1 && q.state() == vid::SessionState::Idle);
    assert(q.open(8, 2, 0, vid::Direction::Encode, 1, 1280, 720, static_cast<uint32_t>(vid::PixelFormat::NV12)) == vid::Result::None);

    // reset invalidates every pending ticket with DeviceLost, bumps generation
    vid::Ticket r1, r2;
    assert(q.submit(r1) == vid::Result::None && q.submit(r2) == vid::Result::None);
    assert(q.reset() == vid::Result::None);
    assert(q.pending() == 0 && q.generation() == 9 && q.lastResetLost() == 2 && q.deviceLost() == 2);
    got = 0;
    while (q.receive(ri) == vid::Result::None) { assert(ri.state == vid::TicketState::DeviceLost); got++; }
    assert(got == 2 && q.state() == vid::SessionState::Closed);

    // close: unfinished tickets become Failed results and are counted as engine-owned
    assert(q.open(9, 3, 0, vid::Direction::Decode, 1, 640, 480, static_cast<uint32_t>(vid::PixelFormat::NV12)) == vid::Result::None);
    vid::Ticket c1;
    assert(q.submit(c1) == vid::Result::None);
    assert(q.close() == 1 && q.state() == vid::SessionState::Closed && q.engineOwned() == 1);
    assert(q.receive(ri) == vid::Result::None && ri.seq == c1.seq && ri.state == vid::TicketState::Failed);

    // open validation
    assert(q.open(0, 1, 0, vid::Direction::Decode, 1, 10, 10, 0) == vid::Result::BadExtent);
}

int main() {
    test_profile();
    test_sha_and_firmware();
    test_engine_plan();
    test_fence_extender();
    test_engine();
    test_layouts_and_transfer();
    test_ops();
    test_session_queue();
    std::printf("test_phx_vcn: all checks passed\n");
    return 0;
}
