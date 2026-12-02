//
//  test_phx_vcn_session.cpp — the VCN 4.0 unified-queue decode session against Mesa's command layout.
//
//  CPU only. A fake Transport owns plain memory and a deterministic clock; no register, ring or
//  device exists here. The create IB is compared dword by dword with an independent transcription of
//  Mesa's ac_vcn_sq_header + add_ib_decode_buffer + vcn_build_create_cmd; the decode IB and the
//  embedded buffer are checked field by field against vcn_build_decode_cmd (TIER2); the session's
//  state machine, sticky faults and wait budget are exercised with the fake clock.
//
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "vcn/phx_vcn_session.h"

using namespace phx_vcn;
using namespace phx_vcn_msg;

// ---- a fake device ----
struct FakeTransport final : Transport {
    struct Entry {
        Buffer buf;
        std::vector<uint8_t> mem;
        bool live = true;
    };
    std::vector<Entry> entries;
    uint32_t nextHandle = 1;
    uint64_t nextVa = 0x8000000000ull;
    uint64_t clockMs = 0;
    // Completion: seq -> retire-at (clock ms). Anything absent retires immediately.
    std::vector<std::pair<uint32_t, uint64_t>> retireAt;
    std::vector<std::vector<uint32_t>> submitted;
    int submitError = 0;
    int completeError = 0;
    size_t failAllocateAfter = SIZE_MAX;
    size_t allocations = 0;
    size_t releases = 0;

    Buffer allocate(uint64_t size, uint32_t alignment) override {
        if (allocations++ >= failAllocateAfter)
            return Buffer{};
        Entry e;
        e.mem.assign(static_cast<size_t>(size) + alignment + 64, 0xcc);
        const uintptr_t raw = reinterpret_cast<uintptr_t>(e.mem.data()) + 64;
        const uintptr_t alignedCpu = (raw + alignment - 1) & ~uintptr_t(alignment - 1);
        e.buf.cpu = reinterpret_cast<uint8_t *>(alignedCpu);
        e.buf.va = (nextVa + alignment - 1) & ~uint64_t(alignment - 1);
        nextVa = e.buf.va + size + 4096;
        e.buf.size = size;
        e.buf.handle = nextHandle++;
        entries.push_back(std::move(e));
        return entries.back().buf;
    }
    void release(const Buffer &b) override {
        for (auto &e : entries)
            if (e.buf.handle == b.handle && e.live) {
                e.live = false;
                releases++;
                return;
            }
        assert(b.handle == 0 && "release of an unknown buffer");
    }
    void flushCpuWrites(const Buffer &, uint64_t, uint64_t) override {}
    int submit(const uint32_t *ib, uint32_t dwords, uint32_t &seqOut) override {
        if (submitError)
            return submitError;
        submitted.emplace_back(ib, ib + dwords);
        seqOut = static_cast<uint32_t>(submitted.size());
        return 0;
    }
    // A submitted IB retires `delay` polls later; the fake clock advances one ms per poll.
    std::vector<uint32_t> pending;   // seq -> remaining polls
    int isComplete(uint32_t seq) override {
        if (completeError)
            return completeError;
        if (seq == 0 || seq > submitted.size())
            return -EINVAL;
        clockMs++;   // polling costs a millisecond, like a real device read does
        if (seq < pending.size() && pending[seq] > 0) {
            pending[seq]--;
            return 0;
        }
        return 1;
    }
    uint64_t nowMs() override { return clockMs; }
    void sleepMs(uint32_t ms) override { clockMs += ms; }
    void setDelay(uint32_t seq, uint32_t polls) {
        if (pending.size() <= seq)
            pending.resize(seq + 1);
        pending[seq] = polls;
    }
    const uint8_t *cpuOf(const Buffer &b) const {
        for (auto &e : entries)
            if (e.buf.handle == b.handle)
                return e.buf.cpu;
        return nullptr;
    }
};

static SessionParams h264(uint32_t w = 1920, uint32_t h = 1080, uint32_t refs = 4) {
    SessionParams p;
    p.codec = Codec::H264;
    p.maxWidth = w;
    p.maxHeight = h;
    p.maxNumRef = refs;
    p.streamHandle = 0x1234;
    return p;
}

static Surface surface(uint64_t va, uint32_t pitch, uint32_t height, uint32_t slice) {
    Surface s;
    s.lumaVa = va;
    s.chromaVa = va + slice;
    s.lumaPitch = pitch;
    s.chromaPitch = pitch;
    s.alignedHeight = height;
    s.chromaAlignedHeight = height / 2;
    s.sliceSize = slice;
    s.totalSize = slice;
    s.chromaTotalSize = slice / 2;
    s.swizzleMode = 4;
    s.tileSwizzle = 3;
    s.chromaTileSwizzle = 5;
    return s;
}

