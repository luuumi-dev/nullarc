//
//  test_phx_bitstream.cpp — the bit reader of the video parsers: Exp-Golomb codes, overflow,
//  emulation-prevention removal and NAL splitting (ISO/IEC 14496-10 section 9.1 and annex B).
//
//  CPU only. The code tables are checked against tables 9-1 and 9-2; the unescaping against the
//  cases that distinguish FFmpeg's stateless input rule from a run-of-zeros counter.
//

#include <assert.h>
#include <stdio.h>
#include <vector>
#include "vcn/phx_bitstream.h"
using namespace phx_vcn;
static std::vector<uint8_t> bits(const char *s) {   // "1010 1100" -> bytes, padded with rbsp stop bit
    std::vector<uint8_t> out; uint8_t cur = 0; uint32_t n = 0;
    for (const char *p = s; *p; p++) { if (*p == ' ') continue; cur = (cur << 1) | (*p - '0'); if (++n == 8) { out.push_back(cur); n = 0; cur = 0; } }
    if (n) { cur <<= (8 - n); out.push_back(cur); }
    return out;
}
int main() {
    // ue(v): table 9-1 of the spec
    { const char *codes[] = {"1","010","011","00100","00101","00110","00111","0001000","0001001","0001010"};
      uint32_t vals[] = {0,1,2,3,4,5,6,7,8,9};
      for (int i = 0; i < 10; i++) { auto b = bits(codes[i]); BitReader r(b.data(), b.size()); uint32_t v = r.ue(); assert(!r.overflowed()); if (v != vals[i]) { printf("ue(%s) = %u want %u\n", codes[i], v, vals[i]); return 1; } } }
    // se(v): table 9-2
    { const char *codes[] = {"1","010","011","00100","00101","00110","00111","0001000","0001001"};
      int32_t vals[] = {0,1,-1,2,-2,3,-3,4,-4};
      for (int i = 0; i < 9; i++) { auto b = bits(codes[i]); BitReader r(b.data(), b.size()); int32_t v = r.se(); assert(!r.overflowed()); if (v != vals[i]) { printf("se(%s) = %d want %d\n", codes[i], v, vals[i]); return 1; } } }
    // se() must not overflow on the most negative code (k = 2^32-1 would be -2^31: refused, not wrapped)
    { const uint8_t b[] = {0,0,0,0,0}; BitReader r(b, 5); r.se(); assert(r.overflowed()); }
    // overflow: reading past the end sets the flag and returns 0, never reads out of bounds
    { const uint8_t b[] = {0xff}; BitReader r(b, 1); assert(r.bits(8) == 0xff && !r.overflowed()); assert(r.bits(1) == 0 && r.overflowed()); }
    // 0x80 is 1 0 0 0 0 0 0 0: eight readable bits, the ninth overflows
    { const uint8_t b[] = {0x80}; BitReader r(b, 1); assert(r.bit() == 1 && !r.overflowed());
      for (int i = 0; i < 7; i++) assert(r.bit() == 0 && !r.overflowed());
      assert(r.bit() == 0 && r.overflowed() && r.bitOffset() == 8); }
    // once overflowed, the reader stays overflowed and keeps returning 0
    { const uint8_t b[] = {0xff, 0xff}; BitReader r(b, 2); assert(r.bits(33) == 0 && r.overflowed()); assert(r.bit() == 0 && r.ue() == 0 && r.overflowed()); }
    { BitReader r(nullptr, 0); assert(r.ue() == 0 && r.overflowed()); }
    // skip() past the end overflows; a skip that fits does not
    { const uint8_t b[] = {0xff,0xff,0xff,0xff,0xff}; BitReader r(b, 5); r.skip(40); assert(!r.overflowed()); r.skip(1); assert(r.overflowed()); }
    // Unescaping follows FFmpeg ff_h2645_extract_rbsp: stateless, decided by the input triple.
    { const uint8_t in[] = {0,0,3,0, 0,0,3,1, 0,0,3,3, 5}; auto o = ebspToRbsp(in, sizeof in);
      const uint8_t want[] = {0,0,0, 0,0,1, 0,0,3, 5}; assert(o.size() == sizeof want && !memcmp(o.data(), want, o.size())); }
    // the second 0x03 of 00 00 03 03 is data: after the removal the next triple starts at it
    { const uint8_t in[] = {0,0,3,3}; auto o = ebspToRbsp(in, 4); const uint8_t want[] = {0,0,3};
      assert(o.size() == 3 && !memcmp(o.data(), want, 3)); }
    // any 00 00 03 in the input is removed, also after a longer run of zeros
    { const uint8_t in[] = {0,0,0,3,0}; auto o = ebspToRbsp(in, sizeof in); const uint8_t want[] = {0,0,0,0};
      assert(o.size() == 4 && !memcmp(o.data(), want, 4)); }
    // two removals in a row
    { const uint8_t in[] = {0,0,3,0, 0,0,3,0}; auto o = ebspToRbsp(in, sizeof in); const uint8_t want[] = {0,0,0,0,0,0};
      assert(o.size() == 6 && !memcmp(o.data(), want, 6)); }
    // a RBSP 00 00 01 comes back after removal
    { const uint8_t in[] = {0x67,0,0,3,1,2}; auto o = ebspToRbsp(in, sizeof in); const uint8_t want[] = {0x67,0,0,1,2};
      assert(o.size() == 5 && !memcmp(o.data(), want, 5)); }
    // a real start code inside the input ends the NAL
    { const uint8_t in[] = {0x67,0,0,1,0x68}; auto o = ebspToRbsp(in, sizeof in); assert(o.size() == 1 && o[0] == 0x67); }
    { const uint8_t in[] = {0x67,0,0,2}; auto o = ebspToRbsp(in, sizeof in); assert(o.size() == 1); }
    // short inputs and tails: nothing is read past `size`
    { const uint8_t in[] = {0x67}; assert(ebspToRbsp(in, 1).size() == 1); }
    { const uint8_t in[] = {0x67,0,0}; auto o = ebspToRbsp(in, 3); assert(o.size() == 3 && o[1] == 0 && o[2] == 0); }
    { const uint8_t in[] = {0x67,0,0,3}; auto o = ebspToRbsp(in, 4); assert(o.size() == 3 && o[1] == 0 && o[2] == 0); }
    { assert(ebspToRbsp(nullptr, 0).empty()); }
    // Annex-B: 3- and 4-byte start codes, leading/trailing zeros, no start code, empty NAL
    { const uint8_t s[] = {0,0,0,1, 0x67,0x11, 0,0,0,1, 0x68,0x22,0x33, 0,0,1, 0x65,0x44};
      auto u = splitAnnexB(s, sizeof s); assert(u.size() == 3);
      assert(u[0].size == 2 && u[0].data[0] == 0x67 && u[0].data[1] == 0x11);
      assert(u[1].size == 3 && u[1].data[2] == 0x33);
      assert(u[2].size == 2 && u[2].data[0] == 0x65); }
    { const uint8_t s[] = {0x67,0x11,0x22}; assert(splitAnnexB(s, sizeof s).empty()); }
    { const uint8_t s[] = {0,0,1,0x67}; auto u = splitAnnexB(s, sizeof s); assert(u.size() == 1 && u[0].size == 1); }
    // a NAL whose payload contains 00 00 00 (legal, with the 0x03 elsewhere) ends before trailing zeros
    { const uint8_t s[] = {0,0,1, 0x61,0x80,0,0,0, 0,0,1, 0x61}; auto u = splitAnnexB(s, sizeof s);
      assert(u.size() == 2 && u[0].size == 2 && u[1].size == 1); }
    { assert(splitAnnexB(nullptr, 4).empty()); }
    // length-prefixed
    { const uint8_t s[] = {0,0,0,3, 0x67,1,2, 0,0,0,1, 0x68}; auto u = splitLengthPrefixed(s, sizeof s, 4);
      assert(u.size() == 2 && u[0].size == 3 && u[1].size == 1 && u[1].data[0] == 0x68); }
    { const uint8_t s[] = {0,0,0,9, 0x67}; assert(splitLengthPrefixed(s, sizeof s, 4).empty()); }   // length past the end
    { const uint8_t s[] = {0,0,0,0, 0x67}; assert(splitLengthPrefixed(s, sizeof s, 4).empty()); }   // zero length
    // 1-byte lengths: one NAL of two bytes, then a length that does not fit stops the sequence
    { const uint8_t s[] = {2, 0x67,0x11, 5, 0x68}; auto u = splitLengthPrefixed(s, sizeof s, 1);
      assert(u.size() == 1 && u[0].size == 2 && u[0].data[0] == 0x67); }
    // the length field itself does not fit: nothing
    { const uint8_t s[] = {0,0,0}; assert(splitLengthPrefixed(s, sizeof s, 4).empty()); }
    // invalid length sizes
    { const uint8_t s[] = {0,0,0,1,0x67}; assert(splitLengthPrefixed(s, sizeof s, 0).empty()); assert(splitLengthPrefixed(s, sizeof s, 5).empty()); assert(splitLengthPrefixed(nullptr, 5, 4).empty()); }
    // a 64-bit length that does not fit in size_t on this target cannot occur, but one that is
    // larger than the buffer is refused rather than truncated
    { const uint8_t s[] = {0xff,0xff,0xff,0xff, 0x67}; assert(splitLengthPrefixed(s, sizeof s, 4).empty()); }
    // moreRbspData: "1" + stop bit is the end; a byte with data before the stop bit has more
    { const uint8_t b[] = {0x80}; BitReader r(b, 1); assert(r.bit() == 1 && !r.moreRbspData()); }
    { const uint8_t b[] = {0b1010'0000}; BitReader r(b, 1); r.bit(); assert(r.moreRbspData()); r.bit(); r.bit(); assert(!r.moreRbspData()); }
    { const uint8_t b[] = {0b1010'0000, 0}; BitReader r(b, 2); r.bits(3); assert(!r.moreRbspData()); }
    { const uint8_t b[] = {0,0}; BitReader r(b, 2); assert(!r.moreRbspData()); }
    // rbsp_trailing_bits at the current position: a 1, then zeroes to the end of the byte string.
    // 0x80 alone is just the stop bit; in 0xa0 = 1 0 1 00000 the stop bit is bit 2; in 0x28 =
    // 0010 1 000 the stop bit is bit 4. A 0 at the position, a 1 after it, and no room at all
    // are not trailing bits.
    { const uint8_t b[] = {0x80}; BitReader r(b, 1); assert(r.trailingBitsHere() && !r.overflowed()); }
    { const uint8_t b[] = {0xa0}; BitReader r(b, 1); assert(r.bits(2) == 2 && r.trailingBitsHere()); }
    { const uint8_t b[] = {0x28}; BitReader r(b, 1); assert(r.bits(4) == 2 && r.trailingBitsHere()); }
    { const uint8_t b[] = {0xa8}; BitReader r(b, 1); r.bits(2); assert(!r.trailingBitsHere()); }
    { const uint8_t b[] = {0x28}; BitReader r(b, 1); r.bits(3); assert(!r.trailingBitsHere()); }
    { const uint8_t b[] = {0x40}; BitReader r(b, 1); assert(!r.trailingBitsHere()); }
    { const uint8_t b[] = {0x00}; BitReader r(b, 1); assert(!r.trailingBitsHere()); }
    { const uint8_t b[] = {0x80}; BitReader r(b, 1); r.bits(8); assert(!r.trailingBitsHere() && r.overflowed()); }
    { const uint8_t b[] = {0x40, 0x00, 0x00}; BitReader r(b, 3); r.bit(); assert(r.trailingBitsHere()); }
    // once a trailing-bits check has failed by reading a 1 somewhere later, the position has moved:
    // callers treat a false as the end of that parameter set
    puts("bitstream reader: ok"); return 0; }
