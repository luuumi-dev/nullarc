// PhxVideo.h — VCN video session, surface layout and client queue model (780M-Audit V4/V5).
// Host-testable; no hardware access, no STL. The kernel/RADV binding drives this model once the VCN self-test passes.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace phx {
namespace video {

enum class PixelFormat : uint8_t { BGRA8 = 0, NV12, P010 };
enum class Result : uint8_t {
    None, BadFormat, BadExtent, BadPlane, Overflow, Unsupported, WouldBlock, InvalidState, NotFound, Busy
};
enum class Transfer : uint8_t { Staging, GpuCopy };

struct Plane {
    uint64_t offset = 0;
    uint64_t pitch = 0;            // bytes per row in the allocation
    uint32_t rows = 0;             // plane rows present in the allocation
    uint32_t visibleRowBytes = 0;  // bytes visible per row
    uint32_t bytesPerElement = 0;
};

struct ImageLayout {
    PixelFormat format = PixelFormat::BGRA8;
    uint32_t width = 0, height = 0;
    uint32_t generation = 0;       // bumped on resolution/profile change; old planes never mix with the new one
    uint64_t allocationBytes = 0;
    uint32_t planeCount = 0;
    Plane planes[2];
    // Colour metadata that has to survive transfer: range, matrix, primaries, transfer, chroma location, crop.
    uint32_t range = 0, matrix = 0, primaries = 0, transfer = 0, chromaLocation = 0;
    uint32_t cropX = 0, cropY = 0, cropW = 0, cropH = 0;
};

inline uint32_t planeBytesPerElement(PixelFormat fmt, unsigned plane) {
    switch (fmt) {
    case PixelFormat::BGRA8: return plane == 0 ? 4 : 0;
    case PixelFormat::NV12:  return plane == 0 ? 1 : 2;   // UV: two bytes per 2x2 block -> 2 per pair
    case PixelFormat::P010:  return plane == 0 ? 2 : 4;
    }
    return 0;
}

// Checks offset <= allocation, visibleRow <= pitch, rows <= (allocation - offset) / pitch (pitch != 0), overflow-free
// and no Y/UV overlap. Never derives the UV layout from the Y area: each plane has its own offset and pitch.
inline Result validateLayout(const ImageLayout &img) {
    if (img.width == 0 || img.height == 0) return Result::BadExtent;
    const bool lumaOnly = img.format == PixelFormat::BGRA8;
    if (img.planeCount != (lumaOnly ? 1u : 2u)) return Result::BadFormat;
    if (!lumaOnly && ((img.width & 1u) || (img.height & 1u))) return Result::BadExtent;
    if (img.cropW || img.cropH) {
        if (img.cropX > img.width || img.cropY > img.height || img.cropW > img.width ||
            img.cropH > img.height || img.cropX + img.cropW > img.width || img.cropY + img.cropH > img.height)
            return Result::BadExtent;
    }
    uint64_t planeEnd[2] = { 0, 0 };
    for (unsigned i = 0; i < img.planeCount; i++) {
        const Plane &p = img.planes[i];
        const uint32_t bpe = planeBytesPerElement(img.format, i);
        if (!bpe || p.bytesPerElement != bpe) return Result::BadPlane;
        const uint32_t expectedRows = i == 1 ? img.height / 2 : img.height;
        if (p.rows != expectedRows) return Result::BadPlane;
        if (p.offset > img.allocationBytes) return Result::BadPlane;
        if (p.visibleRowBytes == 0 || p.visibleRowBytes > p.pitch) return Result::BadPlane;
        if (p.pitch == 0) return Result::BadPlane;
        const uint64_t avail = img.allocationBytes - p.offset;
        if (p.rows > avail / p.pitch) return Result::BadPlane;
        const uint64_t end = p.offset + p.pitch * p.rows;
        if (end < p.offset || end > img.allocationBytes) return Result::BadPlane;
        planeEnd[i] = end;
    }
    if (img.planeCount == 2 && img.planes[1].offset < planeEnd[0]) return Result::BadPlane;
    return Result::None;
}

// Builds a compact or padded plane layout. NV12: Y 1 B/elem, UV 2 B/elem; P010: Y 2 B/elem, UV 4 B/elem. For an even
// coded extent both planes have the same visible row length in bytes and the UV height is half.
inline Result makeLayout(PixelFormat fmt, uint32_t width, uint32_t height, uint64_t allocationBytes,
                         uint64_t pitchY, uint64_t uvOffset, uint64_t pitchUV, ImageLayout &out) {
    out = ImageLayout{};
    out.format = fmt;
    out.width = width;
    out.height = height;
    out.allocationBytes = allocationBytes;
    if (width == 0 || height == 0) return Result::BadExtent;
    const uint32_t bpeY = planeBytesPerElement(fmt, 0);
    if (!bpeY) return Result::BadFormat;
    if (width > 0xFFFFFFFFu / bpeY) return Result::Overflow;
    const uint32_t visible = width * bpeY;
    const uint64_t rowsY = height;
    if (pitchY == 0) pitchY = visible;
    if (pitchY > 0xFFFFFFFFull) return Result::Overflow;
    if (pitchY < visible) return Result::BadPlane;
    out.planeCount = fmt == PixelFormat::BGRA8 ? 1u : 2u;
    out.planes[0] = Plane{ 0, pitchY, height, visible, bpeY };
    if (out.planeCount == 2) {
        if ((width & 1u) || (height & 1u)) return Result::BadExtent;
        const uint32_t bpeUV = planeBytesPerElement(fmt, 1);
        const uint64_t rowsUV = rowsY / 2;
        if (uvOffset == 0 || uvOffset < pitchY * rowsY) return Result::BadPlane;
        if (pitchUV == 0) pitchUV = visible;
        if (pitchUV > 0xFFFFFFFFull || pitchUV < visible) return Result::BadPlane;
        out.planes[1] = Plane{ uvOffset, pitchUV, static_cast<uint32_t>(rowsUV), visible, bpeUV };
    }
    const Result r = validateLayout(out);
    if (r != Result::None) out = ImageLayout{};
    return r;
}

// The reference path is a per-row staging copy. A direct/shared GPU path is allowed only with identical planes,
// same tiling, bind alignment and proven synchronisation; NV12/P010 never goes straight into the current BGRA8
// display branch.
inline Transfer decideTransfer(const ImageLayout &src, const ImageLayout &dst, bool sameTiling, bool bindAligned,
                               bool syncProven) {
    if (src.format != dst.format) return Transfer::Staging;
    if (src.width != dst.width || src.height != dst.height || src.generation != dst.generation) return Transfer::Staging;
    if (src.planeCount != dst.planeCount) return Transfer::Staging;
    for (unsigned i = 0; i < src.planeCount; i++) {
        const Plane &a = src.planes[i], &b = dst.planes[i];
        if (a.offset != b.offset || a.pitch != b.pitch || a.rows != b.rows || a.visibleRowBytes != b.visibleRowBytes ||
            a.bytesPerElement != b.bytesPerElement)
            return Transfer::Staging;
    }
    if (src.range != dst.range || src.matrix != dst.matrix || src.primaries != dst.primaries ||
        src.transfer != dst.transfer || src.chromaLocation != dst.chromaLocation)
        return Transfer::Staging;
    if (src.cropX != dst.cropX || src.cropY != dst.cropY || src.cropW != dst.cropW || src.cropH != dst.cropH)
        return Transfer::Staging;
    if (!sameTiling || !bindAligned || !syncProven) return Transfer::Staging;
    return Transfer::GpuCopy;
}

// One logical video frame: Begin -> [Control RESET/params] -> Decode/Encode -> End.
enum class VideoOp : uint8_t { Begin, Control, Decode, Encode, End };
struct OpList { VideoOp ops[4]; uint8_t count = 0; };
inline OpList planDecodeFrame(bool newStream) {
    OpList l;
    l.ops[l.count++] = VideoOp::Begin;
    if (newStream) l.ops[l.count++] = VideoOp::Control;   // RESET at a new session
    l.ops[l.count++] = VideoOp::Decode;
    l.ops[l.count++] = VideoOp::End;
    return l;
}
inline OpList planEncodeFrame(bool reconfigure) {
    OpList l;
    l.ops[l.count++] = VideoOp::Begin;
    if (reconfigure) l.ops[l.count++] = VideoOp::Control; // params/timebase change
    l.ops[l.count++] = VideoOp::Encode;
    l.ops[l.count++] = VideoOp::End;
    return l;
}

enum class Direction : uint8_t { Decode = 1, Encode = 2 };
inline uint32_t directionBit(Direction d) { return d == Direction::Decode ? 1u : 2u; }
inline const char *directionName(Direction d) { return d == Direction::Decode ? "decode" : "encode"; }

enum class TicketState : uint8_t { Pending, Complete, Failed, DeviceLost };
inline const char *ticketStateName(TicketState s) {
    switch (s) {
    case TicketState::Pending: return "Pending";
    case TicketState::Complete: return "Complete";
    case TicketState::Failed: return "Failed";
    case TicketState::DeviceLost: return "DeviceLost";
    }
    return "?";
}

struct Ticket {
    uint32_t generation = 0, instance = 0, queue = 0;
    uint64_t seq = 0;
    TicketState state = TicketState::Pending;
    bool softwareFallback = false;
};

struct ResultItem {
    uint64_t seq = 0;
    TicketState state = TicketState::Failed;
    bool softwareFallback = false;
};

enum class SessionState : uint8_t { Idle, Open, Draining, Closed };

// Per-session queue: fixed depth, WouldBlock before accepting work, exactly one result per accepted ticket,
// software-fallback results counted separately, drain blocks new submissions and completes waiters, reset
// invalidates every pending ticket with DeviceLost.
class SessionQueue {
public:
    static constexpr uint32_t kMaxPending = 4;
    static constexpr uint32_t kMaxResults = 8;