// ---- 1. sizing against Mesa's arithmetic ----
static void testSizing() {
    assert(sessionContextSize() == 128u * 1024u);
    // AVC 1920x1080, 4 refs: width_in_mb 120, height_in_mb align(68, 2) = 68, 120*68*192 = 1566720,
    // align(1566720, 256) = 1566720, * 4
    assert(hwContextSize(h264()) == 4u * 1566720u);
    // height_in_mb is rounded up to an even number: 1088/16 = 68 already even; 720 -> 45 -> 46
    assert(hwContextSize(h264(1280, 720, 1)) == 80u * 46u * 192u);
    // 400x224: width_in_mb 25, height_in_mb align(14, 2) = 14, 25 * 14 * 192 = 67200, which is NOT a
    // multiple of 256 (67200 = 262 * 256 + 128). Mesa aligns the per-reference size to 256, so each
    // reference costs 67328 and the alignment happens BEFORE the multiplication by max_num_ref.
    assert(25u * 14u * 192u == 67200u && 67200u % 256u == 128u);
    assert(hwContextSize(h264(400, 224, 1)) == 67328u);
    assert(hwContextSize(h264(400, 224, 3)) == 3u * 67328u);
    // 720x480: 45 * 30 * 192 = 259200 (= 1012 * 256 + 128) -> 259328 per reference
    assert(hwContextSize(h264(720, 480, 2)) == 2u * 259328u);
    SessionParams hevc = h264(1920, 1080, 4);
    hevc.codec = Codec::Hevc;
    // ((1920+255)/16) * ((1080+255)/16) * 16 * 4 + 52*1024 = 135 * 83 * 64 + 53248
    assert(hwContextSize(hevc) == 135u * 83u * 16u * 4u + 52u * 1024u);

    // get_embedded_size, VCN 4: 256 + decode(188) + dynDPB(168) + drm(68) + keyblob(164) + codec,
    // aligned to 256, then the IT table. No feedback area and no subsample area before it.
    assert(embeddedDecodeOffset() == 256);
    assert(embeddedDpbOffset() == 256 + 188 + 68 + 164);
    assert(embeddedCodecOffset() == embeddedDpbOffset() + 168);
    // AVC: 256 + 188 + 168 + 232 + 1124 = 1968 -> 2048; + AvcIts 224
    assert(embeddedItOffset(h264()) == 2048);
    assert(embeddedSize(h264()) == 2048 + 224);
    // HEVC: 256 + 188 + 168 + 232 + 296 = 1140 -> 1280; + HevcIts 992
    assert(embeddedItOffset(hevc) == 1280);
    assert(embeddedSize(hevc) == 1280 + 992);
}

// ---- 2. the create IB, dword by dword ----
static void testCreate() {
    const uint32_t cap = kMaxCreateCmdDwords;
    std::vector<uint32_t> ib(cap, 0xdeadbeef);
    std::vector<uint8_t> emb(4096, 0x5a);
    const uint64_t sessionVa = 0x8000123400ull;   // 4 KiB aligned
    const uint64_t embeddedVa = 0x8000567800ull; // 256 aligned
    const BuildResult r = buildCreateCommand(h264(1920, 1080, 16), sessionVa, embeddedVa, emb.data(),
                                              static_cast<uint32_t>(emb.size()), ib.data(), cap);
    assert(r.status == 0 && r.msgBytes == 56);

    // Mesa ac_vcn_sq_header: engine-info package of 16 bytes, type decode, size back-filled.
    assert(ib[0] == kEngineInfoSize);    // 0x10
    assert(ib[1] == kEngineInfo);        // 0x30000001
    assert(ib[2] == kEngineTypeDecode);  // 3
    // add_ib_decode_buffer: package_size = sizeof(rvcn_decode_buffer_t) + 8, type 1
    assert(ib[4] == sizeof(DecodeBuffer) + sizeof(DecodeIbPackage));
    assert(ib[5] == kIbParamDecodeBuffer);
    const DecodeBuffer &db = *reinterpret_cast<const DecodeBuffer *>(&ib[6]);
    assert(sizeof(DecodeBuffer) == 132);
    // vcn_build_create_cmd: session context, then the message buffer
    assert(db.sessionContexBufferAddressLo == static_cast<uint32_t>(sessionVa));
    assert(db.sessionContexBufferAddressHi == static_cast<uint32_t>(sessionVa >> 32));
    assert(db.msgBufferAddressLo == static_cast<uint32_t>(embeddedVa));
    assert(db.msgBufferAddressHi == static_cast<uint32_t>(embeddedVa >> 32));
    assert(db.validBufFlag == (kFlagSessionContext | kFlagMsgBuffer));
    assert(db.bitstreamBufferAddressLo == 0 && db.dpbBufferAddressLo == 0 && db.targetBufferAddressLo == 0);
    // ac_vcn_sq_tail: (end - &ib[3] + 3) * 4. end = 6 + 33 = 39 dwords -> (39 - 3 + 3) * 4
    assert(r.ibDwords == 39);
    assert(ib[3] == (39 - 3 + 3) * 4);
    assert(ib[cap - 1] == 0xdeadbeef && ib[40] == 0xdeadbeef);   // nothing written past the IB

    // the create message at offset 0 of the embedded buffer
    const MessageHeader &h = *reinterpret_cast<const MessageHeader *>(emb.data());
    const MessageCreate &c = *reinterpret_cast<const MessageCreate *>(emb.data() + sizeof(MessageHeader));
    assert(h.headerSize == 40 && h.totalSize == 56 && h.numBuffers == 1);
    assert(h.msgType == kMsgCreate && h.streamHandle == 0x1234 && h.statusReportFeedbackNumber == 0);
    assert(h.index[0].messageId == kMessageCreate && h.index[0].offset == 40);
    assert(h.index[0].size == 16 && h.index[0].filled == 0);
    assert(c.streamType == kCodecH264Perf && c.sessionFlags == 0);
    assert(c.widthInSamples == 1920 && c.heightInSamples == 1080);
    assert(emb[56] == 0x5a);   // only header + create were written

    // HEVC names the other stream type
    SessionParams hevc = h264();
    hevc.codec = Codec::Hevc;
    assert(buildCreateCommand(hevc, sessionVa, embeddedVa, emb.data(), static_cast<uint32_t>(emb.size()),
                              ib.data(), cap).status == 0);
    assert(c.streamType == kCodecH265);
}

