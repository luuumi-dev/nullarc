//
//  phx_vcn_session.cpp — builds VCN 4.0 unified-queue decode IBs the way Mesa does.
//
//  Reference: Mesa src/amd/common/ac_vcn_dec.c (MIT), functions vcn_build_create_cmd and
//  vcn_build_decode_cmd restricted to AMD_IP_VCN_UNIFIED, AC_VIDEO_DEC_TIER2, unprotected content,
//  no feedback buffer, codecs H.264 and HEVC. The order of the buffer commands and the embedded
//  buffer layout follow it; the codec messages themselves are supplied by the caller.
//
//  The unified queue has no register kick: the IB alone, with its engine-info package, is the
//  command. Mesa's non-unified path (RDECODE_PKT0 to the ENGINE_CNTL register) is not reproduced.
//  No feedback buffer is sent: Mesa allocates one only for VCN < 4.0.0.
//
#include "phx_vcn_session.h"

#include <errno.h>
#include <string.h>

namespace phx_vcn {

using namespace phx_vcn_msg;

namespace {

constexpr uint32_t kEmbeddedAlign = 256;

uint32_t align256(uint32_t v) {
    return (v + kEmbeddedAlign - 1) & ~(kEmbeddedAlign - 1);
}
constexpr uint32_t kArrayModeAddrlibSelGfx11 = 0x00000003u;   // RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11
constexpr uint32_t kDecodeLowLatency = 0x00000080u;           // RDECODE_FLAGS_LOW_LATENCY_MASK

// Mesa's send_cmd for the unified queue: one flag and one 64-bit address per command. Every hi/lo
// pair is named explicitly: rvcn_decode_buffer_t stores most of them as {hi, lo} but the session
// context as {hi, lo} in the other visual order than the decode commands list them, so nothing here
// derives one half's position from the other's.
void sendCmd(DecodeBuffer *db, uint32_t cmd, uint64_t va) {
    uint32_t *hi = nullptr;
    uint32_t *lo = nullptr;
    uint32_t flag = 0;
    switch (cmd) {
    case kCmdMsgBuffer:        hi = &db->msgBufferAddressHi;           lo = &db->msgBufferAddressLo;           flag = kFlagMsgBuffer;      break;
    case kCmdDpbBuffer:        hi = &db->dpbBufferAddressHi;           lo = &db->dpbBufferAddressLo;           flag = kFlagDpbBuffer;      break;
    case kCmdDecodingTarget:    hi = &db->targetBufferAddressHi;        lo = &db->targetBufferAddressLo;        flag = kFlagDecodingTarget; break;
    case kCmdFeedbackBuffer:    hi = &db->feedbackBufferAddressHi;     lo = &db->feedbackBufferAddressLo;     flag = kFlagFeedback;       break;
    case kCmdSessionContext:    hi = &db->sessionContexBufferAddressHi; lo = &db->sessionContexBufferAddressLo; flag = kFlagSessionContext; break;
    case kCmdBitstream:         hi = &db->bitstreamBufferAddressHi;     lo = &db->bitstreamBufferAddressLo;     flag = kFlagBitstream;      break;
    case kCmdItScalingTable:    hi = &db->itSclrTableBufferAddressHi;  lo = &db->itSclrTableBufferAddressLo;  flag = kFlagItScaling;     break;
    case kCmdContextBuffer:     hi = &db->contextBufferAddressHi;      lo = &db->contextBufferAddressLo;      flag = kFlagContext;       break;
    default: return;
    }
    db->validBufFlag |= flag;
    *lo = static_cast<uint32_t>(va);
    *hi = static_cast<uint32_t>(va >> 32);
}

// Mesa's ac_vcn_sq_header / add_ib_decode_buffer / ac_vcn_sq_tail.
struct IbWriter {
    uint32_t *dwords = nullptr;
    uint32_t capacity = 0;
    uint32_t count = 0;
    uint32_t *engineIbSizeField = nullptr;   // sq->engine_ib_size_of_packages
    DecodeBuffer *decodeBuffer = nullptr;

