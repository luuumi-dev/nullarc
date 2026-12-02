# VCN 4.0.2 hardware decode (Radeon 780M)

H.264 and HEVC (8-bit Main and 10-bit Main10) decoded by the VCN 4.0.2 engine of the Radeon 780M (Phoenix,
`gfx1103`), through PhxBringup's existing debug selectors. No queue is adopted, no doorbell is rung, and nothing here
reaches MES, the CP or a client's VM.

## What is here

| Path | What |
|---|---|
| `src/amd/phx_vcn40.h` | VCN 4.0.x register offsets and bit masks (Linux `vcn_4_0_0_offset.h`, `vcn_4_0_0_sh_mask.h`), the unified-queue start plan and its memory-window checks |
| `src/amd/phx_vcn_msg.h` | The RDECODE messages, transcribed from Mesa's `ac_vcn_dec.h` and `ac_vcn.h` |
| `src/amd/rdna3_vcn_firmware.*` | Checks that a `vcn_4_0_2.bin` image is the VCN 4.0.2 firmware the discovery table names |
| `src/phxbringup/PhxVcnQueue.h` | VCN unified-queue indirect-buffer headers, with the MMHUB VM-flush sequence |
| `src/vcn/` | The decode stack: bitstream reader, H.264 and HEVC parsers (ISO/IEC 14496-10, ISO/IEC 23008-2), the per-codec message builders, the decoders and their target/DPB pools, the session that turns a picture into an indirect buffer, the ring transport, and the VRAM device |
| `tools/phxctl/vcnboot.cpp` | Brings the VCN up: power, firmware load, DPG boot, ring test, stop |
| `tools/phxctl/vcndecode.cpp` | Decodes an Annex-B stream on the CPU (`--dry-run`) or on the VCN (`--live`) |

PhxBringup's change is five lines: the debug SMU selector's allow-list names `PowerUpVcn` (0x07) and `PowerDownVcn`
(0x06), and `PhxNativeABI.h` defines the two ids. The VCN is power gated by default, so without them every VCN register
reads all ones. The selector still refuses every other id before the mailbox, and its debug, privilege and shape gates
still come first.

## Build and test

```sh
make test CXX=clang++          # unit tests, including the VCN ones; no hardware and no macOS needed
make test-vcn CXX=clang++      # the VCN unit tests again, plus the three tool tests (macOS)
make vcn-tools CXX=clang++     # build/vcnboot and build/vcndecode (macOS: IOKit, CoreFoundation)
```

Every VCN unit test is built with `-fsanitize=address,undefined -fno-sanitize-recover=all`. Thirteen of them cover the
stack bottom-up: firmware metadata, the start plan, the message layouts (checked against Mesa's own structs, compiled
verbatim), the queue headers, the session, the bitstream reader, the H.264 and HEVC parsers, the per-codec messages,
the decode pipelines and the VRAM device. The tool tests compile `vcnboot` and `vcndecode`, run their hardware-free
commands and read their source for the selectors they may use. `tests/test_phx_vcn_smu_power.py` compiles the real
`doDbgSmu` function against a fake owner and checks that the two power messages reach the mailbox and nothing else does.

`tests/test_phx_h264_parser.cpp` and `tests/test_phx_h264_pipeline.cpp` also run a real 1080p stream, picture by
picture against an independent trace, when `PHX_H264_SAMPLE` points at it; the sample is not in the repository.

## Using the tools

Both need root and a PhxBringup started with `phxdebug=1`. `vcnboot` goes first:

```sh
vcnboot status                     # do the VCN registers answer?
vcnboot powerup                    # SMU PowerUpVcn, then read them again
vcnboot load vcn_4_0_2.bin         # hand the firmware to the PSP
vcnboot boot-dpg                   # arm DPG and start the VCPU (add --zero-windows only on cold DRAM); then
vcnboot ringtest                   # one END on the ring, and the read pointer moves
vcndecode --probe-live             # read-only: geometry, power, ring, and is the arena zero
vcndecode --live --codec h264 --selftest --out-yuv out.nv12
vcnboot stop                       # and 'vcnboot powerdown' to gate the block again
```

`vcndecode` without `--live` is a CPU simulation over an in-memory VRAM/MMIO backend: it opens no IOKit service and
touches no register. `--live` writes only through the debug selectors `HELLO` (0), `READREGS` (2), `DBG_VRAM_READ`
(102), `DBG_WRITE_REG` (108) and `DBG_VRAM_WRITE` (109).

