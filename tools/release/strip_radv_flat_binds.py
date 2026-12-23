#!/usr/bin/env python3
"""Strip flat-namespace weak-import Mesa Vulkan entrypoint binds from libvulkan_radeon.dylib.

Mesa's vk_entrypoints_gen.py emits thousands of weak-import symbols for Vulkan
entrypoints that RADV does not implement.  When linked on Darwin with
`-undefined dynamic_lookup`, ld64 records every one of them in LC_DYLD_INFO_ONLY
as a BIND_SPECIAL_DYLIB_FLAT_LOOKUP (ordinal -2, weak_import) pointer bind.
On macOS Tahoe, dyld resolves each flat-namespace bind by scanning every loaded
image in the process (~6,601 binds x ~100 us = ~600-680 ms on every dlopen of
libvulkan_radeon.dylib, slowing every Metal process startup by ~600 ms).

All of those pointer slots are already 0 in __DATA and are never satisfied by
any image in the process.  Removing them from the bind opcode stream (while
keeping every real dylib bind byte-for-byte equivalent) reduces dlopen() time
from ~634 ms to ~11.4 ms (~55x faster) and MTLCreateSystemDefaultDevice() from
~700 ms to ~84 ms (~8.3x faster).

Usage:
    strip_radv_flat_binds.py <path/to/libvulkan_radeon.dylib>
    strip_radv_flat_binds.py --check <path/to/libvulkan_radeon.dylib>
"""
from __future__ import annotations

import os
from pathlib import Path
import struct
import sys

MH_MAGIC_64 = 0xFEEDFACF
LC_SEGMENT_64 = 0x19
LC_DYLD_INFO = 0x22
LC_DYLD_INFO_ONLY = 0x80000022

BIND_OPCODE_MASK = 0xF0
BIND_IMMEDIATE_MASK = 0x0F

BIND_OPCODE_DONE = 0x00
BIND_OPCODE_SET_DYLIB_ORDINAL_IMM = 0x10
BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB = 0x20
BIND_OPCODE_SET_DYLIB_SPECIAL_IMM = 0x30
BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM = 0x40
BIND_OPCODE_SET_TYPE_IMM = 0x50
BIND_OPCODE_SET_ADDEND_SLEB = 0x60
BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB = 0x70
BIND_OPCODE_ADD_ADDR_ULEB = 0x80
BIND_OPCODE_DO_BIND = 0x90
BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB = 0xA0
BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED = 0xB0
BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB = 0xC0
BIND_OPCODE_THREADED = 0xD0

BIND_TYPE_POINTER = 1
BIND_SPECIAL_DYLIB_FLAT_LOOKUP = -2
BIND_SYMBOL_FLAGS_WEAK_IMPORT = 0x1

PTR_SIZE = 8


def _read_uleb128(data: bytes | bytearray | memoryview, pos: int) -> tuple[int, int]:
    val = 0
    shift = 0
    while True:
        if pos >= len(data):
            raise ValueError("truncated ULEB128 in bind opcode stream")
        b = data[pos]
        pos += 1
        val |= (b & 0x7F) << shift
        if (b & 0x80) == 0:
            return val, pos
        shift += 7


def _read_sleb128(data: bytes | bytearray | memoryview, pos: int) -> tuple[int, int]:
    val = 0
    shift = 0
    while True:
        if pos >= len(data):
            raise ValueError("truncated SLEB128 in bind opcode stream")
        b = data[pos]
        pos += 1
        val |= (b & 0x7F) << shift
        shift += 7
        if (b & 0x80) == 0:
            if b & 0x40:
                val -= 1 << shift
            return val, pos


def _encode_uleb128(val: int) -> bytes:
    if val < 0:
        raise ValueError(f"negative ULEB128 value: {val}")
    out = bytearray()
    while True:
        b = val & 0x7F
        val >>= 7
        if val:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def _encode_sleb128(val: int) -> bytes:
    out = bytearray()
    while True:
        b = val & 0x7F
        val >>= 7
        done = (val == 0 and (b & 0x40) == 0) or (val == -1 and (b & 0x40) != 0)
        if done:
            out.append(b)
            return bytes(out)
        out.append(b | 0x80)


