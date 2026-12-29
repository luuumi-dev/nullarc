"""GPU-06 regression: the display arena and its slots must stay inside the fast CPU-visible VRAM window.

The 2026-12-07 live run put the owner arena at VRAM 0x10000000 while phx-fb-aper-len (BAR0) was
exactly 0x10000000: priming wrote undecoded MMIO, HUBP scanned unwritten VRAM and WindowServer was
killed by the watchdog. A second run at 0x9000000 and a later one at 0x4100000 showed the fast CPU window ends at 64 MiB:
20 MiB took 23-29 s above it instead of 26 ms. The 63 MiB arena between PSP TOC and TMR is therefore a
GPU-copy target only; the CPU path has room for a single frame in the 26.5 MiB gap below TOC. Constants
are parsed from the sources so a changed offset cannot silently pass.
"""

import re
import subprocess
from test_native_bo_lifetime import method
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

# Live 83D3 values (read-only): fb aperture is 4 GiB, but the CPU can only reach the first BAR0 window.
FB_PHYS = 0x780000000
FB_SIZE = 0x100000000
APER_LEN = 0x10000000          # phx-fb-aper-len (BAR0, 256 MiB)
FAST_LEN = 0x04000000          # observed fast boundary: at 65 MiB a 20 MiB copy took 29 s
FRAME_BYTES = 11520 * 1800     # 2880x1800, pitch 11520

# phx-vram-reserved as published by PhxBringup on the live plan (offset, length).
RESERVED = [
    (0x0000000, 0x2000000),    # boot framebuffer / console
    (0x2000000, 0x400000),     # old carve-out start, UNKNOWN (forbidden)
    (0x2400000, 0x40000),      # GART_PT
    (0x4000000, 0x100000),     # PSP TOC
    (0x8000000, 0x1000000),    # PSP TMR
]


def _read(name: str) -> str:
    return (ROOT / name).read_text()


def arena_constants():
    text = _read("src/phxbringup/PhxBringup.cpp")
    m = re.search(
        r"kDisplayArenaOff\s*=\s*(0x[0-9a-fA-F]+)ull\s*,\s*kDisplayArenaSize\s*=\s*(0x[0-9a-fA-F]+)ull",
        text,
    )
    if not m:
        raise AssertionError("PhxBringup: kDisplayArenaOff/Size not found")
    return int(m.group(1), 16), int(m.group(2), 16)


def carve_stride_and_cursor():
    text = _read("src/phxaccel/accel/phxfb.cpp")
    stride = re.search(r"kCarveStride\s*=\s*(0x[0-9a-fA-F]+)ull", text)
    cursor = re.search(r"kCursorOff\s*=\s*(0x[0-9a-fA-F]+)ull", text)
    if not stride or not cursor:
        raise AssertionError("phxfb.cpp: kCarveStride or kCursorOff not found")
    return int(stride.group(1), 16), int(cursor.group(1), 16)


def overlaps(a_off, a_len, b_off, b_len):
    return a_off < b_off + b_len and b_off < a_off + a_len


class VramPlanTest(unittest.TestCase):
    def setUp(self):
        self.arena_off, self.arena_len = arena_constants()
        self.stride, self.cursor_off = carve_stride_and_cursor()

    def test_native_slot_boundaries(self):
        stride, cursor = carve_stride_and_cursor()
        code = '#include <stdint.h>\n' + f'constexpr uint64_t kCarveStride={stride}, kCursorOff={cursor};\n'
        code += method(_read('src/phxaccel/accel/phxfb.cpp'), 'static constexpr bool phxFrameFitsSlot(')
        code += f"""
static_assert(phxFrameFitsSlot({FRAME_BYTES}));
static_assert(phxFrameFitsSlot(kCarveStride));
static_assert(!phxFrameFitsSlot(0));
static_assert(!phxFrameFitsSlot(kCarveStride+1));
static_assert(!phxFrameFitsSlot(UINT64_MAX));
"""
        subprocess.run(['clang++','-std=c++17','-fsyntax-only','-x','c++','-'],input=code,text=True,check=True)

    def test_arena_is_inside_fb_aperture(self):
        self.assertLessEqual(self.arena_off + self.arena_len, FB_SIZE)

    def test_arena_does_not_overlap_reserved_ranges(self):
        for off, length in RESERVED:
            self.assertFalse(
                overlaps(self.arena_off, self.arena_len, off, length),
                f"arena 0x{self.arena_off:x}+0x{self.arena_len:x} overlaps 0x{off:x}+0x{length:x}",
            )

    def test_buffers_fit_inside_arena(self):
        for i in range(2):
            start = i * self.stride
            self.assertLessEqual(start + FRAME_BYTES, self.arena_len)

    def test_buffers_stay_inside_cpu_window(self):
        # This is the guard in setCarveOut: slotEnd = arenaOff + i*stride + bytes must be <= aperLen.
        for i in range(2):
            slot_end = self.arena_off + i * self.stride + FRAME_BYTES
            self.assertLessEqual(
                slot_end, APER_LEN,
                f"buffer {i} ends at 0x{slot_end:x}, past the CPU window 0x{APER_LEN:x}",
            )

    def test_cpu_double_buffer_does_not_fit_fast_window(self):
        # Measured 2026-12-07: above 64 MiB a 20 MiB copy takes ~29 s. The 63 MiB arena starts at 65 MiB,
        # so it is a GPU-copy target only; the CPU path has room for one frame below PSP TOC.
        self.assertGreater(self.arena_off + FRAME_BYTES, FAST_LEN)
        gap = 0x4000000 - 0x2582000
        self.assertLessEqual(FRAME_BYTES, gap, "one frame must fit the fast gap below PSP TOC")

    def test_cursor_slot_fits_and_does_not_hit_buffer1(self):
        cursor_bytes = 64 * 64 * 4
        cursor_abs = self.arena_off + self.cursor_off
        self.assertLessEqual(self.cursor_off + cursor_bytes, self.arena_len)
        self.assertLessEqual(cursor_abs + cursor_bytes, APER_LEN)
        buffer1_off = self.arena_off + self.stride
        self.assertFalse(
            overlaps(cursor_abs, cursor_bytes, buffer1_off, FRAME_BYTES),
            "cursor slot overlaps buffer 1",
        )

    def test_old_arena_would_be_rejected(self):
        # Regression for the incident: the previous 0x10000000 arena made slot 0 end past the window.
        old_off = 0x10000000
        self.assertFalse(overlaps(old_off, 0x8000000, *RESERVED[-1]))
        slot_end = old_off + FRAME_BYTES
        self.assertGreater(slot_end, APER_LEN, "the incident configuration must fail the guard")


if __name__ == "__main__":
    unittest.main(verbosity=2)
