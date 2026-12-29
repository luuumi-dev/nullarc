#ifndef PHX_PRESENT_H
#define PHX_PRESENT_H

#include <stdint.h>
#include "PhxMode.h"

enum class PhxPixelFormat : uint8_t { BGRA8, RGB10A2, NV12, P010, Unknown };
enum class PhxBacking : uint8_t { HostMemory, PinnedSystem, Vram, ScanoutMemory };
enum class PhxColorSpace : uint8_t { SRGB, DisplayP3, Rec2020PQ };
enum class PhxBufferState : uint8_t { Free, Writing, Ready, FlipPending, Scanning, Quarantined };
enum class PhxPresentError : uint8_t { None, InvalidFormat, InvalidLayout, UnsupportedColor, WrongGeneration,
                                       WrongState, FencePending, StaleLatch, InvalidBufferIndex, StaleSequence,
                                       InvalidVblank };

struct PhxSurface {
    uint32_t width{0}, height{0};
    uint64_t pitch{0}, bytes{0}, generation{0}, renderFence{0}, dmaFence{0};
    PhxPixelFormat format{PhxPixelFormat::Unknown};
    PhxBacking backing{PhxBacking::HostMemory};
    PhxColorSpace color{PhxColorSpace::SRGB};
    bool scaling{false};
};

struct PhxPresentCaps {
    bool directScanout{false}, gpuResolve{false}, dmaCopy{false}, cpuReadable{false};
    bool gpuReadsHostMemory{false};
    bool hdr10{false}, p3{false}, nv12{false}, p010{false};
    uint32_t scanoutWidth{0}, scanoutHeight{0};
    uint64_t generation{0};
};

struct PhxPresentDecision { PhxPresentPath path{PhxPresentPath::Diagnostic}; PhxPresentError error{PhxPresentError::None}; };

inline bool phxSurfaceLayoutValid(const PhxSurface &s) {
    if (!s.width || !s.height || !s.pitch || !s.bytes) return false;
    uint64_t rowBytes = 0;
    switch (s.format) {
    case PhxPixelFormat::BGRA8: rowBytes = (uint64_t)s.width * 4; break;
    case PhxPixelFormat::RGB10A2: rowBytes = (uint64_t)s.width * 4; break;
    case PhxPixelFormat::NV12: rowBytes = s.width; break;
    case PhxPixelFormat::P010: rowBytes = (uint64_t)s.width * 2; break;
    default: return false;
    }
    if (s.pitch < rowBytes || s.height > UINT64_MAX / s.pitch) return false;
    if ((s.format == PhxPixelFormat::NV12 || s.format == PhxPixelFormat::P010) &&
        ((s.width & 1u) || (s.height & 1u) || (s.pitch & 1u))) return false;
    const uint64_t lumaBytes = s.pitch * s.height;
    const uint64_t required = (s.format == PhxPixelFormat::NV12 || s.format == PhxPixelFormat::P010)
                                  ? lumaBytes + lumaBytes / 2 : lumaBytes;
    return required >= lumaBytes && required <= s.bytes;
}

inline PhxPresentDecision phxChoosePresentPath(const PhxSurface &s, const PhxPresentCaps &caps) {
    if (s.format >= PhxPixelFormat::Unknown || s.backing > PhxBacking::ScanoutMemory || s.color > PhxColorSpace::Rec2020PQ)
        return {PhxPresentPath::Diagnostic, PhxPresentError::InvalidFormat};
    if (s.generation != caps.generation)
        return {PhxPresentPath::Diagnostic, PhxPresentError::WrongGeneration};
    if (!phxSurfaceLayoutValid(s)) return {PhxPresentPath::Diagnostic, PhxPresentError::InvalidLayout};
    if (s.color == PhxColorSpace::Rec2020PQ &&
        !((s.format == PhxPixelFormat::RGB10A2 || s.format == PhxPixelFormat::P010) && caps.hdr10))
        return {PhxPresentPath::Diagnostic, PhxPresentError::UnsupportedColor};
    if (s.color == PhxColorSpace::DisplayP3 && !caps.p3)
        return {PhxPresentPath::Diagnostic, PhxPresentError::UnsupportedColor};
    if (s.format == PhxPixelFormat::NV12 && !caps.nv12)
        return {PhxPresentPath::Diagnostic, PhxPresentError::InvalidFormat};
    if (s.format == PhxPixelFormat::P010 && !caps.p010)
        return {PhxPresentPath::Diagnostic, PhxPresentError::InvalidFormat};
    const bool exactMode = s.width == caps.scanoutWidth && s.height == caps.scanoutHeight && !s.scaling;
    if (caps.directScanout && s.backing == PhxBacking::ScanoutMemory && exactMode)
        return {PhxPresentPath::DirectScanout, PhxPresentError::None};
    if (caps.gpuResolve && (s.backing != PhxBacking::HostMemory || caps.gpuReadsHostMemory))
        return {PhxPresentPath::GpuCopy, PhxPresentError::None};
    if (caps.dmaCopy && s.backing != PhxBacking::HostMemory)
        return {PhxPresentPath::GpuCopy, PhxPresentError::None};
    if (caps.cpuReadable) return {PhxPresentPath::CpuCopy, PhxPresentError::None};
    return {PhxPresentPath::Diagnostic, PhxPresentError::InvalidLayout};
}