def parse_macho_64(buf: bytes | bytearray):
    if len(buf) < 32:
        raise ValueError("file too small to be a 64-bit Mach-O binary")
    magic, _cputype, _cpusubtype, _filetype, ncmds, sizeofcmds, _flags, _reserved = struct.unpack_from(
        "<IIIIIIII", buf, 0
    )
    if magic != MH_MAGIC_64:
        raise ValueError(f"not a 64-bit little-endian Mach-O binary (magic=0x{magic:08x})")
    if 32 + sizeofcmds > len(buf):
        raise ValueError("Mach-O load commands extend past end of file")

    segments: list[dict] = []
    dyld_info = None
    off = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", buf, off)
        if cmdsize < 8 or off + cmdsize > 32 + sizeofcmds:
            raise ValueError("malformed Mach-O load command size")
        if cmd == LC_SEGMENT_64:
            segname, vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<16sQQQQ", buf, off + 8)
            segments.append({
                "index": len(segments),
                "name": segname.split(b"\x00", 1)[0].decode("ascii", "replace"),
                "vmaddr": vmaddr,
                "vmsize": vmsize,
                "fileoff": fileoff,
                "filesize": filesize,
            })
        elif cmd in (LC_DYLD_INFO, LC_DYLD_INFO_ONLY):
            if cmdsize < 48:
                raise ValueError("malformed LC_DYLD_INFO load command")
            fields = struct.unpack_from("<10I", buf, off + 8)
            dyld_info = {
                "cmd_off": off,
                "rebase_off": fields[0],
                "rebase_size": fields[1],
                "bind_off": fields[2],
                "bind_size": fields[3],
                "weak_bind_off": fields[4],
                "weak_bind_size": fields[5],
                "lazy_bind_off": fields[6],
                "lazy_bind_size": fields[7],
                "export_off": fields[8],
                "export_size": fields[9],
            }
        off += cmdsize
    if dyld_info is None:
        raise ValueError("Mach-O binary has no LC_DYLD_INFO / LC_DYLD_INFO_ONLY command")
    return segments, dyld_info


def decode_bind_stream(stream: bytes | bytearray | memoryview) -> list[tuple]:
    """Decode a dyld bind opcode stream into a list of bind tuples.

    Each tuple is (seg_idx, seg_off, bind_type, lib_ord, flags, symbol, addend).
    """
    binds: list[tuple] = []
    pos = 0
    end = len(stream)

    seg_idx = 0
    seg_off = 0
    bind_type = 0
    lib_ord = 0
    flags = 0
    symbol = b""
    addend = 0

    while pos < end:
        byte = stream[pos]
        pos += 1
        op = byte & BIND_OPCODE_MASK
        imm = byte & BIND_IMMEDIATE_MASK

        if op == BIND_OPCODE_DONE:
            # Padding 0x00 bytes may trail the stream.
            continue
        elif op == BIND_OPCODE_SET_DYLIB_ORDINAL_IMM:
            lib_ord = imm
        elif op == BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB:
            lib_ord, pos = _read_uleb128(stream, pos)
        elif op == BIND_OPCODE_SET_DYLIB_SPECIAL_IMM:
            lib_ord = 0 if imm == 0 else (imm | -16)
        elif op == BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM:
            flags = imm
            nul = stream.find(b"\x00", pos)
            if nul < 0:
                raise ValueError("unterminated symbol name in bind stream")
            symbol = bytes(stream[pos:nul])
            pos = nul + 1
        elif op == BIND_OPCODE_SET_TYPE_IMM:
            bind_type = imm
        elif op == BIND_OPCODE_SET_ADDEND_SLEB:
            addend, pos = _read_sleb128(stream, pos)
        elif op == BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
            seg_idx = imm
            seg_off, pos = _read_uleb128(stream, pos)
        elif op == BIND_OPCODE_ADD_ADDR_ULEB:
            delta, pos = _read_uleb128(stream, pos)
            seg_off = (seg_off + delta) & 0xFFFFFFFFFFFFFFFF
        elif op == BIND_OPCODE_DO_BIND:
            binds.append((seg_idx, seg_off, bind_type, lib_ord, flags, symbol, addend))
            seg_off = (seg_off + PTR_SIZE) & 0xFFFFFFFFFFFFFFFF
        elif op == BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB:
            binds.append((seg_idx, seg_off, bind_type, lib_ord, flags, symbol, addend))
            delta, pos = _read_uleb128(stream, pos)
            seg_off = (seg_off + PTR_SIZE + delta) & 0xFFFFFFFFFFFFFFFF
        elif op == BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED:
            binds.append((seg_idx, seg_off, bind_type, lib_ord, flags, symbol, addend))
            seg_off = (seg_off + PTR_SIZE + imm * PTR_SIZE) & 0xFFFFFFFFFFFFFFFF
        elif op == BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB:
            count, pos = _read_uleb128(stream, pos)
            skip, pos = _read_uleb128(stream, pos)
            for _ in range(count):
                binds.append((seg_idx, seg_off, bind_type, lib_ord, flags, symbol, addend))
                seg_off = (seg_off + PTR_SIZE + skip) & 0xFFFFFFFFFFFFFFFF
        elif op == BIND_OPCODE_THREADED:
            raise ValueError("threaded bind opcodes are not supported by strip_radv_flat_binds")
        else:
            raise ValueError(f"unknown bind opcode 0x{byte:02x}")

    return binds


