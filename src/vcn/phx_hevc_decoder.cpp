//
//  phx_hevc_decoder.cpp — end-to-end hardware-independent HEVC decoder over DecodeSession.
//
#include "phx_hevc_decoder.h"
#include "phx_bitstream.h"

#include <errno.h>
#include <string.h>
#include <algorithm>

namespace phx_vcn {

namespace {

constexpr size_t kMinBitstreamBytes = 64u * 1024u;
constexpr uint32_t kBufferAlign = 256u;

size_t alignUpSize(size_t value, size_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}

bool isHevcSliceNal(uint8_t nalType) {
    return (nalType <= 9u) || (nalType >= 16u && nalType <= 21u);
}

} // namespace

HevcDecoder::HevcDecoder(Transport &transport, const Config &cfg, FrameCallback onFrame)
    : transport_(transport),
      cfg_(cfg),
      onFrame_(std::move(onFrame)),
      session_(transport, cfg.waitTimeoutMs) {}

HevcDecoder::HevcDecoder(Transport &transport)
    : HevcDecoder(transport, Config{}, FrameCallback{}) {}

HevcDecoder::~HevcDecoder() {
    // Do not implicitly release buffers if close() was not called cleanly: the device may still
    // be reading them.
}

void HevcDecoder::appendSliceNal(const uint8_t *nal, size_t size) {
    static const uint8_t kStartCode[4] = {0x00, 0x00, 0x00, 0x01};
    pendingAuBytes_.insert(pendingAuBytes_.end(), kStartCode, kStartCode + 4);
    pendingAuBytes_.insert(pendingAuBytes_.end(), nal, nal + size);
}

int HevcDecoder::ensureSession(const HevcSps &sps) {
    const uint32_t codedW = sps.picWidthInLumaSamples;
    const uint32_t codedH = sps.picHeightInLumaSamples;
    const uint32_t reqRefs = std::min<uint32_t>(
        std::max<uint32_t>(static_cast<uint32_t>(sps.spsMaxDecPicBufferingMinus1()) + 1u, 1u),
        phx_vcn_msg::kH265MaxRefPics);
    const uint8_t bitDepth = sps.maxBitDepth();
    if (codedW == 0 || codedH == 0 || (bitDepth != 8u && bitDepth != 10u))
        return -EINVAL;
    if (sessionOpen_) {
        if (codedW > codedWidth_ || codedH > codedHeight_ || reqRefs > maxNumRef_ || bitDepth != maxBitDepth_)
            return -EINVAL;
        return 0;
    }

    const uint32_t align = (cfg_.dpbAlignment != 0u) ? cfg_.dpbAlignment : hevcDpbAlignment(sps);
    const HevcOutputFormat fmt = (bitDepth == 10u && cfg_.preferP010For10Bit)
                                     ? HevcOutputFormat::P010
                                     : HevcOutputFormat::Nv12;
    const uint64_t surfaceBytes = (fmt == HevcOutputFormat::P010)
                                      ? linearP010SurfaceBytes(codedW, codedH, align)
                                      : linearNv12SurfaceBytes(codedW, codedH, align);
    if (surfaceBytes == 0)
        return -EINVAL;

    SessionParams params{};
    params.codec = Codec::Hevc;
    params.maxWidth = codedW;
    params.maxHeight = codedH;
    params.maxNumRef = reqRefs;
    params.streamHandle = cfg_.streamHandle;
    params.maxBitDepth = bitDepth;

    int rc = session_.open(params);
    if (rc != 0)
        return rc;
    rc = session_.submitCreate();
    if (rc != 0) {
        fault_ = rc;
        return rc;
    }
    codedWidth_ = codedW;
    codedHeight_ = codedH;
    maxNumRef_ = reqRefs;
    maxBitDepth_ = bitDepth;
    activeDpbAlignment_ = align;
    outputFormat_ = fmt;
    sessionOpen_ = true;
    return 0;
}

int HevcDecoder::acquireTargetBuffer(uint8_t slot, uint32_t codedWidth, uint32_t codedHeight) {
    if (slot >= HevcParser::kMaxDpbSlots)
        return -EINVAL;
    SlotState &st = slots_[slot];
    if (st.buffer.handle != 0)
        return 0;
    if (!freeTargets_.empty()) {
        const TargetEntry entry = freeTargets_.back();
        freeTargets_.pop_back();
        st.buffer = entry.buffer;
        st.surface = entry.surface;
        return 0;
    }
    const uint64_t bytes = (outputFormat_ == HevcOutputFormat::P010)
                               ? linearP010SurfaceBytes(codedWidth, codedHeight, activeDpbAlignment_)
                               : linearNv12SurfaceBytes(codedWidth, codedHeight, activeDpbAlignment_);
    if (bytes == 0)
        return -EINVAL;
    Transport::Buffer buf = transport_.allocate(bytes, kBufferAlign);
    if (buf.handle == 0 || !buf.cpu) {
        if (buf.handle != 0)
            transport_.release(buf);
        return -ENOMEM;
    }
    const Surface surf = (outputFormat_ == HevcOutputFormat::P010)
                             ? makeLinearP010Surface(buf.va, codedWidth, codedHeight, activeDpbAlignment_)
                             : makeLinearNv12Surface(buf.va, codedWidth, codedHeight, activeDpbAlignment_);
    if (surf.lumaVa == 0) {
        transport_.release(buf);
        return -EINVAL;
    }
    st.buffer = buf;
    st.surface = surf;
    return 0;
}

void HevcDecoder::recycleTargetBuffer(uint8_t slot) {
    if (slot >= HevcParser::kMaxDpbSlots)
        return;
    SlotState &st = slots_[slot];
    if (st.buffer.handle != 0) {
        freeTargets_.push_back(TargetEntry{st.buffer, st.surface});
        st.buffer = Transport::Buffer{};
        st.surface = Surface{};
    }
}

int HevcDecoder::ensureDpbBuffer(uint8_t slot, uint32_t codedWidth, uint32_t codedHeight) {
    if (slot >= HevcParser::kMaxDpbSlots)
        return -EINVAL;
    SlotState &st = slots_[slot];
    if (st.dpbBuffer.handle != 0)
        return 0;
    if (!freeDpbs_.empty()) {
        const TargetEntry entry = freeDpbs_.back();
        freeDpbs_.pop_back();
        st.dpbBuffer = entry.buffer;
        st.dpbSurface = entry.surface;
        return 0;
    }
    const uint64_t bytes = (outputFormat_ == HevcOutputFormat::P010)
                               ? linearP010SurfaceBytes(codedWidth, codedHeight, activeDpbAlignment_)
                               : linearNv12SurfaceBytes(codedWidth, codedHeight, activeDpbAlignment_);
    if (bytes == 0)
        return -EINVAL;
    Transport::Buffer dpbBuf = transport_.allocate(bytes, kBufferAlign);
    if (dpbBuf.handle == 0 || !dpbBuf.cpu) {
        if (dpbBuf.handle != 0)
            transport_.release(dpbBuf);
        return -ENOMEM;
    }
    const Surface dpbSurf = (outputFormat_ == HevcOutputFormat::P010)
                                ? makeLinearP010Surface(dpbBuf.va, codedWidth, codedHeight, activeDpbAlignment_)
                                : makeLinearNv12Surface(dpbBuf.va, codedWidth, codedHeight, activeDpbAlignment_);
    if (dpbSurf.lumaVa == 0) {
        transport_.release(dpbBuf);
        return -EINVAL;
    }
    st.dpbBuffer = dpbBuf;
    st.dpbSurface = dpbSurf;
    return 0;
}

void HevcDecoder::recycleDpbBuffer(uint8_t slot) {
    if (slot >= HevcParser::kMaxDpbSlots)
        return;
    SlotState &st = slots_[slot];
    if (st.dpbBuffer.handle != 0) {
        freeDpbs_.push_back(TargetEntry{st.dpbBuffer, st.dpbSurface});
        st.dpbBuffer = Transport::Buffer{};
        st.dpbSurface = Surface{};
    }
}

void HevcDecoder::reclaimInactiveDpbBuffers(const HevcPicture &pic) {
    bool activeRef[HevcParser::kMaxDpbSlots]{};
    for (uint32_t idx = 0; idx < pic.referenceSlotCount; idx++) {
        const uint8_t refSlot = pic.refSlotIndex[idx];
        if (refSlot < HevcParser::kMaxDpbSlots)
            activeRef[refSlot] = true;
    }
    if (pic.slotIndex < HevcParser::kMaxDpbSlots)
        activeRef[pic.slotIndex] = true;
    for (uint8_t slot = 0; slot < HevcParser::kMaxDpbSlots; slot++) {
        if (!activeRef[slot] && slots_[slot].dpbBuffer.handle != 0)
            recycleDpbBuffer(slot);
        if (!activeRef[slot] && !slots_[slot].inReorderQueue && !slots_[slot].inReadyQueue &&
            !slots_[slot].heldByCaller) {
            (void)parser_.releaseSlot(slot);
        }
    }
}

int HevcDecoder::ensureBitstreamBuffer(size_t requiredBytes) {
    if (requiredBytes == 0)
        return -EINVAL;
    const size_t aligned = alignUpSize(std::max(requiredBytes, kMinBitstreamBytes), kBufferAlign);
    if (bitstreamBuf_.handle != 0 && bitstreamBuf_.size >= aligned)
        return 0;
    if (bitstreamBuf_.handle != 0) {
        transport_.release(bitstreamBuf_);
        bitstreamBuf_ = Transport::Buffer{};
    }
    Transport::Buffer buf = transport_.allocate(aligned, kBufferAlign);
    if (buf.handle == 0 || !buf.cpu) {
        if (buf.handle != 0)
            transport_.release(buf);
        return -ENOMEM;
    }
    bitstreamBuf_ = buf;
    return 0;
}

void HevcDecoder::emitFrame(const DecodedFrame &frame) {
    framesOutput_++;
    if (onFrame_) {
        onFrame_(frame);
        recycleTargetBuffer(frame.slotIndex);
        parser_.releaseSlot(frame.slotIndex);
        return;
    }
    slots_[frame.slotIndex].inReadyQueue = true;
    readyFrames_.push_back(frame);
}

void HevcDecoder::drainReorderAll() {
    while (!reorderQueue_.empty()) {
        auto best = std::min_element(reorderQueue_.begin(), reorderQueue_.end(),
                                     [](const DecodedFrame &a, const DecodedFrame &b) {
                                         if (a.poc != b.poc)
                                             return a.poc < b.poc;
                                         return a.decodeOrder < b.decodeOrder;
                                     });
        const DecodedFrame frame = *best;
        reorderQueue_.erase(best);
        slots_[frame.slotIndex].inReorderQueue = false;
        emitFrame(frame);
    }
}

void HevcDecoder::drainReorderToWindow(uint32_t windowSize) {
    while (reorderQueue_.size() > windowSize) {
        auto best = std::min_element(reorderQueue_.begin(), reorderQueue_.end(),
                                     [](const DecodedFrame &a, const DecodedFrame &b) {
                                         if (a.poc != b.poc)
                                             return a.poc < b.poc;
                                         return a.decodeOrder < b.decodeOrder;
                                     });
        const DecodedFrame frame = *best;
        reorderQueue_.erase(best);
        slots_[frame.slotIndex].inReorderQueue = false;
        emitFrame(frame);
    }
}

int HevcDecoder::decodePicture(const HevcPicture &pic, const std::vector<uint8_t> &auBytes) {
    if (!pic.sps || !pic.pps || auBytes.empty() || auBytes.size() > 0xffffffffu)
        return -EINVAL;
    if (pic.referenceSlotCount > phx_vcn_msg::kH265MaxRefPics)
        return -EINVAL;
    CropRect crop{};
    if (!computeHevcCropRect(*pic.sps, crop))
        return -EINVAL;

    int rc = ensureSession(*pic.sps);
    if (rc != 0)
        return rc;

    // IDR/BLA IRAP resets the POC epoch: drain prior GOP frames first.
    if (pic.idr || (pic.irap && pic.header.noOutputOfPriorPicsFlag))
        drainReorderAll();

    if (pic.slotIndex >= HevcParser::kMaxDpbSlots)
        return -EINVAL;
    const SlotState &dstSlot = slots_[pic.slotIndex];
    if (dstSlot.inReorderQueue || dstSlot.inReadyQueue || dstSlot.heldByCaller)
        return -EBUSY;

    reclaimInactiveDpbBuffers(pic);
    rc = acquireTargetBuffer(pic.slotIndex, codedWidth_, codedHeight_);
    if (rc != 0)
        return rc;
    rc = ensureDpbBuffer(pic.slotIndex, codedWidth_, codedHeight_);
    if (rc != 0) {
        recycleTargetBuffer(pic.slotIndex);
        return rc;
    }

    Surface refSurfaces[HevcParser::kMaxDpbSlots];
    uint32_t refIds[HevcParser::kMaxDpbSlots];
    uint32_t numRefs = 0;
    for (uint32_t idx = 0; idx < pic.referenceSlotCount; idx++) {
        const uint8_t refSlot = pic.refSlotIndex[idx];
        if (refSlot >= HevcParser::kMaxDpbSlots || slots_[refSlot].dpbBuffer.handle == 0)
            return -EINVAL;
        refSurfaces[numRefs] = slots_[refSlot].dpbSurface;
        refIds[numRefs] = refSlot;
        numRefs++;
    }
    refSurfaces[numRefs] = slots_[pic.slotIndex].dpbSurface;
    refIds[numRefs] = pic.slotIndex;
    numRefs++;

    phx_vcn_msg::MessageHevc hevcMsg{};
    phx_vcn_msg::HevcIts hevcIts{};
    uint32_t dpbArraySize = 0;
    if (!buildHevcMessage(pic, hevcMsg, hevcIts, dpbArraySize, outputFormat_))
        return -EINVAL;

    rc = ensureBitstreamBuffer(auBytes.size());
    if (rc != 0)
        return rc;
    memcpy(bitstreamBuf_.cpu, auBytes.data(), auBytes.size());
    transport_.flushCpuWrites(bitstreamBuf_, 0, auBytes.size());

    Picture vcnPic{};
    vcnPic.width = pic.sps->picWidthInLumaSamples;
    vcnPic.height = pic.sps->picHeightInLumaSamples;
    vcnPic.bitstreamVa = bitstreamBuf_.va;
    vcnPic.bitstreamSize = static_cast<uint32_t>(auBytes.size());
    vcnPic.curId = pic.slotIndex;
    vcnPic.target = slots_[pic.slotIndex].surface;
    vcnPic.refs = refSurfaces;
    vcnPic.refIds = refIds;
    vcnPic.numRefs = numRefs;
    vcnPic.hevc = &hevcMsg;
    vcnPic.hevcIts = &hevcIts;
    vcnPic.dpbArraySize = dpbArraySize;
    vcnPic.lowLatency = cfg_.lowLatency ? 1u : 0u;

    rc = session_.decode(vcnPic);
    if (rc != 0) {
        if (session_.sessionState() == SessionState::Faulted)
            fault_ = session_.fault();
        return rc;
    }
    if (!pic.isReference)
        recycleDpbBuffer(pic.slotIndex);

    picturesDecoded_++;
    if (!pic.picOutputFlag) {
        recycleTargetBuffer(pic.slotIndex);
        parser_.releaseSlot(pic.slotIndex);
        return 0;
    }

    DecodedFrame frame{};
    frame.slotIndex = pic.slotIndex;
    frame.bufferHandle = slots_[pic.slotIndex].buffer.handle;
    frame.surface = slots_[pic.slotIndex].surface;
    frame.cpu = slots_[pic.slotIndex].buffer.cpu;
    frame.bufferSize = slots_[pic.slotIndex].buffer.size;
    frame.crop = crop;
    frame.poc = pic.picOrderCntVal;
    frame.decodeOrder = picturesDecoded_;
    frame.idr = pic.idr;
    frame.isReference = pic.isReference;

    uint32_t window = cfg_.lowLatency ? 0u : cfg_.maxReorderFrames;
    if (!cfg_.lowLatency && window == 0u)
        window = std::min<uint32_t>(pic.sps->spsMaxNumReorderPics(), HevcParser::kMaxDpbSlots - 1u);

    if (window == 0u) {
        emitFrame(frame);
    } else {
        slots_[pic.slotIndex].inReorderQueue = true;
        reorderQueue_.push_back(frame);
        drainReorderToWindow(window);
    }
    return 0;
}

int HevcDecoder::feedNal(const uint8_t *nal, size_t size) {
    if (closed_)
        return -EINVAL;
    if (fault_ != 0)
        return fault_;
    if (!nal || size == 0)
        return 0;
    if (size < 2)
        return -EINVAL;

    const uint8_t nalType = (nal[0] >> 1) & 0x3fu;
    const bool isSlice = isHevcSliceNal(nalType);
    const HevcParser::Result res = parser_.parseNal(nal, size);
    if (!res.ok)
        return -EINVAL;

    if (res.completedPicture) {
        const int rc = decodePicture(res.picture, pendingAuBytes_);
        pendingAuBytes_.clear();
        if (rc != 0)
            return rc;
    }
    if (isSlice)
        appendSliceNal(nal, size);
    return 0;
}

int HevcDecoder::feedAnnexB(const uint8_t *data, size_t size) {
    if (closed_)
        return -EINVAL;
    if (fault_ != 0)
        return fault_;
    const std::vector<NalUnit> units = splitAnnexB(data, size);
    for (const NalUnit &u : units) {
        const int rc = feedNal(u.data, u.size);
        if (rc != 0)
            return rc;
    }
    return 0;
}

int HevcDecoder::feedLengthPrefixed(const uint8_t *data, size_t size, uint32_t lengthSize) {
    if (closed_)
        return -EINVAL;
    if (fault_ != 0)
        return fault_;
    if (lengthSize != 1 && lengthSize != 2 && lengthSize != 4)
        return -EINVAL;
    const std::vector<NalUnit> units = splitLengthPrefixed(data, size, lengthSize);
    for (const NalUnit &u : units) {
        const int rc = feedNal(u.data, u.size);
        if (rc != 0)
            return rc;
    }
    return 0;
}

int HevcDecoder::flush() {
    if (closed_)
        return -EINVAL;
    if (fault_ != 0)
        return fault_;
    const HevcParser::Result res = parser_.flush();
    if (!res.ok)
        return -EINVAL;
    if (res.completedPicture) {
        const int rc = decodePicture(res.picture, pendingAuBytes_);
        pendingAuBytes_.clear();
        if (rc != 0)
            return rc;
    }
    drainReorderAll();
    return 0;
}

bool HevcDecoder::popFrame(DecodedFrame &out) {
    if (readyFrames_.empty())
        return false;
    out = readyFrames_.front();
    readyFrames_.pop_front();
    slots_[out.slotIndex].inReadyQueue = false;
    slots_[out.slotIndex].heldByCaller = true;
    return true;
}

bool HevcDecoder::releaseFrame(uint8_t slotIndex) {
    if (slotIndex >= HevcParser::kMaxDpbSlots || !slots_[slotIndex].heldByCaller)
        return false;
    slots_[slotIndex].heldByCaller = false;
    recycleTargetBuffer(slotIndex);
    parser_.releaseSlot(slotIndex);
    return true;
}

void HevcDecoder::releaseOwnedBuffers() {
    if (bitstreamBuf_.handle != 0) {
        transport_.release(bitstreamBuf_);
        bitstreamBuf_ = Transport::Buffer{};
    }
    for (uint32_t idx = 0; idx < HevcParser::kMaxDpbSlots; idx++) {
        if (slots_[idx].buffer.handle != 0) {
            transport_.release(slots_[idx].buffer);
        }
        if (slots_[idx].dpbBuffer.handle != 0) {
            transport_.release(slots_[idx].dpbBuffer);
        }
        slots_[idx] = SlotState{};
    }
    for (TargetEntry &entry : freeTargets_) {
        if (entry.buffer.handle != 0)
            transport_.release(entry.buffer);
    }
    freeTargets_.clear();
    for (TargetEntry &entry : freeDpbs_) {
        if (entry.buffer.handle != 0)
            transport_.release(entry.buffer);
    }
    freeDpbs_.clear();
}

int HevcDecoder::close() {
    if (closed_)
        return 0;
    const int rc = session_.close();
    if (rc != 0) {
        fault_ = rc;
        return rc;
    }
    releaseOwnedBuffers();
    pendingAuBytes_.clear();
    reorderQueue_.clear();
    readyFrames_.clear();
    sessionOpen_ = false;
    closed_ = true;
    return 0;
}

} // namespace phx_vcn