// One present transaction: the buffer it takes, the resource properties that decide the path, the fences that must
// already be retired before the flip may latch, and the vblank it is scheduled for. `phxValidateTransaction` is the
// single entry point a caller uses before touching a lease; it re-checks format/layout/generation and the fence state
// through the same rules the lease enforces, so an invalid transaction never reaches `queueFlip`.
struct PhxPresentTransaction {
    uint8_t bufferIndex{0};
    PhxSurface surface{};
    uint64_t retiredRenderFence{0}, retiredDmaFence{0};
    uint64_t targetVblank{0};
};

inline PhxPresentError phxValidateTransaction(const PhxPresentTransaction &tx, const PhxPresentCaps &caps) {
    if (tx.bufferIndex >= 3) return PhxPresentError::InvalidBufferIndex;
    if (!tx.targetVblank) return PhxPresentError::InvalidVblank;
    const PhxPresentDecision decision = phxChoosePresentPath(tx.surface, caps);
    if (decision.error != PhxPresentError::None) return decision.error;
    if (tx.surface.renderFence > tx.retiredRenderFence || tx.surface.dmaFence > tx.retiredDmaFence)
        return PhxPresentError::FencePending;
    return PhxPresentError::None;
}

struct PhxPresentBuffer {
    PhxBufferState state{PhxBufferState::Free};
    uint64_t generation{0}, renderFence{0}, dmaFence{0}, flipSequence{0};
};