    bool header() {
        if (capacity < count + 4)
            return false;
        dwords[count++] = kEngineInfoSize;
        dwords[count++] = kEngineInfo;
        dwords[count++] = kEngineTypeDecode;
        engineIbSizeField = &dwords[count];
        dwords[count++] = 0;
        return true;
    }

    bool decodeBufferPackage() {
        if (capacity < count + 2 + sizeof(DecodeBuffer) / 4)
            return false;
        dwords[count++] = static_cast<uint32_t>(sizeof(DecodeBuffer) + sizeof(DecodeIbPackage));
        dwords[count++] = kIbParamDecodeBuffer;
        decodeBuffer = reinterpret_cast<DecodeBuffer *>(&dwords[count]);
        count += sizeof(DecodeBuffer) / 4;
        memset(decodeBuffer, 0, sizeof(DecodeBuffer));
        return true;
    }

    // size_in_dw = end - engine_ib_size_of_packages + 3, stored in bytes.
    void tail() {
        *engineIbSizeField = (count - static_cast<uint32_t>(engineIbSizeField - dwords) + 3) * 4u;
    }
};

bool validParams(const SessionParams &p) {
    return p.maxWidth != 0 && p.maxHeight != 0 && p.maxNumRef != 0 && p.maxNumRef <= kMaxDpbSlots &&
           (p.codec == Codec::H264 || p.codec == Codec::Hevc) &&
           (p.maxBitDepth == 8 || (p.codec == Codec::Hevc && p.maxBitDepth == 10));
}

bool putMessage(uint8_t *embedded, uint32_t embeddedBytes, uint32_t off, const void *msg, size_t bytes) {
    if (!embedded || off > embeddedBytes || bytes > embeddedBytes - off)
        return false;
    memcpy(embedded + off, msg, bytes);
    return true;
}

} // namespace

// ---- sizing: Mesa get_session_size / calc_ctx_size_* / get_embedded_size ----

uint32_t sessionContextSize() {
    return kSessionContextSize;
}

uint32_t hwContextSize(const SessionParams &p) {
    const uint32_t width = (p.maxWidth + 15) & ~15u;
    const uint32_t height = (p.maxHeight + 15) & ~15u;
    uint64_t bytes = 0;
    if (p.codec == Codec::H264) {
        // Mesa calc_ctx_size_avc: max_num_ref * align(width_in_mb * height_in_mb * 192, 256)
        const uint64_t widthInMb = width / 16;
        const uint64_t heightInMb = (height / 16 + 1) & ~1ull;   // align(height_in_mb, 2)
        bytes = static_cast<uint64_t>(p.maxNumRef) * align256(static_cast<uint32_t>(widthInMb * heightInMb * 192));
    } else if (p.maxBitDepth == 10) {
        // Mesa calc_ctx_size_hevc, max_bit_depth == 10 (64x64 max CTB size)
        const uint64_t widthInCtb = (static_cast<uint64_t>(width) + 63u) >> 6;
        const uint64_t heightInCtb = (static_cast<uint64_t>(height) + 63u) >> 6;
        const uint64_t ctxRow = (widthInCtb * 16u * 16u + 255u) & ~255ull;
        const uint64_t maxMbAddr = (static_cast<uint64_t>(height) + 255u) / 256u;
        const uint64_t cmBufferSize = static_cast<uint64_t>(p.maxNumRef) * ctxRow * heightInCtb;
        const uint64_t dbLeftTileCtxSize = (4096u / 16u) * (32u + 16u * 4u);
        const uint64_t dbLeftTilePxlSize = 2u * (maxMbAddr * 2u * 2048u + 1024u);
        bytes = cmBufferSize + dbLeftTileCtxSize + dbLeftTilePxlSize;
    } else {
        // Mesa calc_ctx_size_hevc, max_bit_depth != 10
        bytes = static_cast<uint64_t>((width + 255) / 16) * ((height + 255) / 16) * 16 * p.maxNumRef + 52 * 1024;
    }
    // Mesa computes in unsigned and would wrap; a size that does not fit is refused (0) instead.
    return bytes <= 0xffffffffu ? static_cast<uint32_t>(bytes) : 0u;
}

// ---- create ----

BuildResult buildCreateCommand(const SessionParams &p, uint64_t sessionVa, uint64_t embeddedVa,
                               uint8_t *embedded, uint32_t embeddedBytes,
                               uint32_t *ib, uint32_t ibCapacityDwords) {
    BuildResult r;
    if (!validParams(p) || !ib || !embedded)
        return r.status = -EINVAL, r;
    if (ibCapacityDwords < kMaxCreateCmdDwords || embeddedBytes < sizeof(MessageHeader) + sizeof(MessageCreate))
        return r.status = -ENOSPC, r;

    // vcn_build_create_cmd: header + create at offset 0 of the embedded buffer.
    MessageHeader header{};
    MessageCreate create{};
    header.headerSize = sizeof(MessageHeader);
    header.totalSize = sizeof(MessageHeader) + sizeof(MessageCreate);
    header.numBuffers = 1;
    header.msgType = kMsgCreate;
    header.streamHandle = p.streamHandle;
    header.index[0].messageId = kMessageCreate;
    header.index[0].offset = sizeof(MessageHeader);
    header.index[0].size = sizeof(MessageCreate);
    create.streamType = (p.codec == Codec::H264) ? kCodecH264Perf : kCodecH265;
    create.widthInSamples = p.maxWidth;
    create.heightInSamples = p.maxHeight;
    if (!putMessage(embedded, embeddedBytes, 0, &header, sizeof(header)) ||
        !putMessage(embedded, embeddedBytes, sizeof(header), &create, sizeof(create)))
        return r.status = -ENOSPC, r;
    r.msgBytes = header.totalSize;

    IbWriter w{ib, ibCapacityDwords};
    if (!w.header() || !w.decodeBufferPackage())
        return r.status = -ENOSPC, r;
    sendCmd(w.decodeBuffer, kCmdSessionContext, sessionVa);
    sendCmd(w.decodeBuffer, kCmdMsgBuffer, embeddedVa);
    w.tail();
    r.ibDwords = w.count;
    return r;
}

namespace {

// Mesa vcn_build_decode_cmd, TIER2: maps each supplied reference surface onto the index j where its
// slot id appears in the codec message's ref_id_list[0..dpbArraySize), and identifies the current
// picture surface (the reference whose id equals curId, else the decode target).
bool resolveDpb(const SessionParams &p, const Picture &pic, const Surface *&cur, MessageDynamicDpb &dpb) {
    const uint32_t maxArray = (p.codec == Codec::H264) ? kH264MaxRefPics : kH265MaxRefPics;
    if (pic.curId >= kMaxDpbSlots || pic.numRefs > kMaxDpbSlots || pic.dpbArraySize > maxArray)
        return false;
    if (pic.numRefs > 0 && (!pic.refs || !pic.refIds))
        return false;
    const uint8_t *refIdList = (p.codec == Codec::H264) ? pic.avc->refFrameList : pic.hevc->refPicList;
    const uint8_t unusedSentinel = (p.codec == Codec::H264) ? 0xffu : 0x7fu;
    dpb = MessageDynamicDpb{};
    bool seen[kMaxDpbSlots] = {};
    cur = nullptr;
    for (uint32_t i = 0; i < pic.numRefs; i++) {
        const uint32_t id = pic.refIds[i];
        if (id >= kMaxDpbSlots || seen[id] || pic.refs[i].lumaVa == 0)
            return false;
        seen[id] = true;
        bool found = false;
        for (uint32_t j = 0; j < pic.dpbArraySize; j++) {
            const uint8_t raw = refIdList[j];
            if (raw == unusedSentinel)
                continue;
            const uint32_t slotId = (p.codec == Codec::H264) ? (raw & 0x7fu) : raw;
            if (id != slotId)
                continue;
            dpb.dpbAddrLo[j] = static_cast<uint32_t>(pic.refs[i].lumaVa);
            dpb.dpbAddrHi[j] = static_cast<uint32_t>(pic.refs[i].lumaVa >> 32);
            found = true;
        }
        if (id == pic.curId)
            cur = &pic.refs[i];
        else if (!found)
            return false;
    }
    for (uint32_t j = 0; j < pic.dpbArraySize; j++) {
        if (refIdList[j] != unusedSentinel && dpb.dpbAddrLo[j] == 0 && dpb.dpbAddrHi[j] == 0)
            return false;
    }
    if (!cur)
        cur = &pic.target;
    return cur->lumaVa != 0 && cur->alignedHeight != 0 && cur->chromaAlignedHeight != 0;
}

} // namespace

BuildResult buildDecodeCommand(const SessionParams &p, const Picture &pic, uint64_t sessionVa,
                               uint64_t embeddedVa, uint8_t *embedded, uint32_t embeddedBytes,
                               uint32_t *ib, uint32_t ibCapacityDwords) {
    BuildResult r;
    if (!validParams(p) || !ib || !embedded)
        return r.status = -EINVAL, r;
    if (pic.width == 0 || pic.height == 0 || pic.width > p.maxWidth || pic.height > p.maxHeight)
        return r.status = -EINVAL, r;
    if (pic.bitstreamSize == 0 || (pic.bitstreamVa & 3) != 0)
        return r.status = -EINVAL, r;
    if ((p.codec == Codec::H264) != (pic.avc != nullptr) || (p.codec == Codec::Hevc) != (pic.hevc != nullptr))
        return r.status = -EINVAL, r;
    if (pic.bitstreamVa == 0 || pic.target.lumaVa == 0 || pic.target.lumaVa == pic.target.chromaVa)
        return r.status = -EINVAL, r;
    if ((p.codec == Codec::H264) != (pic.avcIts != nullptr) || (p.codec == Codec::Hevc) != (pic.hevcIts != nullptr))
        return r.status = -EINVAL, r;
    if (pic.lowLatency > 1)
        return r.status = -EINVAL, r;
    const Surface *cur = nullptr;
    MessageDynamicDpb dpb{};
    if (!resolveDpb(p, pic, cur, dpb))
        return r.status = -EINVAL, r;
    const bool isP010 = (p.codec == Codec::Hevc && pic.hevc && pic.hevc->p010Mode != 0);
    const uint32_t lumaBpe = isP010 ? 2u : 1u;
    const uint32_t chromaBpe = isP010 ? 4u : 2u;
    if (cur->lumaPitch < lumaBpe || (cur->lumaPitch % lumaBpe) != 0 ||
        cur->chromaPitch < chromaBpe || (cur->chromaPitch % chromaBpe) != 0 ||
        pic.target.lumaPitch < lumaBpe || (pic.target.lumaPitch % lumaBpe) != 0 ||
        pic.target.chromaPitch < chromaBpe || (pic.target.chromaPitch % chromaBpe) != 0)
        return r.status = -EINVAL, r;

    // ---- embedded buffer: header, index[decode], index[codec], index[dynamic-DPB], messages ----
    // Mesa: header, then one index per extra message, then decode, drm, keyblob, dynamic-DPB, codec.
    const uint32_t offDecode = embeddedDecodeOffset();
    const uint32_t offDpb = embeddedDpbOffset();
    const uint32_t offCodec = embeddedCodecOffset();
    const uint32_t codecBytes = (p.codec == Codec::H264) ? sizeof(MessageAvc) : sizeof(MessageHevc);
    const uint32_t total = offCodec + codecBytes;
    if (embeddedBytes < total)
        return r.status = -ENOSPC, r;
    if (ibCapacityDwords < kMaxDecodeCmdDwords)
        return r.status = -ENOSPC, r;

    memset(embedded, 0, total);   // Mesa: memset(emb, 0, size) before filling
    const uint32_t itsBytes = (p.codec == Codec::H264) ? sizeof(AvcIts) : sizeof(HevcIts);
    if (embeddedBytes < embeddedItOffset(p) + itsBytes)
        return r.status = -ENOSPC, r;
    memset(embedded + embeddedItOffset(p), 0, itsBytes);

    MessageHeader header{};
    header.headerSize = sizeof(MessageHeader);
    header.totalSize = total;
    header.numBuffers = 3;   // decode, codec, dynamic DPB
    header.msgType = kMsgDecode;
    header.streamHandle = p.streamHandle;
    header.index[0].messageId = kMessageDecode;
    header.index[0].offset = offDecode;
    header.index[0].size = sizeof(MessageDecode);

    MessageIndex indexCodec{};
    indexCodec.messageId = (p.codec == Codec::H264) ? kMessageAvc : kMessageHevc;
    indexCodec.offset = offCodec;
    indexCodec.size = codecBytes;

    MessageIndex indexDpb{};
    indexDpb.messageId = kMessageDynamicDpb;
    indexDpb.offset = offDpb;
    indexDpb.size = sizeof(MessageDynamicDpb);

    MessageDecode decode{};
    decode.streamType = (p.codec == Codec::H264) ? kCodecH264Perf : kCodecH265;
    decode.widthInSamples = pic.width;
    decode.heightInSamples = pic.height;
    decode.bsdSize = pic.bitstreamSize;
    decode.dtSize = static_cast<uint32_t>(pic.target.size());
    decode.hwCtxtSize = hwContextSize(p);
    decode.swCtxtSize = kSessionContextSize;
    decode.dbPitch = cur->lumaPitch / lumaBpe;
    decode.dbPitchUv = cur->chromaPitch / chromaBpe;
    decode.dbAlignedHeight = cur->alignedHeight;
    decode.dbSwizzleMode = cur->swizzleMode;
    decode.dbArrayMode = kArrayModeAddrlibSelGfx11;
    decode.dtPitch = pic.target.lumaPitch / lumaBpe;
    decode.dtUvPitch = pic.target.chromaPitch / chromaBpe;
    decode.dtSwizzleMode = pic.target.swizzleMode;
    decode.dtArrayMode = kArrayModeAddrlibSelGfx11;
    decode.dtLumaTopOffset = pic.target.tileSwizzle << 8;
    decode.dtChromaTopOffset = static_cast<uint32_t>(pic.target.chromaVa - pic.target.lumaVa) |
                               (pic.target.chromaTileSwizzle << 8);
    decode.mifWrcEn = 1;   // vcn_version >= VCN_3_0_0
    decode.decodeFlags = kDecodeUseDynamicDpb | (pic.lowLatency ? kDecodeLowLatency : 0u);

    dpb.dpbArraySize = pic.dpbArraySize;
    dpb.dpbCurrLo = static_cast<uint32_t>(cur->lumaVa);
    dpb.dpbCurrHi = static_cast<uint32_t>(cur->lumaVa >> 32);
    dpb.dpbLumaPitch = cur->lumaPitch / lumaBpe;
    dpb.dpbLumaAlignedHeight = cur->alignedHeight;
    dpb.dpbLumaAlignedSize = cur->sliceSize;
    dpb.dpbChromaPitch = cur->chromaPitch / chromaBpe;
    dpb.dpbChromaAlignedHeight = cur->chromaAlignedHeight;
    dpb.dpbChromaAlignedSize = static_cast<uint32_t>(cur->chromaTotalSize);

    IbWriter w{ib, ibCapacityDwords};
    if (!w.header() || !w.decodeBufferPackage())
        return r.status = -ENOSPC, r;
    DecodeBuffer *db = w.decodeBuffer;
    // vcn_build_decode_cmd, in order. TIER2 sends no DPB buffer; hw_ctx_size is never 0 here.
    sendCmd(db, kCmdSessionContext, sessionVa);
    sendCmd(db, kCmdMsgBuffer, embeddedVa);
    sendCmd(db, kCmdContextBuffer, sessionVa + kSessionContextSize);
    sendCmd(db, kCmdItScalingTable, embeddedVa + embeddedItOffset(p));
    sendCmd(db, kCmdBitstream, pic.bitstreamVa);
    sendCmd(db, kCmdDecodingTarget, pic.target.lumaVa);

    // Mesa: decode->decode_buffer_flags excludes the session-context flag, the IB's
    // decode_buffer->valid_buf_flag keeps every flag.
    decode.decodeBufferFlags = db->validBufFlag & ~kFlagSessionContext;

    if (!putMessage(embedded, embeddedBytes, 0, &header, sizeof(header)) ||
        !putMessage(embedded, embeddedBytes, sizeof(MessageHeader), &indexCodec, sizeof(indexCodec)) ||
        !putMessage(embedded, embeddedBytes, sizeof(MessageHeader) + sizeof(MessageIndex), &indexDpb, sizeof(indexDpb)) ||
        !putMessage(embedded, embeddedBytes, offDecode, &decode, sizeof(decode)) ||
        !putMessage(embedded, embeddedBytes, offDpb, &dpb, sizeof(dpb)) ||
        !putMessage(embedded, embeddedBytes, offCodec,
                    pic.avc ? static_cast<const void *>(pic.avc) : static_cast<const void *>(pic.hevc), codecBytes))
        return r.status = -ENOSPC, r;
    // IT scaling table: build_avc_msg / build_hevc_msg memcpy the parser's lists into it_probs_ptr.
    if (!putMessage(embedded, embeddedBytes, embeddedItOffset(p),
                    pic.avcIts ? static_cast<const void *>(pic.avcIts) : static_cast<const void *>(pic.hevcIts), itsBytes))
        return r.status = -ENOSPC, r;

    w.tail();
    r.ibDwords = w.count;
    r.msgBytes = total;
    return r;
}

uint32_t embeddedDecodeOffset() {
    return kEmbeddedAlign;   // Mesa get_embedded_size: uint32_t size = 256
}

uint32_t embeddedDpbOffset() {
    return embeddedDecodeOffset() + sizeof(MessageDecode) + kDrmMessagesBytes;
}

uint32_t embeddedCodecOffset() {
    return embeddedDpbOffset() + sizeof(MessageDynamicDpb);
}

uint32_t embeddedItOffset(const SessionParams &p) {
    uint32_t size = kEmbeddedAlign;
    size += sizeof(MessageDecode);        // 188
    size += sizeof(MessageDynamicDpb);   // 168
    size += kDrmMessagesBytes;           // 232
    size += (p.codec == Codec::H264) ? sizeof(MessageAvc) : sizeof(MessageHevc);
    return align256(size);
}

uint32_t embeddedSize(const SessionParams &p) {
    return embeddedItOffset(p) + ((p.codec == Codec::H264) ? sizeof(AvcIts) : sizeof(HevcIts));
}

// ---- the session ----

DecodeSession::~DecodeSession() {
    // A session that was not closed cleanly keeps its buffers: the device may still read them.
}

int DecodeSession::fail(int err) {
    // Misuse (bad state, bad argument) leaves a healthy session healthy. Device errors and lost
    // waits are sticky: the session is Faulted and accepts close() only.
    if (err == 0)
        return 0;
    if (err != -EINVAL && err != -EALREADY && err != -ENOMEM && err != -ENOSPC) {
        if (fault_ == 0)
            fault_ = err;
        if (state_ != SessionState::Empty)
            state_ = SessionState::Faulted;
    }
    return err;
}

void DecodeSession::releaseAll() {
    // Reverse order of allocation, each exactly once.
    if (embedded_.handle != 0)
        transport_.release(embedded_);
    if (session_.handle != 0)
        transport_.release(session_);
    embedded_ = Transport::Buffer{};
    session_ = Transport::Buffer{};
}

int DecodeSession::waitSeq(uint32_t seq) {
    // Real monotonic elapsed time from the transport; polling time counts against the budget.
    const uint64_t start = transport_.nowMs();
    for (;;) {
        const int rc = transport_.isComplete(seq);
        if (rc == 1)
            return 0;
        if (rc < 0)
            return rc;
        const uint64_t elapsed = transport_.nowMs() - start;
        if (elapsed >= waitTimeoutMs_)
            return -ETIMEDOUT;
        transport_.sleepMs(1);
    }
}

int DecodeSession::open(const SessionParams &p) {
    if (state_ != SessionState::Empty)
        return fail(-EALREADY);
    if (!validParams(p) || hwContextSize(p) == 0)
        return fail(-EINVAL);
    params_ = p;
    // Mesa: session_size = hw_ctx_size + RDECODE_SESSION_CONTEXT_SIZE, one buffer.
    session_ = transport_.allocate(sessionContextSize() + hwContextSize(p), 4096);
    if (session_.handle == 0)
        return fail(-ENOMEM);
    transport_.flushCpuWrites(session_, 0, sessionContextSize());
    embedded_ = transport_.allocate(embeddedSize(p), kEmbeddedAlign);
    if (embedded_.handle == 0) {
        releaseAll();
        return fail(-ENOMEM);
    }
    state_ = SessionState::Created;
    return 0;
}

int DecodeSession::submitCreate() {
    if (state_ != SessionState::Created)
        return fail(-EINVAL);
    if (createSubmitted_)
        return fail(-EALREADY);
    uint32_t ib[kMaxCreateCmdDwords];
    const BuildResult r = buildCreateCommand(params_, session_.va, embedded_.va, embedded_.cpu,
                                             static_cast<uint32_t>(embedded_.size), ib, kMaxCreateCmdDwords);
    if (r.status != 0)
        return fail(r.status);
    transport_.flushCpuWrites(embedded_, 0, r.msgBytes);
    uint32_t seq = 0;
    const int rc = transport_.submit(ib, r.ibDwords, seq);
    if (rc != 0)
        return fail(rc);
    createSeq_ = seq;
    createSubmitted_ = true;
    return 0;
}

int DecodeSession::decode(const Picture &pic) {
    if (state_ != SessionState::Created || !createSubmitted_ || fault_ != 0)
        return fail(-EINVAL);
    if (!createRetired_) {
        const int waitRc = waitSeq(createSeq_);
        if (waitRc != 0)
            return fail(waitRc);
        createRetired_ = true;
    }
    uint32_t ib[kMaxDecodeCmdDwords];
    const BuildResult r = buildDecodeCommand(params_, pic, session_.va, embedded_.va, embedded_.cpu,
                                             static_cast<uint32_t>(embedded_.size), ib, kMaxDecodeCmdDwords);
    if (r.status != 0)
        return fail(r.status);
    transport_.flushCpuWrites(embedded_, 0, r.msgBytes);
    transport_.flushCpuWrites(embedded_, embeddedItOffset(params_),
                              (params_.codec == Codec::H264) ? sizeof(AvcIts) : sizeof(HevcIts));
    uint32_t seq = 0;
    int rc = transport_.submit(ib, r.ibDwords, seq);
    if (rc != 0)
        return fail(rc);
    lastSeq_ = seq;
    decodeSubmitted_ = true;
    rc = waitSeq(seq);
    if (rc != 0)
        return fail(rc);
    pictures_++;
    return 0;
}

int DecodeSession::close() {
    if (state_ == SessionState::Empty)
        return 0;
    // Retire every IB this session submitted before its buffers go away.
    int rc = 0;
    if (decodeSubmitted_)
        rc = waitSeq(lastSeq_);        // the newest IB: the ring completes in order
    else if (createSubmitted_)
        rc = waitSeq(createSeq_);
    if (rc != 0) {
        // Keep the buffers: the device may still read them.
        state_ = SessionState::Faulted;
        return fail(rc);
    }
    releaseAll();
    state_ = SessionState::Empty;
    createSubmitted_ = createRetired_ = decodeSubmitted_ = false;
    return 0;
}

} // namespace phx_vcn
