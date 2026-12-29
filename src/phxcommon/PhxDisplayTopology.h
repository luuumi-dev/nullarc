#ifndef PHX_DISPLAY_TOPOLOGY_H
#define PHX_DISPLAY_TOPOLOGY_H

#include <stdint.h>
#include "PhxDisplayModel.h"

enum class PhxConnectorType : uint8_t { EmbeddedDisplayPort, DisplayPort, Hdmi };
enum class PhxPlaneRole : uint8_t { Primary, Overlay, Cursor };
enum class PhxAtomicError : uint8_t { None, InvalidTopology, InvalidArgument, NotFound, Disconnected, UnsupportedMode,
                                      UnsupportedPlane, UnsupportedFormat, UnsupportedColor, InvalidLayout,
                                      StaleGeneration, StaleVblank, FencePending, Busy, Timeout, NoPresentPath,
                                      SequenceExhausted, GenerationExhausted };

struct PhxConnectorModel {
    uint8_t id{0};
    PhxConnectorType type{PhxConnectorType::EmbeddedDisplayPort};
    bool connected{false}, hdr10{false}, displayP3{false}, nv12{false}, p010{false};
    uint8_t maxBpc{8}, modeCount{0};
    PhxDisplayMode modes[8]{};
    PhxPresentCaps present{};
};

struct PhxPlaneModel {
    uint8_t id{0};
    PhxPlaneRole role{PhxPlaneRole::Primary};
    uint32_t formatMask{0};
    uint32_t minWidth{1}, minHeight{1}, maxWidth{0}, maxHeight{0};
    bool scaling{false}, alpha{false};
};

inline uint32_t phxPlaneFormatBit(PhxPixelFormat format) {
    return format < PhxPixelFormat::Unknown ? (1u << static_cast<uint8_t>(format)) : 0;
}

struct PhxAtomicDisplayRequest {
    uint8_t connectorId{0}, primaryPlaneId{0};
    uint64_t generation{0}, targetVblank{0};
    PhxDisplayMode mode{};
    PhxSurface surface{};
};

struct PhxAtomicDisplayEnvironment {
    uint64_t currentVblank{0}, retiredRenderFence{0};
    bool queuesDrained{false}, displayIdle{false}, backendAck{false};
};

struct PhxAtomicDisplayResult {
    uint64_t sequence{0}, generation{0}, targetVblank{0};
    PhxPresentPath path{PhxPresentPath::Diagnostic};
    uint8_t connectorId{0}, primaryPlaneId{0};
};

// Host-testable atomic validation for one primary plane. It models policy and rollback; backend callbacks still own
// actual modeset, link training, vblank latch, and buffer release.
class PhxDisplayTopologyModel {
public:
    static constexpr uint8_t MaxConnectors = 4;
    static constexpr uint8_t MaxPlanes = 8;

