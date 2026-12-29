#ifndef PHX_DPCD_H
#define PHX_DPCD_H

#include <stddef.h>
#include <stdint.h>
#include "PhxDisplayModel.h"

enum class PhxDpcdError : uint8_t { None, InvalidArgument, Truncated, UnsupportedRevision,
                                    UnsupportedLinkRate, InvalidLaneCount };

struct PhxDpcdCaps {
    uint8_t revision{0}, maxLaneCount{0};
    uint16_t maxLinkRateMbps{0};
    bool enhancedFraming{false}, tps3{false}, tps4{false};
};

// Parses the common DPCD receiver-capability bytes (0x000..0x002). UHBR/DP 2.x is deliberately
// rejected until its separate link-rate coding and 128b/132b training path is implemented.
inline PhxDpcdError phxParseDpcdCaps(const uint8_t *bytes, size_t length, PhxDpcdCaps &out) {
    out = PhxDpcdCaps{};
    if (!bytes) return PhxDpcdError::InvalidArgument;
    if (length < 3) return PhxDpcdError::Truncated;

    PhxDpcdCaps parsed{};
    parsed.revision = bytes[0]; // DPCD_REV at 0x000
    if (parsed.revision < 0x10 || parsed.revision > 0x14) return PhxDpcdError::UnsupportedRevision;
    if (parsed.revision >= 0x14 && length < 4) return PhxDpcdError::Truncated;
    switch (bytes[1]) { // MAX_LINK_RATE at 0x001, legacy 8b/10b link-rate codes
    case 0x06: parsed.maxLinkRateMbps = 1620; break;
    case 0x0A: parsed.maxLinkRateMbps = 2700; break;
    case 0x14: parsed.maxLinkRateMbps = 5400; break;
    case 0x1E: parsed.maxLinkRateMbps = 8100; break;
    default: return PhxDpcdError::UnsupportedLinkRate;
    }
    const uint8_t laneCaps = bytes[2]; // MAX_LANE_COUNT at 0x002
    parsed.maxLaneCount = laneCaps & 0x1Fu;
    if (parsed.maxLaneCount != 1 && parsed.maxLaneCount != 2 && parsed.maxLaneCount != 4)
        return PhxDpcdError::InvalidLaneCount;
    parsed.enhancedFraming = parsed.revision >= 0x11 && (laneCaps & 0x80u) != 0;
    parsed.tps3 = parsed.revision >= 0x12 && (laneCaps & 0x40u) != 0;
    parsed.tps4 = parsed.revision >= 0x14 && (bytes[3] & 0x80u) != 0;
    out = parsed;
    return PhxDpcdError::None;
}

inline bool phxDpcdApplyDisplayCaps(const PhxDpcdCaps &dpcd, PhxDisplayCaps &caps) {
    const bool knownRate = dpcd.maxLinkRateMbps == 1620 || dpcd.maxLinkRateMbps == 2700 ||
                           dpcd.maxLinkRateMbps == 5400 || dpcd.maxLinkRateMbps == 8100;
    if (dpcd.revision < 0x10 || dpcd.revision > 0x14 || !knownRate ||
        (dpcd.maxLaneCount != 1 && dpcd.maxLaneCount != 2 && dpcd.maxLaneCount != 4) ||
        (dpcd.enhancedFraming && dpcd.revision < 0x11) || (dpcd.tps3 && dpcd.revision < 0x12) ||
        (dpcd.tps4 && dpcd.revision < 0x14))
        return false;
    caps.dpcdRevision = dpcd.revision;
    caps.maxLinkRateMbps = dpcd.maxLinkRateMbps;
    caps.maxLaneCount = dpcd.maxLaneCount;
    caps.enhancedFraming = dpcd.enhancedFraming;
    caps.tps3 = dpcd.tps3;
    caps.tps4 = dpcd.tps4;
    return true;
}

#endif