### VRAM layout the tools assume

| Offset | Size | Use |
|---|---|---|
| `0x0000000` | 16 MiB | console framebuffer |
| `0x01100000` | up to 36 KiB | PSP ring, command buffer and fence (`pspRing`) |
| `0x01400000` | 16 MiB | PSP TMR (`PHX_VRAM_TMR_OFF`) |
| `0x04000000` | 16 MiB | `fw_buf` (`PHX_VRAM_FWBUF_OFF`) |
| `0x0C400000` | 128 KiB | VCPU stack |
| `0x0C420000` | 512 KiB | VCPU context |
| `0x0C4A0000` | 4 KiB | firmware shared page |
| `0x0C4A1000` | 4 KiB | decode ring, 1024 dwords |
| `0x0C4A2000` | 4 KiB | decode ring, 1024 dwords |
| `0x0C500000` | 32 MiB (up to 56) | decode arena |

`vcnboot boot` and `boot-dpg` refuse to write when a window does not read zero (VRAM that something else is using);
`--zero-windows` clears the windows first, which is right only on cold DRAM. `vcndecode --live` likewise refuses an
arena that is not all zero unless `--skip-zero-check` is given. On a Mac where `bringup5.sh` has set the TMR up with
its 64 MiB size (`[0x8000000, 0xC000000)`), the VCN windows begin 4 MiB above it.

## What was measured

On the Firebat U6C (Ryzen 7 H 255, Radeon 780M), macOS 26.7.2, on 2026-11-29, with the `doDbgSmu` allow-list rows
above added to the driver that was booted there:

- `PowerUpVcn` answered `0x1`, and `UVD_POWER_STATUS` went from `0xffffffff` to `0x1`.
- `LOAD_IP_FW` of `vcn_4_0_2.bin` succeeded (about 65 ms).
- Direct MMIO writes to `CACHE0`, `CACHE1` and `UVD_VCPU_CNTL` are PSP-locked on this part, so the DPG SRAM table goes
  through the PSP as `GFX_FW_TYPE_VCN0_RAM` (49); that arms the block, enables the unified queue and passes
  `ringtest` (`rptr 0 -> 64`, a clean wrap of the 1024-dword ring).
- `vcndecode --live`, compared byte for byte with Apple's `VTDecompressionSession` decoding the same bitstreams:

| Stream | Frames | Differing bytes |
|---|---|---|
| H.264 High 320x240, B-frames | 8 | 0 / 921,600 |
| HEVC Main 320x240, hierarchical B-frames | 8 | 0 / 921,600 |
| HEVC Main10 320x240, P010 | 4 | 0 / 921,600 |
| H.264 High 1280x720 | 4 | 0 / 5,529,600 |
| H.264 High 1920x1080 | 4 | 0 / 12,441,600 |
| HEVC Main 1920x1080 | 4 | 0 / 12,441,600 |
| HEVC Main 3840x2160 | 4 | 0 / 49,766,400 |

Throughput, with readback off (`--arena-mb 56 --no-readback`): HEVC Main 1080p, 60 frames in 352 ms (170.5 fps);
H.264 High 1080p with a mid-stream IDR, 60 frames in 711 ms (84.4 fps); HEVC Main 4K, 4 frames in 171 ms (23.4 fps,
including session create and a dword-by-dword bitstream upload through `DBG_VRAM_WRITE`).

Two results on real silicon shaped the decoders, and the tests hold them: decode surfaces use
`RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11`, and each slot gets a distinct DPB buffer and a separate linear target, so the
VCN's tiled reconstruction never overwrites the NV12 or P010 output.

## What is not done

- Those measurements were taken with a PhxBringup built from a larger downstream tree, not from this one. The
  allow-list rows are the same five lines; this tree's kext was compiled against MacKernelSDK but has not been run
  against the VCN.
- Interrupts: completion is polled through the debug selectors.
- Decode needs `phxdebug=1` and root, because everything goes through the debug selectors. A kernel-owned VCN ring
  with per-context VMID page tables is the next step, then a VideoToolbox or FFmpeg path.
- VP9 and AV1 are not parsed. The JPEG block is not touched.