    PhxAtomicError configure(const PhxConnectorModel *connectors, uint8_t connectorCount,
                             const PhxPlaneModel *planes, uint8_t planeCount, uint64_t generation) {
        if (!connectors || !planes || !connectorCount || connectorCount > MaxConnectors || !planeCount ||
            planeCount > MaxPlanes || !generation) return PhxAtomicError::InvalidArgument;
        for (uint8_t i = 0; i < connectorCount; ++i) {
            const auto &c = connectors[i];
            if (c.id >= 8 || c.type > PhxConnectorType::Hdmi || c.maxBpc < 8 || c.maxBpc > 16 ||
                c.modeCount > 8 || c.present.generation != generation) return PhxAtomicError::InvalidTopology;
            if (c.connected && !c.modeCount) return PhxAtomicError::InvalidTopology;
            for (uint8_t m = 0; m < c.modeCount; ++m)
                if (!phxDisplayModeValid(c.modes[m])) return PhxAtomicError::InvalidTopology;
            for (uint8_t j = 0; j < i; ++j)
                if (connectors[j].id == c.id) return PhxAtomicError::InvalidTopology;
        }
        for (uint8_t i = 0; i < planeCount; ++i) {
            const auto &p = planes[i];
            if (p.id >= 16 || p.role > PhxPlaneRole::Cursor || !p.formatMask || !p.minWidth || !p.minHeight ||
                p.maxWidth < p.minWidth || p.maxHeight < p.minHeight) return PhxAtomicError::InvalidTopology;
            for (uint8_t j = 0; j < i; ++j)
                if (planes[j].id == p.id) return PhxAtomicError::InvalidTopology;
        }
        for (uint8_t i = 0; i < connectorCount; ++i) connectors_[i] = connectors[i];
        for (uint8_t i = 0; i < planeCount; ++i) planes_[i] = planes[i];
        connectorCount_ = connectorCount;
        planeCount_ = planeCount;
        generation_ = generation;
        sequence_ = 0;
        activeConnectorId_ = 0xFF;
        activeModeIndex_ = 0;
        for (uint8_t i = 0; i < connectorCount_; ++i) {
            if (!connectors_[i].connected) continue;
            connectors_[i].present.scanoutWidth = connectors_[i].modes[0].width;
            connectors_[i].present.scanoutHeight = connectors_[i].modes[0].height;
            activeConnectorId_ = connectors_[i].id;
            break;
        }
        configured_ = true;
        return PhxAtomicError::None;
    }

    uint64_t generation() const { return generation_; }
    uint64_t sequence() const { return sequence_; }

    PhxAtomicError setMode(uint8_t connectorId, const PhxDisplayMode &mode, uint64_t expectedGeneration,
                           bool queuesDrained, bool displayIdle, bool backendAck, uint64_t *newGeneration) {
        if (!configured_ || !newGeneration || !phxDisplayModeValid(mode)) return PhxAtomicError::InvalidArgument;
        if (expectedGeneration != generation_) return PhxAtomicError::StaleGeneration;
        PhxConnectorModel *connector = findConnector(connectorId);
        if (!connector) return PhxAtomicError::NotFound;
        if (!connector->connected) return PhxAtomicError::Disconnected;
        int selected = -1;
        for (uint8_t i = 0; i < connector->modeCount; ++i)
            if (sameMode(mode, connector->modes[i])) { selected = i; break; }
        if (selected < 0) return PhxAtomicError::UnsupportedMode;
        if (activeConnectorId_ == connectorId && activeModeIndex_ == selected) {
            *newGeneration = generation_;
            return PhxAtomicError::None;
        }
        if (!queuesDrained || !displayIdle) return PhxAtomicError::Busy;
        if (!backendAck) return PhxAtomicError::Timeout;
        if (generation_ == UINT64_MAX) return PhxAtomicError::GenerationExhausted;
        ++generation_;
        connector->present.generation = generation_;
        connector->present.scanoutWidth = mode.width;
        connector->present.scanoutHeight = mode.height;
        activeConnectorId_ = connectorId;
        activeModeIndex_ = static_cast<uint8_t>(selected);
        *newGeneration = generation_;
        return PhxAtomicError::None;
    }

