//
//  phx_bitstream.h — the bit reader of the video parsers: Exp-Golomb codes, RBSP unescaping and
//  Annex-B / length-prefixed NAL splitting (ISO/IEC 14496-10 section 9.1 and annex B).
//
//  The reader never reads past its buffer and never wraps: a read that would cross the end sets
//  the overflow flag and returns 0, and every caller checks overflowed() before using a value.
//
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <vector>

namespace phx_vcn {

struct NalUnit {
    const uint8_t *data = nullptr;
    size_t size = 0;
};

class BitReader {
public:
    BitReader(const uint8_t *data, size_t size) : data_(data), size_(size) {}

    bool overflowed() const { return overflow_; }
    // Bits consumed so far, including any that overflowed.
    size_t bitOffset() const { return bitPos_; }
    size_t bitsRemaining() const { return overflow_ ? 0 : (size_ * 8 > bitPos_ ? size_ * 8 - bitPos_ : 0); }

    uint32_t bit() {
        if (bitPos_ >= size_ * 8) {
            overflow_ = true;
            return 0;
        }
        const uint32_t v = (data_[bitPos_ >> 3] >> (7 - (bitPos_ & 7))) & 1u;
        bitPos_++;
        return v;
    }

    // Up to 32 bits, most significant first.
    uint32_t bits(uint32_t count) {
        if (count > 32 || bitPos_ + count > size_ * 8) {
            overflow_ = true;
            bitPos_ = size_ * 8;
            return 0;
        }
        uint32_t v = 0;
        for (uint32_t i = 0; i < count; i++)
            v = (v << 1) | bit();
        return v;
    }

    void skip(size_t count) {
        if (bitPos_ + count > size_ * 8) {
            overflow_ = true;
            bitPos_ = size_ * 8;
            return;
        }
        bitPos_ += count;
    }

    // ue(v). The terminating 1 bit is read with bit(), so an empty buffer, a buffer of zero bits
    // or a truncated suffix all set the overflow flag; leading zeroes beyond 31 mean the code
    // does not fit in 32 bits and overflow as well.
    uint32_t ue() {
        uint32_t zeros = 0;
        uint32_t one = 0;
        while ((one = bit()) == 0 && !overflow_) {
            if (++zeros > 31) {
                overflow_ = true;
                return 0;
            }
        }
        if (overflow_)
            return 0;
        return zeros == 0 ? 0 : ((1u << zeros) - 1u) + bits(zeros);
    }

    // se(v)
    int32_t se() {
        const uint32_t k = ue();
        if (overflowed())
            return 0;
        const int64_t mag = (static_cast<int64_t>(k) + 1) / 2;
        return (k & 1u) ? static_cast<int32_t>(mag) : -static_cast<int32_t>(mag);
    }

    // True when more RBSP data strings follow the current position (7-4.1.2.1 rbsp_trailing_bits).
    bool moreRbspData() const {
        if (bitPos_ >= size_ * 8)
            return false;
        size_t last = size_;   // index of the last byte that is not 0x00
        while (last > 0 && data_[last - 1] == 0)
            last--;
        if (last == 0)
            return false;
        // the stop bit is the last 1 of the last non-zero byte
        uint32_t stop = last * 8 - 1;
        while (stop > 0 && ((data_[stop >> 3] >> (7 - (stop & 7))) & 1u) == 0)
            stop--;
        return bitPos_ < stop;
    }

    // rbsp_trailing_bits() (7.3.2.11) at the current position: a 1 bit, then only zeroes to the
    // end of the last byte. False when there is no room for the stop bit or any later bit is set.
    bool trailingBitsHere() {
        if (bit() != 1)
            return false;
        while (bitPos_ < size_ * 8) {
            if (bit() != 0)
                return false;
        }
        return true;
    }

private:
    const uint8_t *data_;
    size_t size_;
    size_t bitPos_ = 0;
    bool overflow_ = false;
};

// EBSP to RBSP (7.4.1.1): removes the 0x03 of every emulation-prevention sequence. The rule is
// stated over the INPUT, as FFmpeg's ff_h2645_extract_rbsp does it, and keeps no state between
// positions: at every position the three bytes (b0, b1, b2) decide.
//   b2 > 3                          -> b0 b1 are data
//   b0 b1 == 00 00 and b2 == 3      -> output 00 00, b2 is dropped, continue after it
//   b0 b1 == 00 00 and b2 in {1, 2} -> a start code: the NAL ends here
//   otherwise                       -> b0 is data
// A run-of-zeros counter gets 00 00 03 03 wrong (it would drop the second 0x03 too, where the
// second one is data because it does not follow two zero bytes in the input), and resetting the
// counter after a removal gets 00 00 03 00 00 03 wrong.
inline std::vector<uint8_t> ebspToRbsp(const uint8_t *data, size_t size) {
    std::vector<uint8_t> out;
    out.reserve(size);
    size_t i = 0;
    while (i < size) {
        if (i + 2 < size && data[i + 2] > 3) {
            out.push_back(data[i]);
            out.push_back(data[i + 1]);
            i += 2;
        } else if (i + 2 < size && data[i] == 0 && data[i + 1] == 0 && data[i + 2] != 0) {
            if (data[i + 2] == 3) {
                out.push_back(0);
                out.push_back(0);
                i += 3;
            } else {
                break;   // start code: not part of this NAL
            }
        } else {
            out.push_back(data[i]);
            i++;
        }
    }
    return out;
}

// Splits an Annex-B byte sequence into NAL units (annex B). A NAL unit is what follows a start
// code (00 00 01, optionally preceded by more zero bytes) up to the next one. Zero bytes before a
// start code and after a NAL belong to the byte stream, not to the NAL. Input is not copied.
inline std::vector<NalUnit> splitAnnexB(const uint8_t *data, size_t size) {
    std::vector<NalUnit> units;
    if (!data)
        return units;
    // Pass 1: the position right after every start code.
    std::vector<size_t> starts;
    for (size_t i = 0; i + 3 <= size; i++) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            starts.push_back(i + 3);
            i += 2;
        }
    }
    // Pass 2: each NAL runs to the next start code (zero bytes before it are not part of the NAL)
    // or to the end of the buffer.
    for (size_t k = 0; k < starts.size(); k++) {
        const size_t start = starts[k];
        size_t end = k + 1 < starts.size() ? starts[k + 1] - 3 : size;
        while (end > start && data[end - 1] == 0)
            end--;
        if (end > start)
            units.push_back(NalUnit{data + start, end - start});
    }
    return units;
}

// Splits a length-prefixed (MP4 sample) byte sequence.
inline std::vector<NalUnit> splitLengthPrefixed(const uint8_t *data, size_t size, uint32_t lengthSize) {
    std::vector<NalUnit> units;
    if (!data || lengthSize < 1 || lengthSize > 4)
        return units;
    size_t pos = 0;
    while (pos + lengthSize <= size) {
        uint64_t len = 0;
        for (uint32_t i = 0; i < lengthSize; i++)
            len = (len << 8) | data[pos + i];
        pos += lengthSize;
        if (len == 0 || len > size - pos)
            break;   // a length that does not fit ends the sequence; nothing is read past `size`
        units.push_back(NalUnit{data + pos, static_cast<size_t>(len)});
        pos += static_cast<size_t>(len);
    }
    return units;
}

} // namespace phx_vcn