// ---- 3. the decode IB and embedded buffer ----
static Picture avcPicture() {
    Picture pic;
    pic.width = 1920;
    pic.height = 1080;
    pic.bitstreamVa = 0x8100000000ull;
    pic.bitstreamSize = 12345;
    pic.target = surface(0x8200000000ull, 1920, 1088, 1920u * 1088u);
    static const Surface refs[2] = {surface(0x8300000000ull, 1920, 1088, 1920u * 1088u),
                                    surface(0x8400000000ull, 1920, 1088, 1920u * 1088u)};
    static const uint32_t ids[2] = {5, 9};
    pic.refs = refs;
    pic.refIds = ids;
    pic.numRefs = 2;
    pic.dpbArraySize = 16;
    pic.curId = 5;
    static MessageAvc msg{};
    msg.frameNum = 77;
    memset(msg.refFrameList, 0xff, sizeof(msg.refFrameList));
    // Slot 9 is the active reference at ref_frame_list[0]; slot 5 is the current picture (curId).
    msg.refFrameList[0] = 9;
    static AvcIts its{};
    for (auto &v : its.scalingList4x4)
        for (auto &x : v)
            x = 16;
    pic.avc = &msg;
    pic.avcIts = &its;
    return pic;
}

static void testDecode() {
    const SessionParams p = h264(1920, 1080, 16);
    const uint32_t cap = kMaxDecodeCmdDwords;
    std::vector<uint32_t> ib(cap, 0xdeadbeef);
    std::vector<uint8_t> emb(embeddedSize(p), 0xee);
    const uint64_t sessionVa = 0x8000123400ull;
    const uint64_t embeddedVa = 0x8000567800ull;
    const Picture pic = avcPicture();
    const BuildResult r = buildDecodeCommand(p, pic, sessionVa, embeddedVa, emb.data(),
                                             static_cast<uint32_t>(emb.size()), ib.data(), cap);
    assert(r.status == 0);

    // --- the embedded buffer ---
    const uint8_t *e = emb.data();
    const MessageHeader &h = *reinterpret_cast<const MessageHeader *>(e);
    // header, then one index entry per extra message, directly after the header
    const MessageIndex &iCodec = *reinterpret_cast<const MessageIndex *>(e + 40);
    const MessageIndex &iDpb = *reinterpret_cast<const MessageIndex *>(e + 56);
    const MessageDecode &d = *reinterpret_cast<const MessageDecode *>(e + embeddedDecodeOffset());
    const MessageDynamicDpb &dpb = *reinterpret_cast<const MessageDynamicDpb *>(e + embeddedDpbOffset());
    const MessageAvc &avc = *reinterpret_cast<const MessageAvc *>(e + embeddedCodecOffset());
    const AvcIts &its = *reinterpret_cast<const AvcIts *>(e + embeddedItOffset(p));

    assert(h.headerSize == 40 && h.msgType == kMsgDecode && h.streamHandle == 0x1234);
    assert(h.numBuffers == 3);
    assert(h.totalSize == embeddedCodecOffset() + sizeof(MessageAvc));
    assert(h.index[0].messageId == kMessageDecode && h.index[0].offset == 256);
    assert(h.index[0].size == sizeof(MessageDecode));
    assert(iCodec.messageId == kMessageAvc && iCodec.offset == embeddedCodecOffset());
    assert(iCodec.size == sizeof(MessageAvc) && iCodec.filled == 0);
    assert(iDpb.messageId == kMessageDynamicDpb && iDpb.offset == embeddedDpbOffset());
    assert(iDpb.size == sizeof(MessageDynamicDpb));
    // the drm and keyblob areas exist in the layout and stay zero
    for (uint32_t i = 256 + sizeof(MessageDecode); i < embeddedDpbOffset(); i++)
        assert(e[i] == 0);

    assert(d.streamType == kCodecH264Perf);
    assert(d.widthInSamples == 1920 && d.heightInSamples == 1080);
    assert(d.bsdSize == 12345);
    assert(d.dtSize == pic.target.size());
    assert(d.hwCtxtSize == hwContextSize(p) && d.swCtxtSize == 128u * 1024u);
    assert(d.dpbSize == 0);   // tier 2 sends no DPB buffer
    // db_* come from the CURRENT picture, which is the reference with id 5 (same geometry here)
    assert(d.dbPitch == 1920 && d.dbPitchUv == 960 && d.dbAlignedHeight == 1088);
    assert(d.dbSwizzleMode == 4 && d.dbArrayMode == 3);
    assert(d.dtPitch == 1920 && d.dtUvPitch == 960 && d.dtSwizzleMode == 4 && d.dtArrayMode == 3);
    assert(d.dtLumaTopOffset == 3u << 8);
    assert(d.dtChromaTopOffset == ((pic.target.chromaVa - pic.target.lumaVa) | (5u << 8)));
    assert(d.mifWrcEn == 1);
    assert(d.decodeFlags == kDecodeUseDynamicDpb);
    // decode_buffer_flags: every flag the IB set except SESSION_CONTEXT
    assert(d.decodeBufferFlags ==
           (kFlagMsgBuffer | kFlagContext | kFlagItScaling | kFlagBitstream | kFlagDecodingTarget));

    // the DPB table: TIER2 places each reference at its index j in refFrameList (here j=0 for slot 9),
    // while the current picture (slot 5) goes into dpbCurrLo/Hi.
    assert(dpb.dpbArraySize == 16);
    assert(dpb.dpbAddrLo[0] == static_cast<uint32_t>(pic.refs[1].lumaVa) &&
           dpb.dpbAddrHi[0] == static_cast<uint32_t>(pic.refs[1].lumaVa >> 32));
    for (uint32_t i = 0; i < 16; i++)
        if (i != 0)
            assert(dpb.dpbAddrLo[i] == 0 && dpb.dpbAddrHi[i] == 0);
    assert(dpb.dpbCurrLo == static_cast<uint32_t>(pic.refs[0].lumaVa) && dpb.dpbCurrHi == static_cast<uint32_t>(pic.refs[0].lumaVa >> 32));
    assert(dpb.dpbLumaPitch == 1920 && dpb.dpbLumaAlignedHeight == 1088);
    assert(dpb.dpbChromaPitch == 960 && dpb.dpbChromaAlignedHeight == 544);
    assert(dpb.dpbLumaAlignedSize == 1920u * 1088u && dpb.dpbChromaAlignedSize == 1920u * 1088u / 2);
    assert(avc.frameNum == 77);
    for (auto &v : its.scalingList4x4)
        for (auto x : v)
            assert(x == 16);

    // --- the IB ---
    assert(ib[0] == kEngineInfoSize && ib[1] == kEngineInfo && ib[2] == kEngineTypeDecode);
    assert(ib[4] == sizeof(DecodeBuffer) + 8 && ib[5] == kIbParamDecodeBuffer);
    const DecodeBuffer &db = *reinterpret_cast<const DecodeBuffer *>(&ib[6]);
    // send_cmd order of vcn_build_decode_cmd
    assert(db.sessionContexBufferAddressLo == static_cast<uint32_t>(sessionVa));
    assert(db.msgBufferAddressLo == static_cast<uint32_t>(embeddedVa));
    // CONTEXT_BUFFER is session_va + RDECODE_SESSION_CONTEXT_SIZE
    assert(db.contextBufferAddressLo == static_cast<uint32_t>(sessionVa + 128u * 1024u));
    assert(db.contextBufferAddressHi == static_cast<uint32_t>(sessionVa >> 32));
    assert(db.itSclrTableBufferAddressLo == static_cast<uint32_t>(embeddedVa + embeddedItOffset(p)));
    assert(db.bitstreamBufferAddressLo == static_cast<uint32_t>(pic.bitstreamVa) && db.bitstreamBufferAddressHi == static_cast<uint32_t>(pic.bitstreamVa >> 32));
    assert(db.targetBufferAddressLo == static_cast<uint32_t>(pic.target.lumaVa) && db.targetBufferAddressHi == static_cast<uint32_t>(pic.target.lumaVa >> 32));
    assert(db.dpbBufferAddressLo == 0);   // tier 2
    assert(db.validBufFlag ==
           (kFlagSessionContext | kFlagMsgBuffer | kFlagContext | kFlagItScaling | kFlagBitstream |
            kFlagDecodingTarget));
    assert(r.ibDwords == 39);
    assert(ib[3] == (39 - 3 + 3) * 4);
    assert(ib[40] == 0xdeadbeef);
}