class PhxPresentLease {
public:
    static constexpr unsigned BufferCount = 3;
    explicit PhxPresentLease(uint64_t generation=1) : generation_(generation) {}
    uint64_t generation() const { return generation_; }
    const PhxPresentBuffer *buffer(unsigned i) const { return i < BufferCount ? &buffers_[i] : nullptr; }
    bool resetGeneration(uint64_t next, bool queuesDrained, bool displayIdle) {
        if (!queuesDrained || !displayIdle || next <= generation_) return false;
        for (const auto &b : buffers_) if (b.state != PhxBufferState::Free) return false;
        generation_ = next;
        return true;
    }
    bool recoverQuarantine(uint64_t next, uint64_t retiredRenderFence, uint64_t retiredDmaFence,
                           bool queuesDrained, bool displayIdle) {
        if (!queuesDrained || !displayIdle || next <= generation_) return false;
        for (const auto &b : buffers_) {
            if (b.state == PhxBufferState::Writing || b.state == PhxBufferState::Ready ||
                b.state == PhxBufferState::FlipPending)
                return false;
            if ((b.state == PhxBufferState::Quarantined || b.state == PhxBufferState::Scanning) &&
                (b.renderFence > retiredRenderFence || b.dmaFence > retiredDmaFence))
                return false;
        }
        generation_ = next;
        lastLatchedSequence_ = lastFlipSequence_;
        for (auto &b : buffers_) {
            b.state = PhxBufferState::Free;
            b.generation = next;
            b.renderFence = b.dmaFence = b.flipSequence = 0;
        }
        return true;
    }
    PhxPresentError beginWrite(unsigned i, uint64_t generation) {
        if (i >= BufferCount) return PhxPresentError::InvalidBufferIndex;
        PhxPresentBuffer &b = buffers_[i];
        if (generation != generation_) return PhxPresentError::WrongGeneration;
        if (b.state != PhxBufferState::Free) return PhxPresentError::WrongState;
        b = {PhxBufferState::Writing, generation_, 0, 0, 0};
        return PhxPresentError::None;
    }
    PhxPresentError markReady(unsigned i, uint64_t renderFence, uint64_t dmaFence, uint64_t generation) {
        if (i >= BufferCount) return PhxPresentError::InvalidBufferIndex;
        PhxPresentBuffer &b = buffers_[i];
        if (generation != generation_ || b.generation != generation_) return PhxPresentError::WrongGeneration;
        if (b.state != PhxBufferState::Writing) return PhxPresentError::WrongState;
        b.renderFence = renderFence;
        b.dmaFence = dmaFence;
        b.state = PhxBufferState::Ready;
        return PhxPresentError::None;
    }
    PhxPresentError queueFlip(unsigned i, uint64_t sequence, uint64_t retiredRenderFence,
                              uint64_t retiredDmaFence, uint64_t generation) {
        if (i >= BufferCount) return PhxPresentError::InvalidBufferIndex;
        PhxPresentBuffer &b = buffers_[i];
        if (generation != generation_ || b.generation != generation_) return PhxPresentError::WrongGeneration;
        if (!sequence || b.state != PhxBufferState::Ready) return PhxPresentError::WrongState;
        if (sequence <= lastFlipSequence_) return PhxPresentError::StaleSequence;
        if (b.renderFence > retiredRenderFence || b.dmaFence > retiredDmaFence) return PhxPresentError::FencePending;
        b.flipSequence = sequence;
        b.state = PhxBufferState::FlipPending;
        lastFlipSequence_ = sequence;
        return PhxPresentError::None;
    }
    // The lease-side entry point for a present transaction: validate the resource and fence state first, then queue the
    // flip under the lease's own generation. A transaction that fails validation never touches the buffer state.
    PhxPresentError queueTransaction(const PhxPresentTransaction &tx, const PhxPresentCaps &caps) {
        const PhxPresentError valid = phxValidateTransaction(tx, caps);
        if (valid != PhxPresentError::None) return valid;
        return queueFlip(tx.bufferIndex, tx.targetVblank, tx.retiredRenderFence, tx.retiredDmaFence,
                         tx.surface.generation);
    }
    PhxPresentError latch(unsigned i, uint64_t sequence, uint64_t generation, uint64_t retiredDmaFence) {
        if (i >= BufferCount) return PhxPresentError::InvalidBufferIndex;
        if (generation != generation_) return PhxPresentError::StaleLatch;
        if (sequence <= lastLatchedSequence_) return PhxPresentError::StaleLatch;
        PhxPresentBuffer &next = buffers_[i];
        if (next.state != PhxBufferState::FlipPending || next.flipSequence != sequence)
            return PhxPresentError::StaleLatch;
        for (auto &b : buffers_) {
            if (b.state == PhxBufferState::Scanning) {
                if (b.dmaFence > retiredDmaFence) {
                    b.state = PhxBufferState::Quarantined;
                    return PhxPresentError::FencePending;
                }
                b.state = PhxBufferState::Free;
                b.generation = generation_;
                b.renderFence = b.dmaFence = b.flipSequence = 0;
            }
        }
        next.state = PhxBufferState::Scanning;
        lastLatchedSequence_ = sequence;
        return PhxPresentError::None;
    }
    PhxPresentError abortFlip(unsigned i, uint64_t sequence, uint64_t generation,
                              uint64_t retiredRenderFence, uint64_t retiredDmaFence, bool noLatchProven) {
        if (i >= BufferCount) return PhxPresentError::InvalidBufferIndex;
        if (generation != generation_) return PhxPresentError::StaleLatch;
        PhxPresentBuffer &b = buffers_[i];
        if (b.state != PhxBufferState::FlipPending || b.flipSequence != sequence)
            return PhxPresentError::StaleLatch;
        if (!noLatchProven || b.renderFence > retiredRenderFence || b.dmaFence > retiredDmaFence) {
            b.state = PhxBufferState::Quarantined;
            return PhxPresentError::FencePending;
        }
        b.state = PhxBufferState::Free;
        b.generation = generation_;
        b.renderFence = b.dmaFence = b.flipSequence = 0;
        return PhxPresentError::None;
    }
    bool quarantine(unsigned i) {
        if (i >= BufferCount) return false;
        buffers_[i].state = PhxBufferState::Quarantined;
        return true;
    }
private:
    uint64_t generation_, lastFlipSequence_{0}, lastLatchedSequence_{0};
    PhxPresentBuffer buffers_[3]{};
};

#endif