def encode_bind_stream(binds: list[tuple]) -> bytes:
    """Encode a list of bind tuples back into a compact dyld bind opcode stream."""
    out = bytearray()
    cur_seg = None
    cur_off = None
    cur_type = None
    cur_ord = None
    cur_flags = None
    cur_sym = None
    cur_addend = 0

    for seg_idx, seg_off, bind_type, lib_ord, flags, symbol, addend in binds:
        if lib_ord != cur_ord:
            if lib_ord <= 0:
                out.append(BIND_OPCODE_SET_DYLIB_SPECIAL_IMM | (lib_ord & 0x0F))
            elif lib_ord <= 15:
                out.append(BIND_OPCODE_SET_DYLIB_ORDINAL_IMM | lib_ord)
            else:
                out.append(BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB)
                out.extend(_encode_uleb128(lib_ord))
            cur_ord = lib_ord

        if bind_type != cur_type:
            if not (0 <= bind_type <= 15):
                raise ValueError(f"unsupported bind type: {bind_type}")
            out.append(BIND_OPCODE_SET_TYPE_IMM | bind_type)
            cur_type = bind_type

        if addend != cur_addend:
            out.append(BIND_OPCODE_SET_ADDEND_SLEB)
            out.extend(_encode_sleb128(addend))
            cur_addend = addend

        if symbol != cur_sym or flags != cur_flags:
            if not (0 <= flags <= 15):
                raise ValueError(f"unsupported bind symbol flags: {flags}")
            out.append(BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM | flags)
            out.extend(symbol)
            out.append(0)
            cur_sym = symbol
            cur_flags = flags

        if seg_idx != cur_seg or cur_off != seg_off:
            if not (0 <= seg_idx <= 15):
                raise ValueError(f"unsupported segment index: {seg_idx}")
            out.append(BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | seg_idx)
            out.extend(_encode_uleb128(seg_off))
            cur_seg = seg_idx
            cur_off = seg_off

        out.append(BIND_OPCODE_DO_BIND)
        cur_off = (cur_off + PTR_SIZE) & 0xFFFFFFFFFFFFFFFF

    out.append(BIND_OPCODE_DONE)
    while len(out) % PTR_SIZE != 0:
        out.append(BIND_OPCODE_DONE)
    return bytes(out)


def is_strippable_flat_weak_bind(
    bind: tuple,
    buf: bytes | bytearray,
    segments: list[dict],
) -> bool:
    """Return True only for flat-namespace weak-import pointer binds whose slot is zero."""
    seg_idx, seg_off, bind_type, lib_ord, flags, _symbol, addend = bind
    if lib_ord != BIND_SPECIAL_DYLIB_FLAT_LOOKUP:
        return False
    if (flags & BIND_SYMBOL_FLAGS_WEAK_IMPORT) == 0:
        return False
    if bind_type != BIND_TYPE_POINTER or addend != 0:
        return False
    if seg_idx < 0 or seg_idx >= len(segments):
        raise ValueError(f"bind references invalid segment index {seg_idx}")
    seg = segments[seg_idx]
    if seg_off + PTR_SIZE > seg["filesize"]:
        # Zerofill region (beyond file-backed data) is zero by definition.
        return seg_off + PTR_SIZE <= seg["vmsize"]
    file_pos = seg["fileoff"] + seg_off
    if file_pos + PTR_SIZE > len(buf):
        raise ValueError(f"bind target 0x{file_pos:x} exceeds file size")
    slot = struct.unpack_from("<Q", buf, file_pos)[0]
    if slot != 0:
        raise ValueError(
            f"refusing to strip non-zero flat weak bind slot at seg {seg_idx}+0x{seg_off:x} "
            f"(value=0x{slot:x})"
        )
    return True