// ---- 4. refusal before any write ----
static void testRefusals() {
    const SessionParams p = h264();
    const uint32_t cap = kMaxDecodeCmdDwords;
    std::vector<uint32_t> ib(cap, 0xdeadbeef);
    std::vector<uint8_t> emb(embeddedSize(p), 0xee);
    const uint64_t s = 0x8000000000ull, m = 0x8000100000ull;
    const auto untouched = [&](const BuildResult &r) {
        assert(r.status < 0 && r.ibDwords == 0 && r.msgBytes == 0);
        for (auto v : ib)
            assert(v == 0xdeadbeef);
        for (auto v : emb)
            assert(v == 0xee);
    };
    // bad params
    SessionParams bad = p;
    bad.maxNumRef = 17;
    untouched(buildCreateCommand(bad, s, m, emb.data(), 999, ib.data(), cap));
    // small buffers
    untouched(buildDecodeCommand(p, avcPicture(), s, m, emb.data(), 16, ib.data(), cap));
    untouched(buildDecodeCommand(p, avcPicture(), s, m, emb.data(), static_cast<uint32_t>(emb.size()), ib.data(), 38));
    // zero / oversize geometry, zero bitstream
    Picture k = avcPicture();
    k.width = 0;
    untouched(buildDecodeCommand(p, k, s, m, emb.data(), 999, ib.data(), cap));
    k = avcPicture();
    k.width = 1921;
    untouched(buildDecodeCommand(p, k, s, m, emb.data(), 999, ib.data(), cap));
    k = avcPicture();
    k.bitstreamSize = 0;
    untouched(buildDecodeCommand(p, k, s, m, emb.data(), 999, ib.data(), cap));
    // missing surface for a declared reference (refFrameList[0] == 9 with numRefs == 0) is refused
    k = avcPicture();
    k.curId = 5;
    k.refIds = nullptr;
    k.numRefs = 0;
    untouched(buildDecodeCommand(p, k, s, m, emb.data(), static_cast<uint32_t>(emb.size()), ib.data(), cap));
    // when no references are declared (IDR / I frame), cur falls back to the target: allowed
    static MessageAvc idrMsg{};
    memset(idrMsg.refFrameList, 0xff, sizeof(idrMsg.refFrameList));
    k.avc = &idrMsg;
    assert(buildDecodeCommand(p, k, s, m, emb.data(), static_cast<uint32_t>(emb.size()), ib.data(), cap).status == 0);
    // an extra reference id not named in refFrameList (and != curId) is refused (Mesa ac_vcn_dec.c)
    k = avcPicture();
    static const uint32_t unknownRef[2] = {5, 11};
    k.refIds = unknownRef;
    std::fill(ib.begin(), ib.end(), 0xdeadbeef);
    std::fill(emb.begin(), emb.end(), 0xee);
    untouched(buildDecodeCommand(p, k, s, m, emb.data(), static_cast<uint32_t>(emb.size()), ib.data(), cap));
    // zero chromaAlignedHeight on the current surface is refused
    k = avcPicture();
    k.avc = &idrMsg;
    k.numRefs = 0;
    k.refIds = nullptr;
    k.target.chromaAlignedHeight = 0;
    untouched(buildDecodeCommand(p, k, s, m, emb.data(), static_cast<uint32_t>(emb.size()), ib.data(), cap));
    // duplicate ids are refused
    k = avcPicture();
    static const uint32_t dup[2] = {5, 5};
    k.refIds = dup;
    std::fill(ib.begin(), ib.end(), 0xdeadbeef);
    std::fill(emb.begin(), emb.end(), 0xee);
    untouched(buildDecodeCommand(p, k, s, m, emb.data(), static_cast<uint32_t>(emb.size()), ib.data(), cap));
    // an id outside the DPB table
    k = avcPicture();
    static const uint32_t far[2] = {5, 16};
    k.refIds = far;
    untouched(buildDecodeCommand(p, k, s, m, emb.data(), static_cast<uint32_t>(emb.size()), ib.data(), cap));
    // missing IT table
    k = avcPicture();
    k.avcIts = nullptr;
    untouched(buildDecodeCommand(p, k, s, m, emb.data(), static_cast<uint32_t>(emb.size()), ib.data(), cap));
}

