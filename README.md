# nullarc-ng

**Next-generation AMD Radeon 780M driver stack for macOS Tahoe**

[English](README.md) | [Русский](README_RU.md)

A Radeon 780M fork of [nullarc](https://github.com/luuumi-dev/nullarc/tree/e1bbe9d0). Upstream already ran Metal over Mesa RADV and composited the desktop at 120 Hz. We brought that stack to the **Lenovo IdeaPad Pro 5 83D3** with a Ryzen 7 8845H, 2880×1800 OLED and macOS Tahoe 26.7.1. Most of our work concerns how frames reach the panel and how the driver manages GPU memory.

[Lenovo 83D3 hardware captures](hardware/dumps/lenovo_83d3/) include ACPI, panel EDID, GPU topology and firmware hashes.

## Changes since e1bbe9d0

We added **27 files** under `src/` and changed **22 of the original 140**, comparing Git file contents and excluding the compiled plugin.

| Area | Contribution in nullarc-ng |
|---|---|
| Presentation | [CP DMA](src/nmplugin/nvmtl_cpdma.c) copies into one of two buffers. The driver checks that the display controller has latched the flip before reusing a buffer. |
| Colour | [PhxAMDFB](src/phxaccel/accel/phxfb.cpp) switches format and address together, preserving 10 bits per channel when WindowServer switches from BGRA to l10r. |
| Safari | Fixed premature buffer release and handle collisions. See the [audit notes](docs/AUDIT_FIXES_20261217.md). |
| Mesa | Added patches 0008 and 0009 to the seven upstream patches for GPU address reuse and upload error handling. |
| Video | Added a [VCN model](src/phxbringup/PhxVcnEngine.h) and vcnprobe. Hardware decoding remains unverified. |
| Verification | The number of files under tests/ grew from 36 to 62. |

Upstream reports 116–120 FPS on the Firebat U6C at 2560×1600. We measured 119.1 FPS in a scrolling workload on the Lenovo. Different machines and workloads preclude a percentage speedup claim.

**Builds.** The experimental x86_64 ZIP contains PhxBringup and PhxAccel only. Metal also requires matching NVMTLDriver, RADV, firmware and bring-up tools.

---

## What we achieved

### A working, fast 780M desktop on a real laptop

- WindowServer composites on the 780M at the panel refresh rate.
- A 260-card CoreAnimation scroll stress page measured **119.1 fps out of 120**
  (avg 8.40 ms, p95 10 ms, p99 11 ms, max 19 ms).

### Dynamic 10-bit scan-out — including `l10r`

- The display surface can switch to 10-bit `l10r` (ARGB2101010) at runtime.
- The plugin now passes the copied surface pixel format with the flip
  (`0x102`), and `PhxAMDFB` programs HUBP `DCSURF_SURFACE_CONFIG`
  (`b + 0x05e5`) in the same flip as the address:
  - `BGRA` → ARGB8888 (`0x08`)
  - `l10r` → ARGB2101010 (`0x0A`)
- Result: no rainbow bands, no CPU 10→8-bit narrowing, and no stall when
  WindowServer switches colour-management modes. The CPU fallback still
  narrows to 8-bit and declares its format explicitly.

### GPU scan-out pipeline

- Double-buffered carve-out in the display arena, written by the GPU and
  flipped to HUBP by the userspace plugin.
- Raw **PM4 DMA_DATA** frame copies through `nvmtl_cpdma.c` — no RADV
  submission/fence dependency on the frame path.
- Measured **~1.3 ms** per full 2880×1800 frame (20.7 MB), with
  `flips_err 0` in live runs.
- Surface-ID matching against the display pipe, source page import cache,
  VBL-aligned flip option, latch wait, self-check of landed DMA windows,
  heartbeat/deadline handshake, and automatic fallback to the CPU path.

### Stability and performance fixes from the 780M-Audit

The full 28-item 780M-Audit register is closed: **8 Metal, 7 memory,
6 display, 6 power, 1 video** findings.

Highlights:
- Fixed visible VRAM pool exhaustion (GPU-only images now use the high
  pool; descriptor-pool OOM eliminated).
- Fixed WebKit/Safari black tiles: `pendingUnmaps` lifetime, `doBoFree`
  Busy handling, and scan-out memory type colliding with BO handles
  (multiplexed scan-out memory is now above `0x1000`).
- Fixed the 10-bit `l10r` output freeze while keeping the GPU path.
- Added `VkImage` park/reuse (64 entries / 64 MiB) and reduced texture
  churn.
- Replaced busy-spin waits with scheduler-friendly sleep
  (`IOLockSleepDeadline` / `IOSleep` slices), reducing system CPU.
- Fixed BO lifetime/VA reuse, deferred BO frees, upload handling, timeline
  signal reservation, and command-buffer initialisation failures.

### Mesa / RADV fixes ready for upstream

- Patches `0001`–`0009` in `mesa-patches-phoenix/`.
- The generic Darwin/RADV fixes are isolated in a clean PR branch
  (`pr/darwin-radv-lifetime-fixes`):
  - BO lifetime, EBUSY deferred frees, handle unpublish ordering, retry of
    transient MAP failures, alternate VA allocation;
  - timeline signal pre-reservation before submission;
  - transactional command-buffer uploads and failure-safe command-buffer
    creation;
  - honest VCN caps/ring/firmware reporting until the engine passes its
    self-test.

### VCN 4.x video: host-checked V2–V5 framework

- Versioned video ABI (`src/phxvideo/PhxVideoABI.h`), selectors 40–43.
- `PhxVcnProfile` / `PhxVcnFirmwarePlan` / `PhxVcnEnginePlan`:
  exact version matching, firmware header/SHA-256 checks, non-overlapping
  memory placement against TMR/framebuffer/rings.
- `phx::vcn::Engine` state machine with held-memory fault handling and
  64-bit `FenceExtender`.
- NV12/P010 surface validation, packet ordering, and `SessionQueue`
  semantics (single terminal result, drain/reset/reconfigure rules).
- `tools/vcnprobe` and MediaExtension SDK audit notes.
- Hardware VCN bring-up is deliberately **not** claimed yet: caps stay
  zero and video selectors return empty/Unsupported until the engine
  passes a real hardware self-test.

### Verification, tooling and documentation

- `make -B test-offline`: **PASS** — **114 Python tests across 23 suites,
  23 C++ test binaries, 225 profile/mode/scenario matrix rows**.
- `python3 tools/phxctl/verify_audit_fixes.py`: **ALL PASS**.
- Deployment scripts stage, sign, verify, and back up kexts/AuxKC/plugin
  before replacing anything.
- `frameprobe`, `mtlprobe` (including reuse soak), `vcnprobe`,
  `phxctl` diagnostics, 83D3 recovery inventory and hardware/ACPI dumps.

---

## Still ahead

- Hardware VCN bring-up and real H.264 decode/encode, then RADV video and
  MediaExtension.
- System sleep / S4 hibernation (display sleep and wake are working;
  full system suspend is the next frontier).
- Direct zero-copy scan-out, HDR/EDR, variable refresh, and further
  upstreaming of the Mesa fixes.

## Verify

```sh
make -B test-offline
python3 tools/phxctl/verify_audit_fixes.py
```

## Credits

Based on [nullarc](https://github.com/luuumi-dev/nullarc) by luuumi-dev and
contributors. Original licensing terms remain in `LICENSE`.
