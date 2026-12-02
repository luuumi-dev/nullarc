#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""PhxBringup's debug SMU allow-list, on the CPU only: no kext is built, installed or loaded and no register is read.

vcnboot powers the VCN through selector 100 with two messages, PowerUpVcn (0x07) and PowerDownVcn (0x06); the VCN is
power gated by default, so without them every VCN register reads all ones. The selector is an allow-list, so both ids
have to be named in PhxNativeABI.h and in the switch in doDbgSmu, and nothing else may change.

The real `doDbgSmu` function is extracted from src/phxbringup/PhxBringup.cpp and compiled against a fake owner: the two
VCN power messages reach smuMessage() with the instance argument intact, and every other id is still refused before
the mailbox. The same fixture built from the same function without the two rows refuses them, so the rows are what
changes the behaviour.
"""

from pathlib import Path
import json
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / 'src/phxbringup/PhxBringup.cpp'
ABI = ROOT / 'src/phxbringup/PhxNativeABI.h'
SIGNATURE = 'IOReturn IOAccelPhxNativeClient::doDbgSmu('
VCN_POWER = {'PHX_PPSMC_PowerUpVcn': 0x07, 'PHX_PPSMC_PowerDownVcn': 0x06}   # smu_v13_0_4_ppsmc.h
VCN_ROWS = '    case PHX_PPSMC_PowerUpVcn:\n    case PHX_PPSMC_PowerDownVcn:\n'

FAKE = r"""
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "PhxNativeABI.h"
using IOReturn = int;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnUnsupported = 1, kIOReturnNotPrivileged = 2,
                  kIOReturnBadArgument = 3, kIOReturnNotPermitted = 4;
struct IOExternalMethodArguments {
    const uint64_t *scalarInput;
    uint64_t *scalarOutput;
    uint32_t scalarInputCount, scalarOutputCount;
};
// What the real function's owner provides. `sent` counts the messages that reached the mailbox.
static struct FakeOwner {
    bool debug = true;
    unsigned sent = 0;
    uint32_t lastMsg = 0, lastArg = 0;
    bool debugEnabled() const { return debug; }
    IOReturn smuMessage(uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *after) {
        sent++;
        lastMsg = msg;
        lastArg = arg;
        *resp = 1;
        *after = 0;
        return kIOReturnSuccess;
    }
} fakeOwner;
#define PhxBringup FakeOwner
// The real function is a member of IOAccelPhxNativeClient and reads `owner->` and `privileged`.
struct IOAccelPhxNativeClient {
    FakeOwner *owner{&fakeOwner};
    bool privileged = true;
    uint32_t reply = 0;
    bool shape(IOExternalMethodArguments *a, unsigned in, unsigned out, unsigned, unsigned) {
        return a->scalarInputCount == in && a->scalarOutputCount == out;
    }
    IOReturn doDbgSmu(IOExternalMethodArguments *a);
    IOReturn run(uint32_t msg, uint32_t arg) {
        uint64_t in[2] = {msg, arg}, out[2] = {7, 7};
        IOExternalMethodArguments a{in, out, 2, 2};
        const IOReturn r = doDbgSmu(&a);
        reply = (uint32_t)out[0];
        return r;
    }
};
// ALLOWED_MACRO
// FUNCTION
int main() {
    IOAccelPhxNativeClient c;
    unsigned refused = 0;
    // The two VCN power messages reach the owner's mailbox, with the reply intact.
    for (const uint32_t msg : {PHX_PPSMC_PowerUpVcn, PHX_PPSMC_PowerDownVcn}) {
        fakeOwner.sent = 0;
        fakeOwner.lastMsg = 99;
        if (c.run(msg, 0) != kIOReturnSuccess || fakeOwner.sent != 1 || fakeOwner.lastMsg != msg || c.reply != 1) {
            std::printf("FAIL 0x%x did not reach the mailbox\n", msg);
            return 1;
        }
    }
    // Linux passes the VCN instance in the argument's upper half; the selector must not narrow it.
    fakeOwner.sent = 0;
    if (c.run(PHX_PPSMC_PowerUpVcn, 1u << 16) != kIOReturnSuccess || fakeOwner.lastArg != 1u << 16) {
        std::printf("FAIL the instance argument was not passed through\n");
        return 1;
    }
    // Every id the allow-list does not name is refused before the mailbox.
    for (uint32_t msg = 0; msg < 0x100; msg++) {
        if (ALLOWED(msg))
            continue;
        fakeOwner.sent = 0;
        if (c.run(msg, 0) != kIOReturnNotPermitted || fakeOwner.sent != 0) {
            std::printf("FAIL 0x%x is not refused\n", msg);
            return 1;
        }
        refused++;
    }
    // The other gates still come first.
    c.privileged = false;
    fakeOwner.sent = 0;
    if (c.run(PHX_PPSMC_PowerUpVcn, 0) != kIOReturnNotPrivileged || fakeOwner.sent != 0) {
        std::printf("FAIL privilege gate\n");
        return 1;
    }
    c.privileged = true;
    fakeOwner.debug = false;
    if (c.run(PHX_PPSMC_PowerUpVcn, 0) != kIOReturnUnsupported || fakeOwner.sent != 0) {
        std::printf("FAIL debug gate\n");
        return 1;
    }
    fakeOwner.debug = true;
    fakeOwner.sent = 0;
    uint64_t in[2] = {PHX_PPSMC_PowerUpVcn, 0}, out[2] = {7, 7};
    IOExternalMethodArguments wide{in, out, 2, 1};
    if (c.doDbgSmu(&wide) != kIOReturnBadArgument || fakeOwner.sent != 0) {
        std::printf("FAIL shape gate\n");
        return 1;
    }
    std::printf("{\"passed\": true, \"power_messages\": 2, \"refused_ids\": %u, \"GPU_executed\": false}\n", refused);
    return 0;
}
"""


def do_dbg_smu(driver):
    """The real function: from its signature to the end of the function's closing brace."""
    start = driver.index(SIGNATURE)
    return driver[start:driver.index('\n}\n', start) + 3]