    // open: fixes generation, session id, direction, codec/profile, size and format for this stream generation.
    Result open(uint32_t generation, uint32_t sessionId, uint32_t instance, Direction dir, uint32_t codec,
                uint32_t width, uint32_t height, uint32_t format) {
        if (state_ != SessionState::Idle && state_ != SessionState::Closed) return Result::InvalidState;
        if (generation == 0 || sessionId == 0 || width == 0 || height == 0) return Result::BadExtent;
        const uint8_t dv = static_cast<uint8_t>(dir);
        if (dv != 1 && dv != 2) return Result::BadFormat;
        return openInternal(generation, sessionId, instance, dir, codec, width, height, format);
    }

    Result submit(Ticket &out, bool softwareFallback = false) {
        if (state_ != SessionState::Open) return Result::InvalidState;
        if (pendingCount_ >= kMaxPending) return Result::WouldBlock;
        if (resultCount_ >= kMaxResults) return Result::WouldBlock;
        const uint64_t seq = ++nextSeq_;
        PendingJob &j = pending_[pendingCount_++];
        j.seq = seq;
        j.softwareFallback = softwareFallback;
        out.generation = generation_;
        out.instance = instance_;
        out.queue = direction_ == Direction::Decode ? 0u : 1u;
        out.seq = seq;
        out.state = TicketState::Pending;
        out.softwareFallback = softwareFallback;
        accepted_++;
        if (softwareFallback) softAccepted_++;
        return Result::None;
    }