// ---- 5. the session over the fake ----
static void testSession() {
    FakeTransport t;
    DecodeSession s(t, 100);
    assert(s.sessionState() == SessionState::Empty);
    // wrong order
    assert(s.decode(avcPicture()) == -EINVAL);
    assert(s.submitCreate() == -EINVAL);
    assert(s.close() == 0);
    assert(s.open(h264()) == 0);
    assert(s.open(h264()) == -EALREADY);   // already open
    assert(s.decode(avcPicture()) == -EINVAL);   // create not submitted yet
    assert(s.submitCreate() == 0);
    assert(s.submitCreate() == -EALREADY);
    const uint64_t sessionVa = s.sessionVa();
    // one buffer of hw_ctx + 128K, 4 KiB aligned, and the embedded buffer at 256
    assert((sessionVa & 4095) == 0 && (s.embeddedVa() & 255) == 0);
    assert(t.submitted.size() == 1 && t.submitted[0].size() == 39);
    assert(t.entries.size() == 2 && t.allocations == 2);
    {
        const Transport::Buffer &emb = s.embeddedBuffer();
        assert(emb.size == embeddedSize(h264()));
    }
    // a picture that retires three polls later: the create IB retired, then the decode IB
    t.setDelay(2, 3);
    assert(s.decode(avcPicture()) == 0);
    assert(t.submitted.size() == 2 && t.submitted[1].size() == 39);
    assert(s.picturesDecoded() == 1);
    // a picture that never retires hits the wait budget and faults the session
    t.setDelay(3, 1000000);
    const int rc = s.decode(avcPicture());
    assert(rc == -ETIMEDOUT);
    assert(s.sessionState() == SessionState::Faulted && s.fault() == -ETIMEDOUT);
    assert(s.picturesDecoded() == 1);
    // faulted: no more pictures, and close() cannot release the buffers the device may still read
    assert(s.decode(avcPicture()) < 0);
    assert(s.close() == -ETIMEDOUT);
    assert(t.releases == 0);
}

