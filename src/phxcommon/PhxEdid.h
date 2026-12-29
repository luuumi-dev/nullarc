#ifndef PHX_EDID_H
#define PHX_EDID_H

#include <stddef.h>
#include <stdint.h>
#include "PhxDisplayModel.h"

enum class PhxEdidError : uint8_t { None, InvalidArgument, Truncated, BadHeader, BadChecksum,
                                    UnsupportedVersion, InvalidExtension, InvalidTiming, TooManyModes, NoUsableMode };

struct PhxEdidInfo {
    static constexpr uint8_t MaxModes = 8;
    PhxDisplayMode modes[MaxModes]{};
    uint8_t modeCount{0}, extensionCount{0}, interlacedModesSkipped{0};
    uint16_t physicalWidthMm{0}, physicalHeightMm{0};
    uint8_t version{0}, revision{0};
};

inline bool phxEdidBlockChecksumValid(const uint8_t *block) {
    uint8_t sum = 0;
    for (unsigned i = 0; i < 128; ++i) sum = static_cast<uint8_t>(sum + block[i]);
    return sum == 0;
}

inline PhxEdidError phxEdidAddDetailedTiming(const uint8_t *dtd, PhxEdidInfo &out) {
    const uint32_t clock10KHz = (uint32_t)dtd[0] | ((uint32_t)dtd[1] << 8);
    if (!clock10KHz) return PhxEdidError::None; // monitor/name/range descriptor, not a timing
    if (dtd[17] & 0x80) {
        if (out.interlacedModesSkipped != UINT8_MAX) ++out.interlacedModesSkipped;
        return PhxEdidError::None; // interlace is intentionally not exposed as a progressive scan mode
    }

    const uint32_t hActive = dtd[2] | ((uint32_t)(dtd[4] & 0xF0) << 4);
    const uint32_t hBlank = dtd[3] | ((uint32_t)(dtd[4] & 0x0F) << 8);
    const uint32_t vActive = dtd[5] | ((uint32_t)(dtd[7] & 0xF0) << 4);
    const uint32_t vBlank = dtd[6] | ((uint32_t)(dtd[7] & 0x0F) << 8);
    if (!hActive || !vActive || !hBlank || !vBlank) return PhxEdidError::InvalidTiming;

    PhxDisplayMode mode{};
    mode.width = hActive;
    mode.height = vActive;
    mode.totalWidth = hActive + hBlank;
    mode.totalHeight = vActive + vBlank;
    mode.pixelClockKHz = clock10KHz * 10u;
    const uint64_t denominator = (uint64_t)mode.totalWidth * mode.totalHeight;
    if (!denominator) return PhxEdidError::InvalidTiming;
    mode.refreshMilliHz = static_cast<uint32_t>(((uint64_t)mode.pixelClockKHz * 1000000ull + denominator / 2) /
                                                denominator);
    if (!phxDisplayModeValid(mode)) return PhxEdidError::InvalidTiming;
    for (uint8_t i = 0; i < out.modeCount; ++i) {
        const PhxDisplayMode &old = out.modes[i];
        if (old.width == mode.width && old.height == mode.height && old.totalWidth == mode.totalWidth &&
            old.totalHeight == mode.totalHeight && old.pixelClockKHz == mode.pixelClockKHz)
            return PhxEdidError::None;
    }
    if (out.modeCount >= PhxEdidInfo::MaxModes) return PhxEdidError::TooManyModes;
    out.modes[out.modeCount++] = mode;
    return PhxEdidError::None;
}

inline PhxEdidError phxParseEdid(const uint8_t *bytes, size_t length, PhxEdidInfo &out) {
    out = PhxEdidInfo{};
    if (!bytes) return PhxEdidError::InvalidArgument;
    if (length < 128) return PhxEdidError::Truncated;
    static constexpr uint8_t header[8] = {0x00,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x00};
    for (unsigned i = 0; i < sizeof(header); ++i)
        if (bytes[i] != header[i]) return PhxEdidError::BadHeader;

    const size_t blockCount = (size_t)bytes[126] + 1;
    if (blockCount > length / 128) return PhxEdidError::Truncated;
    for (size_t i = 0; i < blockCount; ++i)
        if (!phxEdidBlockChecksumValid(bytes + i * 128)) return PhxEdidError::BadChecksum;
    if (bytes[18] != 1 || bytes[19] > 4) return PhxEdidError::UnsupportedVersion;

    PhxEdidInfo parsed{};
    parsed.version = bytes[18];
    parsed.revision = bytes[19];
    parsed.extensionCount = bytes[126];
    parsed.physicalWidthMm = (uint16_t)bytes[21] * 10u;
    parsed.physicalHeightMm = (uint16_t)bytes[22] * 10u;

    for (size_t offset = 54; offset + 18 <= 126; offset += 18) {
        const PhxEdidError error = phxEdidAddDetailedTiming(bytes + offset, parsed);
        if (error != PhxEdidError::None) return error;
    }

    for (size_t block = 1; block < blockCount; ++block) {
        const uint8_t *ext = bytes + block * 128;
        if (ext[0] != 0x02) continue; // unknown extension blocks are checksum-validated, then ignored
        if (!ext[1] || ext[1] > 4) return PhxEdidError::InvalidExtension;
        const uint8_t dtdOffset = ext[2];
        if (!dtdOffset) continue;
        if (dtdOffset < 4 || dtdOffset > 127) return PhxEdidError::InvalidExtension;
        for (size_t offset = dtdOffset; offset + 18 <= 127; offset += 18) {
            const PhxEdidError error = phxEdidAddDetailedTiming(ext + offset, parsed);
            if (error != PhxEdidError::None) return error;
        }
    }
    out = parsed;
    return out.modeCount ? PhxEdidError::None : PhxEdidError::NoUsableMode;
}

inline bool phxEdidApplyDisplayCaps(const PhxEdidInfo &edid, PhxDisplayCaps &caps) {
    if (!edid.modeCount || edid.modeCount > PhxEdidInfo::MaxModes) return false;
    for (uint8_t i = 0; i < edid.modeCount; ++i)
        if (!phxDisplayModeValid(edid.modes[i])) return false;
    for (uint8_t i = 0; i < edid.modeCount; ++i) caps.modes[i] = edid.modes[i];
    caps.modeCount = edid.modeCount;
    caps.physicalWidthMm = edid.physicalWidthMm;
    caps.physicalHeightMm = edid.physicalHeightMm;
    return true;
}

#endif