    // Engine completion callback: exactly one terminal state per accepted ticket.
    Result complete(uint64_t seq, TicketState terminal) {
        if (terminal != TicketState::Complete && terminal != TicketState::Failed && terminal != TicketState::DeviceLost)
            return Result::BadFormat;
        for (uint32_t i = 0; i < pendingCount_; i++) {
            if (pending_[i].seq != seq) continue;
            const bool soft = pending_[i].softwareFallback;
            const bool lost = terminal == TicketState::DeviceLost;
            const bool ok = terminal == TicketState::Complete;
            pending_[i] = pending_[--pendingCount_];
            if (!pushResult(seq, terminal, soft)) {
                // Result ring full: put the job back as pending so the completion is not lost.
                pending_[pendingCount_++] = PendingJob{ seq, soft };
                return Result::WouldBlock;
            }
            if (lost) deviceLost_++;
            if (ok) completed_++;
            else failed_++;
            return Result::None;
        }
        return Result::NotFound;
    }

    Result wait(uint64_t seq, TicketState &outState, bool &outFallback) {
        const ResultItem *r = findResult(seq);
        if (r) { outState = r->state; outFallback = r->softwareFallback; return Result::None; }
        for (uint32_t i = 0; i < pendingCount_; i++) {
            if (pending_[i].seq == seq) {
                outState = TicketState::Pending;
                outFallback = pending_[i].softwareFallback;
                return Result::None;
            }
        }
        return Result::NotFound;
    }

    Result receive(ResultItem &out) {
        if (resultCount_ == 0) return Result::NotFound;
        out = results_[0];
        for (uint32_t i = 1; i < resultCount_; i++) results_[i - 1] = results_[i];
        resultCount_--;
        delivered_++;
        if (out.softwareFallback) softDelivered_++;
        return Result::None;
    }

    // Enters Draining (no new submissions); returns WouldBlock with the remaining count while accepted jobs are
    // unfinished, and closes the session once there are none.
    Result drain(uint32_t &remaining) {
        if (state_ == SessionState::Idle) { remaining = 0; return Result::InvalidState; }
        if (state_ != SessionState::Closed) state_ = SessionState::Draining;
        remaining = pendingCount_;
        if (pendingCount_ != 0) return Result::WouldBlock;
        state_ = SessionState::Closed;
        return Result::None;
    }