def allowed_macro(names):
    return 'static inline bool ALLOWED(uint32_t msg) { return ' + ' || '.join('msg == %s' % name for name in names) + '; }'


class SmuAllowList(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.driver = DRIVER.read_text()
        cls.abi = ABI.read_text()
        cls.function = do_dbg_smu(cls.driver)
        # The ids the switch names, read from the function itself instead of retyped.
        cls.names = re.findall(r'case (PHX_PPSMC_\w+):', cls.function)

    def test_the_two_vcn_power_ids_are_defined_from_linux(self):
        ids = dict(re.findall(r'^#define (PHX_PPSMC_\w+)\s+(0x[0-9A-Fa-f]+)u', self.abi, re.M))
        for name, value in VCN_POWER.items():
            self.assertEqual(ids.get(name), '0x%02X' % value, name)

    def test_the_allow_list_names_the_vcn_power_messages_once_each(self):
        self.assertIn(VCN_ROWS, self.function)
        for name in VCN_POWER:
            self.assertEqual(self.names.count(name), 1, name)
        self.assertIn('PHX_PPSMC_SetSoftMaxSocclkByFreq', self.names)
        self.assertEqual(len(self.names), len(set(self.names)), 'the allow-list names each id once')
        # Every id the switch names is defined, and nothing outside the function mentions the two.
        defined = set(re.findall(r'^#define (PHX_PPSMC_\w+)\s', self.abi, re.M))
        self.assertEqual(set(self.names) - defined, set())
        for name in VCN_POWER:
            self.assertEqual(self.driver.count(name), 1, name)

    def test_the_real_function_with_cpu_fakes(self):
        without = self.function.replace(VCN_ROWS, '')
        self.assertIn(VCN_ROWS, self.function)
        self.assertNotEqual(without, self.function)
        compiler = shutil.which('clang++') or shutil.which('g++')
        self.assertIsNotNone(compiler, 'a C++ compiler is required for the CPU fixture')
        self.assertEqual(re.findall(r'^#include\s+"', (ROOT / 'src/amd/phx_topology.h').read_text(), re.M), [])
        results = {}
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            # The ABI header includes "../amd/phx_topology.h", so the fixture reproduces that layout in a temporary
            # directory; the kext directory is never written.
            (tmp / 'src/amd').mkdir(parents=True)
            include = tmp / 'src/phxbringup'
            include.mkdir()
            shutil.copyfile(ROOT / 'src/amd/phx_topology.h', tmp / 'src/amd/phx_topology.h')
            shutil.copyfile(ABI, include / 'PhxNativeABI.h')
            fake = FAKE.replace('// ALLOWED_MACRO', allowed_macro(self.names))
            for label, body in (('allow-list', self.function), ('without the two rows', without)):
                src = tmp / 'fixture.cpp'
                src.write_text(fake.replace('// FUNCTION', body))
                binary = tmp / 'fixture'
                built = subprocess.run(
                    [compiler, '-std=c++17', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                     '-fno-sanitize-recover=all', '-I' + str(include), str(src), '-o', str(binary)],
                    capture_output=True, text=True, timeout=180)
                self.assertEqual(built.returncode, 0, label + ' fixture did not compile:\n' + built.stderr)
                results[label] = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
        current, before = results['allow-list'], results['without the two rows']
        self.assertEqual(current.returncode, 0, current.stdout + current.stderr)
        self.assertEqual(current.stderr, '')
        row = json.loads(current.stdout)
        self.assertTrue(row['passed'] and row['GPU_executed'] is False)
        self.assertEqual(row['power_messages'], 2)
        self.assertEqual(row['refused_ids'], 0x100 - len(self.names))
        # Without the rows the same function refuses them: the rows are what changes the behaviour.
        self.assertNotEqual(before.returncode, 0)
        self.assertIn('did not reach the mailbox', before.stdout)


if __name__ == '__main__':
    unittest.main()