def strip_bytes(data: bytes) -> tuple[bytes, dict]:
    """Strip flat-namespace weak-import pointer binds from a 64-bit Mach-O buffer."""
    buf = bytearray(data)
    segments, dyld_info = parse_macho_64(buf)
    bind_off = dyld_info["bind_off"]
    bind_size = dyld_info["bind_size"]
    if bind_off + bind_size > len(buf):
        raise ValueError("LC_DYLD_INFO bind table extends past end of file")

    raw_stream = bytes(buf[bind_off : bind_off + bind_size])
    binds = decode_bind_stream(raw_stream)

    kept: list[tuple] = []
    dropped: list[tuple] = []
    for b in binds:
        if is_strippable_flat_weak_bind(b, buf, segments):
            dropped.append(b)
        else:
            kept.append(b)

    stats = {
        "total_binds": len(binds),
        "dropped_binds": len(dropped),
        "kept_binds": len(kept),
        "old_bind_size": bind_size,
        "new_bind_size": bind_size,
    }
    if not dropped:
        return bytes(buf), stats

    new_stream = encode_bind_stream(kept)
    if len(new_stream) > bind_size:
        raise ValueError(
            f"re-encoded bind stream ({len(new_stream)} B) exceeds original slot ({bind_size} B)"
        )
    # Round-trip verify that every kept bind decodes identically.
    roundtrip = decode_bind_stream(new_stream)
    if roundtrip != kept:
        raise RuntimeError("re-encoded bind stream did not round-trip identically")

    buf[bind_off : bind_off + len(new_stream)] = new_stream
    buf[bind_off + len(new_stream) : bind_off + bind_size] = b"\x00" * (bind_size - len(new_stream))
    # Patch bind_size in LC_DYLD_INFO(_ONLY): fields are rebase_off(0), rebase_size(1), bind_off(2), bind_size(3)
    struct.pack_into("<I", buf, dyld_info["cmd_off"] + 8 + 3 * 4, len(new_stream))

    stats["new_bind_size"] = len(new_stream)
    return bytes(buf), stats


def process_file(path: Path, check_only: bool = False) -> dict:
    original = path.read_bytes()
    patched, stats = strip_bytes(original)
    if check_only:
        if stats["dropped_binds"] > 0:
            raise ValueError(
                f"{path}: still contains {stats['dropped_binds']} flat-namespace weak-import bind(s)"
            )
        return stats
    if stats["dropped_binds"] > 0:
        tmp = path.with_name(f".{path.name}.strip.{os.getpid()}.tmp")
        try:
            tmp.write_bytes(patched)
            os.chmod(tmp, path.stat().st_mode & 0o7777)
            os.replace(tmp, path)
        finally:
            if tmp.exists():
                tmp.unlink(missing_ok=True)
    return stats


def main(argv: list[str]) -> int:
    check_only = False
    args = argv[1:]
    if args and args[0] == "--check":
        check_only = True
        args = args[1:]
    if len(args) != 1:
        sys.exit("usage: strip_radv_flat_binds.py [--check] <libvulkan_radeon.dylib>")
    target = Path(args[0])
    try:
        stats = process_file(target, check_only=check_only)
    except (OSError, ValueError, RuntimeError) as err:
        sys.exit(f"strip_radv_flat_binds: {err}")
    if check_only:
        print(
            f"{target}: ok ({stats['kept_binds']} binds, 0 flat-namespace weak-import binds, "
            f"{stats['old_bind_size']} B)"
        )
    elif stats["dropped_binds"] == 0:
        print(
            f"{target}: already clean ({stats['kept_binds']} binds, {stats['old_bind_size']} B)"
        )
    else:
        print(
            f"{target}: stripped {stats['dropped_binds']} flat-namespace weak-import binds "
            f"({stats['kept_binds']} real binds kept; bind_size "
            f"{stats['old_bind_size']} -> {stats['new_bind_size']} B)"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
