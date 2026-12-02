#!/usr/bin/env python3
"""tests/test_phx_vcn40_tool.py — the vcnboot bring-up tool, offline.

Compiles tools/phxctl/vcnboot.cpp on this Mac, runs its only hardware-free command (`plan`) and checks that it
prints exactly the start plan src/amd/phx_vcn40.h builds, with absolute register addresses. It also reads the
tool's source: the only PhxBringup selectors it may use are the read/staging ones and the SMU mailbox, and through
the mailbox only the two VCN power messages (Linux smu_set_default_dpm_table's PowerUpVcn / PowerDownVcn). It must
not adopt a queue, submit an indirect buffer, ring a doorbell, or spawn a process.

Nothing here opens PhxBringup, needs root, or touches a register.
"""

import os
import re
import subprocess
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOL = os.path.join(ROOT, "tools", "phxctl", "vcnboot.cpp")
FW_PARSER = os.path.join(ROOT, "src", "amd", "rdna3_vcn_firmware.cpp")

# Linux vcn_4_0_3_start() without DPG, as (op, register offset in segment 1, a, b[, timeout]).
START_PLAN = [
    ("rmw", 0x00C2, 0x00000001, 0x00000104),
    ("rmw", 0x00C1, 0x00160E7D, 0x00000000),
    ("stall", 0x00C1, 0x00000000, 0x00000000, 100000),
    ("rmw", 0x00C2, 0xBE7D0000, 0x00000000),
    ("rmw", 0x00C4, 0x00000000, 0x01FA9FFF),
    ("rmw", 0x00C6, 0x0000039F, 0x00000000),
    ("rmw", 0x0196, 0x00000000, 0x00000200),
    ("rmw", 0x00E1, 0x00000002, 0x00000000),
    ("rmw", 0x02AE, 0x00000100, 0x00000000),
    ("rmw", 0x0147, 0x00002004, 0x00000000),
    ("rmw", 0x02B0, 0x00000000, 0x00203100),
    ("rmw", 0x01D4, 0x00000038, 0x00000010),
    ("write", 0x01D6, 0x040C2040),
    ("write", 0x01D8, 0x040C2040),
    ("write", 0x01DA, 0x00000088),
    ("write", 0x0244, 0x08000000),
    ("write", 0x0245, 0x00000080),
    ("write", 0x0180, 0x00000000),
    ("write", 0x0181, 0x00063000),
    ("write", 0x0270, 0x0C400000),
    ("write", 0x0271, 0x00000080),
    ("write", 0x0182, 0x00000000),
    ("write", 0x0183, 0x00020000),
    ("write", 0x0274, 0x0C420000),
    ("write", 0x0275, 0x00000080),
    ("write", 0x0184, 0x00000000),
    ("write", 0x0185, 0x00080000),
    ("write", 0x0240, 0x0C4A0000),
    ("write", 0x0241, 0x00000080),
    ("write", 0x0192, 0x00000000),
    ("write", 0x0193, 0x00001000),
    ("write", 0x0041, 0x00000242),
    ("write", 0x0042, 0x00000242),
    ("rmw", 0x0106, 0x00000008, 0x00000000),
    ("rmw", 0x0196, 0x10000000, 0x00000000),
    ("poll", 0x0143, 0x00000002, 0x00000002, 1000000),
    ("rmw", 0x00E1, 0x00000000, 0x00000002),
    ("rmw", 0x0143, 0x00000004, 0x00000000),
    ("write", 0x00EA, 0x0C4A1000),
    ("write", 0x00EB, 0x00000080),
    ("write", 0x00EC, 0x00000400),
    ("rmw", 0x0085, 0x00000001, 0x00000000),
    ("write", 0x00AC, 0x00000000),
    ("write", 0x00AD, 0x00000000),
    ("rmw", 0x0085, 0x00000000, 0x00000001),
]
SEG1 = 0x7E00
ALLOWED_SELECTORS = {"SEL_HELLO": 0, "SEL_READREGS": 2, "SEL_DBG_VRAM_READ": 102, "SEL_DBG_FW_STAGE": 104,
                      "SEL_DBG_PSP_LOADIPFW": 105, "SEL_DBG_WRITE_REG": 108, "SEL_DBG_VRAM_WRITE": 109,
                      "SEL_DBG_SMU": 100}