    // Resolution/profile change: only after drain (Draining with no pending, or Closed); bumps the stream generation
    // so old layout/planes are never reused, then requires a fresh open().
    Result reconfigure(uint32_t width, uint32_t height, uint32_t format, uint32_t &newStreamGeneration) {
        if (pendingCount_ != 0) return Result::Busy;
        if (state_ != SessionState::Draining && state_ != SessionState::Closed) return Result::InvalidState;
        if (width == 0 || height == 0) return Result::BadExtent;
        width_ = width; height_ = height; format_ = format;
        streamGeneration_++;
        state_ = SessionState::Idle;
        newStreamGeneration = streamGeneration_;
        return Result::None;
    }

    // Device reset: every pending ticket gets one DeviceLost result and is invalidated; generation is bumped.
    Result reset() {
        if (state_ == SessionState::Idle) return Result::InvalidState;
        uint32_t lost = 0;
        while (pendingCount_ > 0) {
            const PendingJob j = pending_[--pendingCount_];
            if (!pushResult(j.seq, TicketState::DeviceLost, j.softwareFallback)) {
                pending_[pendingCount_++] = j;
                return Result::WouldBlock;
            }
            lost++;
            deviceLost_++;
        }
        generation_++;
        state_ = SessionState::Closed;
        lastResetLost_ = lost;
        return Result::None;
    }

    // Client close: unfinished tickets become Failed results (the engine keeps ownership of their resources).
    uint32_t close() {
        uint32_t orphaned = 0;
        while (pendingCount_ > 0) {
            const PendingJob j = pending_[--pendingCount_];
            if (!pushResult(j.seq, TicketState::Failed, j.softwareFallback)) {
                pending_[pendingCount_++] = j;
                break;
            }
            orphaned++;
            failed_++;
            engineOwned_++;
        }
        state_ = SessionState::Closed;
        return orphaned;
    }

    SessionState state() const { return state_; }
    uint32_t pending() const { return pendingCount_; }
    uint32_t results() const { return resultCount_; }
    uint32_t generation() const { return generation_; }
    uint32_t streamGeneration() const { return streamGeneration_; }
    uint32_t sessionId() const { return sessionId_; }
    Direction direction() const { return direction_; }
    uint32_t codec() const { return codec_; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    uint32_t format() const { return format_; }
    uint32_t accepted() const { return accepted_; }
    uint32_t delivered() const { return delivered_; }
    uint32_t completed() const { return completed_; }
    uint32_t failed() const { return failed_; }
    uint32_t deviceLost() const { return deviceLost_; }
    uint32_t engineOwned() const { return engineOwned_; }
    uint32_t softAccepted() const { return softAccepted_; }
    uint32_t softDelivered() const { return softDelivered_; }
    uint32_t lastResetLost() const { return lastResetLost_; }
    uint32_t lastSeq() const { return static_cast<uint32_t>(nextSeq_); }

private:
    struct PendingJob { uint64_t seq; bool softwareFallback; };

    Result openInternal(uint32_t generation, uint32_t sessionId, uint32_t instance, Direction dir, uint32_t codec,
                        uint32_t width, uint32_t height, uint32_t format) {
        generation_ = generation;
        sessionId_ = sessionId;
        instance_ = instance;
        direction_ = dir;
        codec_ = codec;
        width_ = width;
        height_ = height;
        format_ = format;
        state_ = SessionState::Open;
        return Result::None;
    }
    bool pushResult(uint64_t seq, TicketState st, bool soft) {
        if (resultCount_ >= kMaxResults) return false;
        results_[resultCount_++] = ResultItem{ seq, st, soft };
        return true;
    }
    const ResultItem *findResult(uint64_t seq) const {
        for (uint32_t i = 0; i < resultCount_; i++)
            if (results_[i].seq == seq) return &results_[i];
        return nullptr;
    }

    SessionState state_ = SessionState::Idle;
    uint32_t generation_ = 0, sessionId_ = 0, instance_ = 0;
    Direction direction_ = Direction::Decode;
    uint32_t codec_ = 0, width_ = 0, height_ = 0, format_ = 0;
    uint32_t streamGeneration_ = 0;
    uint64_t nextSeq_ = 0;
    PendingJob pending_[kMaxPending] = {};
    uint32_t pendingCount_ = 0;
    ResultItem results_[kMaxResults] = {};
    uint32_t resultCount_ = 0;
    uint32_t accepted_ = 0, delivered_ = 0, completed_ = 0, failed_ = 0, deviceLost_ = 0, engineOwned_ = 0;
    uint32_t softAccepted_ = 0, softDelivered_ = 0, lastResetLost_ = 0;
};

} // namespace video
} // namespace phx