static void testCloseWaitsAndReleases() {
    FakeTransport t;
    {
        DecodeSession s(t, 50);
        assert(s.open(h264()) == 0);
        assert(s.submitCreate() == 0);
        t.setDelay(1, 4);
        assert(s.close() == 0);
        assert(t.releases == 2);
        assert(s.sessionState() == SessionState::Empty);
        assert(s.close() == 0);   // idempotent
    }
    assert(t.releases == 2);
    // allocation failure leaves nothing behind
    FakeTransport f;
    {
        DecodeSession s(f, 50);
        f.failAllocateAfter = 1;   // the session buffer succeeds, the embedded buffer fails
        assert(s.open(h264()) == -ENOMEM);
        assert(f.releases == 1 && s.sessionState() == SessionState::Empty);
    }
    FakeTransport g;
    {
        DecodeSession s(g, 50);
        g.submitError = -EIO;
        assert(s.open(h264()) == 0);
        assert(s.submitCreate() == -EIO);
        assert(g.releases == 0 && g.submitted.empty());
    }
}

// ---- 6. HEVC decode, and what must NOT fault a session ----
static void testHevcAndRecovery() {
    SessionParams hp = h264(1280, 720, 16);
    hp.codec = Codec::Hevc;
    static MessageHevc msg{};
    msg.currPoc = -8;
    msg.isNonRef = 1;
    memset(msg.refPicList, 0x7f, sizeof(msg.refPicList));
    msg.refPicList[0] = 0;
    static HevcIts its{};
    its.scalingList32x32[1][0] = 9;
    static const Surface refs[1] = {surface(0x8300000000ull, 1280, 736, 1280u * 736u)};
    static const uint32_t ids[1] = {0};
    Picture pic;
    pic.width = 1280;
    pic.height = 720;
    pic.bitstreamVa = 0x8100000000ull;
    pic.bitstreamSize = 4096;
    pic.target = surface(0x8200000000ull, 1280, 736, 1280u * 736u);
    pic.refs = refs;
    pic.refIds = ids;
    pic.numRefs = 1;
    pic.dpbArraySize = 15;   // MIN2(sps_max_dec_pic_buffering_minus1 + 1, H265_MAX_NUM_REF_PICS)
    pic.curId = 3;           // not a reference: the current picture is the decode target
    pic.hevc = &msg;
    pic.hevcIts = &its;
    pic.lowLatency = 1;

    const uint32_t cap = kMaxDecodeCmdDwords;
    std::vector<uint32_t> ib(cap, 0);
    std::vector<uint8_t> emb(embeddedSize(hp), 0);
    const BuildResult r = buildDecodeCommand(hp, pic, 0x8000000000ull, 0x8001000000ull, emb.data(),
                                             static_cast<uint32_t>(emb.size()), ib.data(), cap);
    assert(r.status == 0);
    const uint8_t *e = emb.data();
    const MessageHeader &h = *reinterpret_cast<const MessageHeader *>(e);
    const MessageIndex &iCodec = *reinterpret_cast<const MessageIndex *>(e + 40);
    const MessageIndex &iDpb = *reinterpret_cast<const MessageIndex *>(e + 56);
    const MessageDecode &d = *reinterpret_cast<const MessageDecode *>(e + embeddedDecodeOffset());
    const MessageDynamicDpb &dpb = *reinterpret_cast<const MessageDynamicDpb *>(e + embeddedDpbOffset());
    const MessageHevc &hevc = *reinterpret_cast<const MessageHevc *>(e + embeddedCodecOffset());
    const HevcIts &hi = *reinterpret_cast<const HevcIts *>(e + embeddedItOffset(hp));
    assert(h.totalSize == embeddedCodecOffset() + sizeof(MessageHevc));
    assert(iCodec.messageId == kMessageHevc && iCodec.size == sizeof(MessageHevc));
    assert(iDpb.messageId == kMessageDynamicDpb && iDpb.offset == embeddedDpbOffset());
    assert(d.streamType == kCodecH265 && d.hwCtxtSize == hwContextSize(hp));
    assert(d.decodeFlags == (kDecodeUseDynamicDpb | 0x80u));   // low latency
    // the current picture is the target, so db_* and dpbCurr come from the target surface
    assert(d.dbPitch == 1280 && d.dbAlignedHeight == 736);
    assert(dpb.dpbCurrLo == 0x00000000u && dpb.dpbCurrHi == 0x82);
    assert(dpb.dpbArraySize == 15);
    assert(dpb.dpbAddrHi[0] == 0x83);
    assert(dpb.dpbChromaAlignedHeight == 368);
    assert(hevc.currPoc == -8 && hevc.isNonRef == 1);
    assert(hi.scalingList32x32[1][0] == 9);
    const DecodeBuffer &db = *reinterpret_cast<const DecodeBuffer *>(&ib[6]);
    assert(db.itSclrTableBufferAddressLo == static_cast<uint32_t>(0x8001000000ull + embeddedItOffset(hp)));
    assert(r.ibDwords == 39);

    // A context size that does not fit is refused instead of wrapping.
    SessionParams huge = h264(0xffffffffu, 0xffffffffu, 16);
    assert(hwContextSize(huge) == 0);
    FakeTransport t;
    DecodeSession s(t, 50);
    assert(s.open(huge) == -EINVAL && t.allocations == 0);

    // Allocation failure is not sticky: the session is Empty and can be opened again.
    FakeTransport f;
    {
        DecodeSession s2(f, 50);
        f.failAllocateAfter = 0;
        assert(s2.open(h264()) == -ENOMEM);
        assert(s2.sessionState() == SessionState::Empty && s2.fault() == 0);
        f.failAllocateAfter = SIZE_MAX;
        assert(s2.open(h264()) == 0);
        assert(s2.submitCreate() == 0);
        assert(s2.close() == 0 && f.releases == 2);
    }

    // Misuse does not damage a healthy session.
    FakeTransport g;
    {
        DecodeSession s3(g, 50);
        assert(s3.open(h264()) == 0);
        assert(s3.open(h264()) == -EALREADY);
        assert(s3.decode(avcPicture()) == -EINVAL);      // create not submitted
        assert(s3.submitCreate() == 0);
        assert(s3.submitCreate() == -EALREADY);
        Picture bad = avcPicture();
        bad.width = 5000;
        assert(s3.decode(bad) == -EINVAL);                // refused before any submit
        assert(s3.sessionState() == SessionState::Created && s3.fault() == 0);
        assert(g.submitted.size() == 1);
        assert(s3.decode(avcPicture()) == 0);             // still decodes
        assert(s3.close() == 0 && g.releases == 2);
    }

    // A timed-out close keeps the buffers; once the IB retires, close() releases them.
    FakeTransport late;
    {
        DecodeSession s4(late, 20);
        assert(s4.open(h264()) == 0 && s4.submitCreate() == 0);
        late.setDelay(1, 1000);
        assert(s4.close() == -ETIMEDOUT);
        assert(s4.sessionState() == SessionState::Faulted && late.releases == 0);
        late.setDelay(1, 0);
        assert(s4.close() == 0);
        assert(s4.sessionState() == SessionState::Empty && late.releases == 2);
    }

    // decode() must wait for the create IB to retire before overwriting the shared embedded buffer.
    FakeTransport race;
    {
        DecodeSession s5(race, 10);
        assert(s5.open(h264()) == 0 && s5.submitCreate() == 0);
        race.setDelay(1, 1000);
        const MessageHeader before = *reinterpret_cast<const MessageHeader *>(s5.embeddedBuffer().cpu);
        assert(before.msgType == kMsgCreate);
        assert(s5.decode(avcPicture()) == -ETIMEDOUT);
        // Embedded buffer still holds the intact Create message because decode() did not overwrite it.
        const MessageHeader after = *reinterpret_cast<const MessageHeader *>(s5.embeddedBuffer().cpu);
        assert(after.msgType == kMsgCreate && after.totalSize == before.totalSize);
        assert(race.submitted.size() == 1);
        race.setDelay(1, 0);
        assert(s5.close() == 0 && race.releases == 2);
    }
}

