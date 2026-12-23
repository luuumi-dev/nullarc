import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location(
    "strip_radv_flat_binds", ROOT / "tools/release/strip_radv_flat_binds.py"
)
stripper = importlib.util.module_from_spec(spec)
spec.loader.exec_module(stripper)


def _build_synthetic_macho(binds, data_slots=None, pad_bind_bytes=0):
    """Build a minimal 64-bit Mach-O with __TEXT, __DATA, __LINKEDIT and LC_DYLD_INFO_ONLY."""
    data_size = 0x1000
    data_bytes = bytearray(data_size)
    for off, val in (data_slots or {}).items():
        struct.pack_into("<Q", data_bytes, off, val)

    bind_stream = stripper.encode_bind_stream(binds) + (b"\x00" * pad_bind_bytes)

    # Load commands: 3x LC_SEGMENT_64 (72 bytes each) + 1x LC_DYLD_INFO_ONLY (48 bytes)
    ncmds = 4
    sizeofcmds = 3 * 72 + 48
    header_and_cmds = 32 + sizeofcmds
    text_fileoff = 0
    text_filesize = 0x1000
    assert header_and_cmds <= text_filesize
    data_fileoff = text_filesize
    linkedit_fileoff = data_fileoff + data_size
    linkedit_filesize = len(bind_stream)

    out = bytearray(linkedit_fileoff + linkedit_filesize)
    struct.pack_into("<IIIIIIII", out, 0, stripper.MH_MAGIC_64, 0x01000007, 3, 6, ncmds, sizeofcmds, 0, 0)

    def pack_seg(pos, name, vmaddr, vmsize, fileoff, filesize):
        struct.pack_into(
            "<II16sQQQQIIII",
            out,
            pos,
            stripper.LC_SEGMENT_64,
            72,
            name.encode("ascii"),
            vmaddr,
            vmsize,
            fileoff,
            filesize,
            7,
            7,
            0,
            0,
        )

    pos = 32
    pack_seg(pos, "__TEXT", 0x0, text_filesize, text_fileoff, text_filesize)
    pos += 72
    pack_seg(pos, "__DATA", 0x1000, data_size, data_fileoff, data_size)
    pos += 72
    pack_seg(pos, "__LINKEDIT", 0x2000, linkedit_filesize, linkedit_fileoff, linkedit_filesize)
    pos += 72
    struct.pack_into(
        "<II10I",
        out,
        pos,
        stripper.LC_DYLD_INFO_ONLY,
        48,
        0,
        0,
        linkedit_fileoff,
        len(bind_stream),
        0,
        0,
        0,
        0,
        0,
        0,
    )

    out[data_fileoff : data_fileoff + data_size] = data_bytes
    out[linkedit_fileoff : linkedit_fileoff + len(bind_stream)] = bind_stream
    return bytes(out)


class StripRadvFlatBindsTest(unittest.TestCase):
    def test_strips_flat_weak_binds_and_preserves_real_binds(self):
        real_binds = [
            (1, 0x00, 1, 1, 0, b"_malloc", 0),
            (1, 0x08, 1, 2, 0, b"_IOServiceGetMatchingService", 0),
            (1, 0x20, 1, 1, 0, b"_free", 16),
        ]
        flat_weak_binds = [
            (1, 0x100 + i * 8, 1, -2, 1, f"_vkUnusedEntrypoint{i}".encode(), 0)
            for i in range(25)
        ]
        macho = _build_synthetic_macho(real_binds[:2] + flat_weak_binds + real_binds[2:])

        patched, stats = stripper.strip_bytes(macho)
        self.assertEqual(stats["total_binds"], 28)
        self.assertEqual(stats["dropped_binds"], 25)
        self.assertEqual(stats["kept_binds"], 3)
        self.assertLess(stats["new_bind_size"], stats["old_bind_size"])
        self.assertEqual(len(patched), len(macho))

        segs, info = stripper.parse_macho_64(patched)
        self.assertEqual(len(segs), 3)
        self.assertEqual(info["bind_size"], stats["new_bind_size"])
        decoded = stripper.decode_bind_stream(
            patched[info["bind_off"] : info["bind_off"] + info["bind_size"]]
        )
        self.assertEqual(decoded, real_binds)

        # Freed tail bytes in __LINKEDIT must be zero-padded.
        tail = patched[info["bind_off"] + info["bind_size"] : info["bind_off"] + stats["old_bind_size"]]
        self.assertEqual(tail, b"\x00" * len(tail))

        # Running a second time is a no-op.
        patched2, stats2 = stripper.strip_bytes(patched)
        self.assertEqual(stats2["dropped_binds"], 0)
        self.assertEqual(patched2, patched)

    def test_refuses_non_zero_slot(self):
        binds = [
            (1, 0x10, 1, -2, 1, b"_vkWeakNonZero", 0),
        ]
        macho = _build_synthetic_macho(binds, data_slots={0x10: 0xDEADBEEF})
        with self.assertRaises(ValueError):
            stripper.strip_bytes(macho)

    def test_keeps_non_weak_flat_bind(self):
        binds = [
            (1, 0x10, 1, -2, 0, b"_vkRequiredFlat", 0),
            (1, 0x18, 1, -2, 1, b"_vkWeakFlat", 0),
        ]
        macho = _build_synthetic_macho(binds)
        patched, stats = stripper.strip_bytes(macho)
        self.assertEqual(stats["dropped_binds"], 1)
        self.assertEqual(stats["kept_binds"], 1)
        _, info = stripper.parse_macho_64(patched)
        decoded = stripper.decode_bind_stream(
            patched[info["bind_off"] : info["bind_off"] + info["bind_size"]]
        )
        self.assertEqual(decoded, [binds[0]])

    def test_process_file_and_check_mode(self):
        binds = [
            (1, 0x00, 1, 1, 0, b"_memcpy", 0),
            (1, 0x20, 1, -2, 1, b"_vkUnusedWeak", 0),
        ]
        macho = _build_synthetic_macho(binds)
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "libvulkan_radeon.dylib"
            p.write_bytes(macho)
            with self.assertRaises(ValueError):
                stripper.process_file(p, check_only=True)
            stats = stripper.process_file(p, check_only=False)
            self.assertEqual(stats["dropped_binds"], 1)
            check_stats = stripper.process_file(p, check_only=True)
            self.assertEqual(check_stats["dropped_binds"], 0)
            self.assertEqual(check_stats["kept_binds"], 1)


if __name__ == "__main__":
    unittest.main()