VCN_POWER_MESSAGES = {"kSmuPowerUpVcn": 0x07, "kSmuPowerDownVcn": 0x06}   # smu_v13_0_4_ppsmc.h
KEXT_ABI = os.path.join(ROOT, "src", "phxbringup", "PhxNativeABI.h")
KEXT = os.path.join(ROOT, "src", "phxbringup", "PhxBringup.cpp")


class VcnbootTool(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="nullarc-vcnboot-")
        cls.bin = os.path.join(cls.tmp.name, "vcnboot")
        subprocess.run(
            ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2", "-I" + ROOT, "-I" + os.path.join(ROOT, "src"),
             "-I" + os.path.join(ROOT, "src", "amd"), TOOL, FW_PARSER, "-framework", "IOKit",
             "-framework", "CoreFoundation", "-o", cls.bin],
            check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_plan_prints_the_linux_start_sequence(self):
        out = subprocess.run([self.bin, "plan"], check=True, capture_output=True, text=True).stdout
        lines = out.strip().split("\n")
        self.assertEqual(lines[0], "fw_cache_bytes 0x63000")
        rows = [line.split() for line in lines[1:]]
        self.assertEqual(len(rows), len(START_PLAN))
        for index, (row, expected) in enumerate(zip(rows, START_PLAN)):
            self.assertEqual(int(row[0]), index, f"step {index} is numbered")
            self.assertEqual(row[1], expected[0], f"step {index}")
            # "0x7ec2 a=0x.. b=0x.. t=..": the absolute register, then the step's named fields
            fields = [int(row[2], 16)] + [int(field.split("=")[1], 0) for field in row[3:]]
            # a wait step carries its timeout; every other step prints t=0
            wanted = [SEG1 + expected[1]] + list(expected[2:])
            wanted += [0] * (4 - len(wanted))
            self.assertEqual(fields, wanted, f"step {index}")

    def test_usage_without_a_command(self):
        result = subprocess.run([self.bin], capture_output=True, text=True)
        self.assertEqual(result.returncode, 2)
        self.assertIn("plan | status", result.stderr)
        self.assertIn("powerup | powerdown", result.stderr)
        for bad in (["status", "extra"], ["load"], ["load", "a", "b"], ["boot", "0x8008000000"], ["boot", "0x1", "1"],
                    ["boot", "0x8008000000", "0"], ["boot", "zz", "1"], ["boot", "0x8008000000", "1", "x"],
                    ["boot", "0x8008000000", "99999999"], ["ringtest", "x"], ["stop", "y"], ["powerup", "x"],
                    ["powerdown", "1"], [""]):
            self.assertEqual(subprocess.run([self.bin] + bad, capture_output=True).returncode, 2, bad)

    def test_source_stays_within_the_debug_selectors(self):
        with open(TOOL) as handle:
            source = handle.read()
        selectors = dict(re.findall(r"^#define\s+(SEL_[A-Z0-9_]+)\s+(\d+)\s*$", source, re.M))
        self.assertEqual({k: int(v) for k, v in selectors.items()}, ALLOWED_SELECTORS)
        # no queue adoption, indirect-buffer submission, doorbell or PSP ring control
        for forbidden in ("SEL_SUBMIT", "SEL_CTX", "SEL_GEMVA", "SEL_DBG_ADOPTQ", "SEL_DBG_DOORBELL",
                          "SEL_DBG_PSP_RING", "SEL_DBG_PSP_CTL", "SEL_DBG_PSP_RAW", "SEL_DBG_CLAIM", "SEL_DBG_SYSMEM"):
            self.assertNotIn(forbidden, source)
        for forbidden in ("system(", "popen(", "execv", "fork(", "shutdown", "reboot"):
            self.assertNotIn(forbidden, source)

    def test_the_smu_mailbox_carries_only_the_two_vcn_power_messages(self):
        with open(TOOL) as handle:
            source = handle.read()
        # The message ids are named constants with the values Linux smu_v13_0_4_ppsmc.h gives them.
        ids = dict(re.findall(r"^static const uint32_t (kSmu\w+) = (0x[0-9A-Fa-f]+)u;", source, re.M))
        self.assertEqual({k: int(v, 16) for k, v in ids.items() if k.startswith("kSmuPower")},
                         VCN_POWER_MESSAGES)
        # Exactly one call site of the mailbox, and it sends one of the two ids with argument 0 (VCN instance 0).
        calls = re.findall(r"IOConnectCallScalarMethod\(conn, SEL_DBG_SMU, in, 2, out, &n\)", source)
        self.assertEqual(len(calls), 1)
        body = source[source.index("static uint32_t vcn_smu(bool up) {"):source.index("static bool vcn_domain_answers(")]
        self.assertIn("in[2] = {up ? kSmuPowerUpVcn : kSmuPowerDownVcn, 0}", body)
        # The command rejects anything but the SMU's OK reply instead of continuing.
        cmd = source[source.index("static int cmd_power(bool up) {"):source.index("// ---- commands ---")
                      if "// ---- commands ---" in source[source.index("static int cmd_power(bool up) {"):] else len(source)]
        self.assertIn("if (resp != kSmuOk) {", cmd)
        self.assertLess(source.index("vcn_smu(up)"), source.index("print_vcn_power_registers();\n    if (up && !answered)"))

    def test_boot_refuses_a_gated_block(self):
        # 'boot' checks the VCN answers before it writes a single step: every step is verified by read-back, and a
        # power-gated VCN reads all ones, so the plan could neither be verified nor trusted to have taken effect.
        with open(TOOL) as handle:
            source = handle.read()
        boot = source[source.index("static int cmd_boot("):source.index("static int cmd_ringtest(")]
        gate = boot.index("if (!vcn_domain_answers(NULL))")
        self.assertLess(gate, boot.index("run_plan(plan"), "the gate precedes the start plan")
        self.assertLess(gate, boot.index("vram_write32(kFwSharedOff, sharedFlags)"), "the gate precedes the shared page")

    def test_the_kext_allows_the_vcn_power_messages(self):
        # 'powerup' / 'powerdown' go through PhxBringup's debug SMU selector, which is an allow-list. The rows and the
        # ids they name have to be in the kext this repository builds, or the tool's only power path is closed.
        # tests/test_phx_vcn_smu_power.py runs the real selector function.
        with open(KEXT_ABI) as handle:
            abi = handle.read()
        with open(KEXT) as handle:
            kext = handle.read()
        for name, value in (("PHX_PPSMC_PowerUpVcn", 0x07), ("PHX_PPSMC_PowerDownVcn", 0x06)):
            m = re.search(r"^#define %s\s+(0x[0-9A-Fa-f]+)u" % name, abi, re.M)
            self.assertIsNotNone(m, name)
            self.assertEqual(int(m.group(1), 16), value, name)
        listing = kext[kext.index("IOReturn IOAccelPhxNativeClient::doDbgSmu("):kext.index("IOReturn IOAccelPhxNativeClient::doDbgPspRing(")]
        for name in ("PHX_PPSMC_PowerUpVcn", "PHX_PPSMC_PowerDownVcn"):
            self.assertRegex(listing, r"case %s:\s*\n\s*case |case %s:\s*\n\s*break;" % (name, name), name)

    def test_plan_does_not_open_the_kext(self):
        with open(TOOL) as handle:
            source = handle.read()
        body = source[source.index("static int cmd_plan(void) {"):source.index("static int cmd_status(void) {")]
        self.assertNotIn("open_kext", body)
        self.assertNotIn("IOConnectCall", body)
        self.assertNotIn("write_reg", body)

    def test_window_layout(self):
        # The BAR low words the plan prints are the VRAM offsets the tool lays out, each a multiple of 4 KiB.
        windows = [0x08000000, 0x0C400000, 0x0C420000, 0x0C4A0000, 0x0C4A1000]
        for offset in windows[1:]:
            self.assertEqual(offset % 4096, 0)
        self.assertEqual(windows[2] - windows[1], 128 * 1024)    # stack
        self.assertEqual(windows[3] - windows[2], 512 * 1024)    # context
        self.assertEqual(windows[4] - windows[3], 4096)          # shared page
        self.assertLess(windows[4] + 4096, 0x10000000)           # inside the 256 MiB BAR0 aperture
        self.assertGreater(windows[1], 0x0C000000)               # above the PSP's TMR


if __name__ == "__main__":
    unittest.main()