// ---- 7. geometry the earlier pictures could not tell apart ----
static void testCurrentPictureGeometry() {
    // A reference picture with a different pitch/height than the decode target: TIER2 must take
    // db_* and dpbCurr* from the CURRENT picture (the reference at id curId), not the target.
    const SessionParams p = h264(1920, 1080, 16);
    std::vector<uint32_t> ib(kMaxDecodeCmdDwords, 0);
    std::vector<uint8_t> emb(embeddedSize(p), 0);
    // Addresses whose low 32 bits differ too, so a wrong half is visible. Expected halves are cut
    // from the addresses by the test, not retyped.
    const uint64_t refVa = 0x180123457800ull;      // 256-aligned
    const uint64_t targetVa = 0x180abcdef000ull;
    const uint32_t refLo = static_cast<uint32_t>(refVa), refHi = static_cast<uint32_t>(refVa >> 32);
    const uint32_t tgtLo = static_cast<uint32_t>(targetVa), tgtHi = static_cast<uint32_t>(targetVa >> 32);
    static_assert(sizeof(uint64_t) == 8, "the halves below are cut at bit 32");
    assert(refLo != tgtLo && refLo != 0 && tgtLo != 0 && refVa % 256 == 0 && targetVa % 256 == 0);
    static Surface refSurface = surface(refVa, 2048, 1152, 2048u * 1152u);
    refSurface.swizzleMode = 9;   // differs from the target's (4)
    refSurface.tileSwizzle = 1;
    static const Surface *refPtr = &refSurface;
    static const uint32_t ids[1] = {2};
    static MessageAvc curMsg{};
    memset(curMsg.refFrameList, 0xff, sizeof(curMsg.refFrameList));
    curMsg.refFrameList[0] = 2;
    Picture pic = avcPicture();
    pic.avc = &curMsg;
    pic.refs = refPtr;
    pic.refIds = ids;
    pic.numRefs = 1;
    pic.curId = 2;
    pic.target = surface(targetVa, 1024, 576, 1024u * 576u);
    const BuildResult r = buildDecodeCommand(p, pic, 0x8000000000ull, 0x8001000000ull, emb.data(),
                                             static_cast<uint32_t>(emb.size()), ib.data(), kMaxDecodeCmdDwords);
    assert(r.status == 0);
    const uint8_t *e = emb.data();
    const MessageDecode &d = *reinterpret_cast<const MessageDecode *>(e + embeddedDecodeOffset());
    const MessageDynamicDpb &dpb = *reinterpret_cast<const MessageDynamicDpb *>(e + embeddedDpbOffset());
    // db_* = current picture = the reference
    assert(d.dbPitch == 2048 && d.dbPitchUv == 1024 && d.dbAlignedHeight == 1152);
    assert(d.dbSwizzleMode == 9 && d.dbSwizzleMode != d.dtSwizzleMode);
    // dt_* = decode target
    assert(d.dtPitch == 1024 && d.dtUvPitch == 512);
    assert(d.dtSize == 1024u * 576u + 1024u * 576u / 2);
    // dpbCurr = the reference, whose address differs from the target in BOTH halves
    assert(dpb.dpbCurrLo == refLo && dpb.dpbCurrHi == refHi);
    // refFrameList[0] == 2 -> placed at index 0, not index 2
    assert(dpb.dpbAddrLo[0] == refLo && dpb.dpbAddrHi[0] == refHi);
    assert(dpb.dpbAddrLo[2] == 0 && dpb.dpbAddrHi[2] == 0);
    // the IB's decode target is the target in both halves
    const DecodeBuffer &db = *reinterpret_cast<const DecodeBuffer *>(&ib[6]);
    assert(db.targetBufferAddressLo == tgtLo && db.targetBufferAddressHi == tgtHi);
    assert(dpb.dpbLumaPitch == 2048 && dpb.dpbLumaAlignedHeight == 1152);
    assert(dpb.dpbChromaPitch == 1024 && dpb.dpbChromaAlignedHeight == 576);
    assert(dpb.dpbLumaAlignedSize == 2048u * 1152u);
}

static void testSessionBufferSize() {
    FakeTransport t;
    DecodeSession s(t, 50);
    const SessionParams p = h264(1920, 1080, 16);
    assert(s.open(p) == 0);
    // Mesa session_size = hw_ctx_size + RDECODE_SESSION_CONTEXT_SIZE
    assert(hwContextSize(p) == 16u * 1566720u);
    assert(s.sessionVa() != 0);
    // the fake records every allocation: the first is the session buffer
    assert(t.entries.size() == 2);
    assert(t.entries[0].buf.size == sessionContextSize() + hwContextSize(p));
    assert(t.entries[1].buf.size == embeddedSize(p));
}

int main() {
    testSizing();
    testCreate();
    testDecode();
    testRefusals();
    testSession();
    testCloseWaitsAndReleases();
    testHevcAndRecovery();
    testCurrentPictureGeometry();
    testSessionBufferSize();
    printf("test_phx_vcn_session: all checks pass\n");
    return 0;
}