    PhxAtomicError commit(const PhxAtomicDisplayRequest &request, const PhxAtomicDisplayEnvironment &env,
                          PhxAtomicDisplayResult *result) {
        if (!configured_ || !result) return PhxAtomicError::InvalidArgument;
        if (request.generation != generation_ || request.surface.generation != generation_)
            return PhxAtomicError::StaleGeneration;
        if (request.targetVblank <= env.currentVblank) return PhxAtomicError::StaleVblank;
        if (!env.queuesDrained || !env.displayIdle) return PhxAtomicError::Busy;
        if (!env.backendAck) return PhxAtomicError::Timeout;
        if (request.surface.renderFence > env.retiredRenderFence) return PhxAtomicError::FencePending;

        const PhxConnectorModel *connector = nullptr;
        for (uint8_t i = 0; i < connectorCount_; ++i)
            if (connectors_[i].id == request.connectorId) { connector = &connectors_[i]; break; }
        if (!connector) return PhxAtomicError::NotFound;
        if (!connector->connected) return PhxAtomicError::Disconnected;
        if (request.connectorId != activeConnectorId_ ||
            !sameMode(request.mode, connector->modes[activeModeIndex_])) return PhxAtomicError::UnsupportedMode;
        bool modeSupported = false;
        for (uint8_t i = 0; i < connector->modeCount; ++i)
            if (sameMode(request.mode, connector->modes[i])) { modeSupported = true; break; }
        if (!modeSupported || connector->present.scanoutWidth != request.mode.width ||
            connector->present.scanoutHeight != request.mode.height) return PhxAtomicError::UnsupportedMode;

        const PhxPlaneModel *plane = nullptr;
        for (uint8_t i = 0; i < planeCount_; ++i)
            if (planes_[i].id == request.primaryPlaneId) { plane = &planes_[i]; break; }
        if (!plane || plane->role != PhxPlaneRole::Primary) return PhxAtomicError::UnsupportedPlane;
        const uint32_t formatBit = phxPlaneFormatBit(request.surface.format);
        if (!(plane->formatMask & formatBit)) return PhxAtomicError::UnsupportedFormat;
        if (request.surface.width < plane->minWidth || request.surface.height < plane->minHeight ||
            request.surface.width > plane->maxWidth || request.surface.height > plane->maxHeight)
            return PhxAtomicError::UnsupportedMode;
        const bool scaled = request.surface.width != request.mode.width || request.surface.height != request.mode.height;
        if ((scaled || request.surface.scaling) && !plane->scaling) return PhxAtomicError::UnsupportedMode;
        if (!phxSurfaceLayoutValid(request.surface)) return PhxAtomicError::InvalidLayout;
        if ((request.surface.format == PhxPixelFormat::RGB10A2 || request.surface.format == PhxPixelFormat::P010) &&
            connector->maxBpc < 10) return PhxAtomicError::UnsupportedFormat;
        if ((request.surface.format == PhxPixelFormat::NV12 && !connector->nv12) ||
            (request.surface.format == PhxPixelFormat::P010 && !connector->p010))
            return PhxAtomicError::UnsupportedFormat;
        if ((request.surface.color == PhxColorSpace::Rec2020PQ && !connector->hdr10) ||
            (request.surface.color == PhxColorSpace::DisplayP3 && !connector->displayP3))
            return PhxAtomicError::UnsupportedColor;
        const PhxPresentDecision path = phxChoosePresentPath(request.surface, connector->present);
        if (path.error != PhxPresentError::None || path.path == PhxPresentPath::Diagnostic)
            return PhxAtomicError::NoPresentPath;
        if (sequence_ == UINT64_MAX) return PhxAtomicError::SequenceExhausted;

        PhxAtomicDisplayResult committed{};
        committed.sequence = sequence_ + 1;
        committed.generation = generation_;
        committed.targetVblank = request.targetVblank;
        committed.path = path.path;
        committed.connectorId = connector->id;
        committed.primaryPlaneId = plane->id;
        sequence_ = committed.sequence;
        *result = committed;
        return PhxAtomicError::None;
    }

private:
    PhxConnectorModel *findConnector(uint8_t id) {
        for (uint8_t i = 0; i < connectorCount_; ++i)
            if (connectors_[i].id == id) return &connectors_[i];
        return nullptr;
    }

    static bool sameMode(const PhxDisplayMode &a, const PhxDisplayMode &b) {
        return a.width == b.width && a.height == b.height && a.totalWidth == b.totalWidth &&
               a.totalHeight == b.totalHeight && a.pixelClockKHz == b.pixelClockKHz &&
               a.refreshMilliHz == b.refreshMilliHz;
    }

    PhxConnectorModel connectors_[MaxConnectors]{};
    PhxPlaneModel planes_[MaxPlanes]{};
    uint64_t generation_{0}, sequence_{0};
    uint8_t connectorCount_{0}, planeCount_{0}, activeConnectorId_{0xFF}, activeModeIndex_{0};
    bool configured_{false};
};

#endif
