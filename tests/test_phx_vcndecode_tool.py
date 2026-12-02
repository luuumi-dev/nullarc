#!/usr/bin/env python3
"""Offline tests for tools/phxctl/vcndecode.cpp.

Builds vcndecode with ASan/UBSan + -Wall -Wextra -Werror, checks source selector discipline
(only HELLO/READREGS/DBG_VRAM_READ/DBG_WRITE_REG/DBG_VRAM_WRITE; no queue adoption, doorbell,
SMU, PSP, or process spawning), and exercises --dry-run H.264 NV12, HEVC Main10 P010,
HEVC Main10 -> NV12, --no-signature, --low-latency, --max-frames, --out-yuv byte sizes,
and invalid CLI argument refusals.

Touches no IOKit service, needs no root, and performs no live register or VRAM access.
"""

import os
import re
import subprocess
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOL = os.path.join(ROOT, "tools", "phxctl", "vcndecode.cpp")
VCN_SRCS = [
    "src/vcn/phx_vcn_vram_device.cpp",
    "src/vcn/phx_video_decoder.cpp",
    "src/vcn/phx_h264_decoder.cpp",
    "src/vcn/phx_h264_vcn.cpp",
    "src/vcn/phx_h264_parser.cpp",
    "src/vcn/phx_hevc_decoder.cpp",
    "src/vcn/phx_hevc_vcn.cpp",
    "src/vcn/phx_hevc_parser.cpp",
    "src/vcn/phx_vcn_session.cpp",
    "src/vcn/phx_vcn_ring_transport.cpp",
]
ALLOWED_SELECTORS = {
    "kSelHello": 0,
    "kSelReadRegs": 2,
    "kSelDbgVramRead": 102,
    "kSelDbgWriteReg": 108,
    "kSelDbgVramWrite": 109,
}


class VcndecodeToolTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="nullarc-vcndecode-")
        cls.bin = os.path.join(cls.tmp.name, "vcndecode")
        cmd = [
            "clang++",
            "-std=c++17",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-O2",
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
            "-I" + os.path.join(ROOT, "src"),
            "-I" + os.path.join(ROOT, "src", "amd"),
            TOOL,
            *[os.path.join(ROOT, p) for p in VCN_SRCS],
            "-framework",
            "IOKit",
            "-framework",
            "CoreFoundation",
            "-o",
            cls.bin,
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise AssertionError(f"compile failed:\n{res.stderr}\n{res.stdout}")

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_selector_and_safety_discipline(self):
        with open(TOOL, "r", encoding="utf-8") as fh:
            src = fh.read()
        found = {m.group(1): int(m.group(2)) for m in re.finditer(r"constexpr\s+uint32_t\s+(kSel\w+)\s*=\s*(\d+)u;", src)}
        self.assertEqual(found, ALLOWED_SELECTORS)
        for forbidden in ("SEL_DBG_ADOPTQ", "SEL_DBG_DOORBELL", "SEL_DBG_SMU", "SEL_DBG_PSP", "posix_spawn", "system("):
            self.assertNotIn(forbidden, src)

    def test_dry_run_h264_selftest_and_yuv(self):
        yuv_path = os.path.join(self.tmp.name, "out_h264.nv12")
        res = subprocess.run(
            [self.bin, "--dry-run", "--codec", "h264", "--selftest", "--out-yuv", yuv_path],
            check=True,
            capture_output=True,
            text=True,
        )
        # 4 frames (IDR poc=0, P poc=4, B poc=2, P poc=6) reordered to display POC 0, 2, 4, 6.
        pocs = [int(m.group(1)) for m in re.finditer(r"frame\[\d+\]: poc=(-?\d+)", res.stdout)]
        self.assertEqual(pocs, [0, 2, 4, 6])
        self.assertIn("summary: codec=h264 nals=6 pictures=4 frames=4 retired_seq=5", res.stdout)
        self.assertIn("dry_run: ibs=5 create=1 decode=4 signatures_verified=5 hdp_flushes=5", res.stdout)
        # NV12 320x240 = 320*240*3/2 = 115200 bytes/frame * 4 frames.
        self.assertEqual(os.path.getsize(yuv_path), 4 * 320 * 240 * 3 // 2)

    def test_dry_run_hevc_main10_p010_and_nv12(self):
        p010_path = os.path.join(self.tmp.name, "out_hevc.p010")
        res = subprocess.run(
            [self.bin, "--dry-run", "--codec", "hevc", "--selftest", "--out-yuv", p010_path],
            check=True,
            capture_output=True,
            text=True,
        )
        pocs = [int(m.group(1)) for m in re.finditer(r"frame\[\d+\]: poc=(-?\d+)", res.stdout)]
        self.assertEqual(pocs, [0, 1, 2, 4])
        self.assertIn("fmt=p010", res.stdout)
        self.assertIn("summary: codec=hevc nals=7 pictures=4 frames=4 retired_seq=5", res.stdout)
        self.assertIn("dry_run: ibs=5 create=1 decode=4 signatures_verified=5 hdp_flushes=5", res.stdout)
        # P010 cropped to 320x240 = 320*240*2 (Y) + 320*120*2 (UV) = 230400 bytes/frame * 4 frames.
        self.assertEqual(os.path.getsize(p010_path), 4 * 320 * 240 * 3)

        nv12_path = os.path.join(self.tmp.name, "out_hevc.nv12")
        res2 = subprocess.run(
            [self.bin, "--dry-run", "--codec", "hevc", "--selftest", "--nv12", "--no-signature", "--max-frames", "2", "--out-yuv", nv12_path],
            check=True,
            capture_output=True,
            text=True,
        )
        self.assertIn("fmt=nv12", res2.stdout)
        self.assertIn("summary: codec=hevc nals=7 pictures=4 frames=2 retired_seq=5", res2.stdout)
        self.assertIn("dry_run: ibs=5 create=1 decode=4 signatures_verified=0 hdp_flushes=5", res2.stdout)
        self.assertEqual(os.path.getsize(nv12_path), 2 * 320 * 240 * 3 // 2)

    def test_dry_run_low_latency_and_bad_args(self):
        res = subprocess.run(
            [self.bin, "--dry-run", "--codec", "h264", "--selftest", "--low-latency"],
            check=True,
            capture_output=True,
            text=True,
        )
        pocs = [int(m.group(1)) for m in re.finditer(r"frame\[\d+\]: poc=(-?\d+)", res.stdout)]
        self.assertEqual(pocs, [0, 4, 2, 6])

        bad_codec = subprocess.run([self.bin, "--codec", "vp9"], capture_output=True, text=True)
        self.assertEqual(bad_codec.returncode, 2)

        bad_arena = subprocess.run([self.bin, "--arena-off", "0x0F000000", "--arena-mb", "32"], capture_output=True, text=True)
        self.assertEqual(bad_arena.returncode, 2)

        missing_in = subprocess.run([self.bin, "--dry-run", "--input", "/nonexistent/stream.h264"], capture_output=True, text=True)
        self.assertEqual(missing_in.returncode, 2)


if __name__ == "__main__":
    unittest.main()
