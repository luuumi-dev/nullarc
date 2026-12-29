# nullarc-ng

**AMD Radeon 780M driver stack for macOS Tahoe**

[English](README.md) | [Русский](README_RU.md)

A Radeon 780M fork of [nullarc](https://github.com/luuumi-dev/nullarc/tree/e1bbe9d0). Upstream already ran Metal over Mesa RADV and composited the desktop at 120 Hz. We brought that stack to the **Lenovo IdeaPad Pro 5 83D3** (Ryzen 7 8845H, 2880×1800 120 Hz OLED, macOS Tahoe 26.7.1) and took it further: a full-GPU desktop, dynamic 10-bit scan-out including `l10r`, GPU frame copies with display latch checks, Safari stability fixes and a host-checked VCN framework.

[Lenovo 83D3 hardware captures](hardware/dumps/lenovo_83d3/) include ACPI, panel EDID, GPU topology and firmware hashes.

## Release and one-command install

`nullarc-ng-780M-v0.1.0-alpha-x86_64.zip` is the complete x86_64 package: `PhxBringup.kext`, `PhxAccel.kext`, `NVMTLDriver.bundle` built from `src/nmplugin`, Mesa RADV with patches `0001`–`0009`, the Vulkan loader, ICD manifest, `nvrm610.conf`, all nine GPU firmware files, bring-up scripts, `phxctl`/`mesboot`, OpenCore samples and required-kexts list, licenses and the installer.

Requirements: macOS Tahoe 26 booting with OpenCore on a Radeon 780M/760M/740M (PCI 1002:15bf/15c8/1900/164e), with Lilu, VirtualSMC and AMFIPass already working. **Back up your EFI folder first.**

```sh
unzip nullarc-ng-780M-v0.1.0-alpha-x86_64.zip
cd nullarc-ng
sudo ./install.sh --check   # optional: checks only, changes nothing
sudo ./install.sh           # installs EFI + system files; desktop composites on the 780M
```

The installer mounts the EFI partition, copies `PhxBringup.kext`, patches `config.plist` (Kernel → Add, required boot-args, `csr-active-config 7F080000`, `SecureBootModel Disabled`) with a full backup, installs the GPU firmware and boot scripts, builds `PhxAccel.kext` into the Auxiliary kernel collection, installs the Metal plugin and RADV, and arms `nvram phxfb-boot=1` for WindowServer.

**Before rebooting, enable automatic login** (System Settings → Users & Groups): the GPU login window can be black. If macOS asks to allow the kext, open System Settings → Privacy & Security, allow it and reboot again. Check `/var/log/phxboot.log` ends with `done` and `sysctl debug.phxfb_published debug.phxfb_latched` grow while the screen changes. On the GPU copy path `debug.nvaccel_iop_ok` can stay flat.

`--apps-only` keeps WindowServer on the firmware framebuffer (Metal in apps only); `--no-efi` skips OpenCore; `--efi-esp diskXs1` selects the OpenCore EFI when several EFI partitions exist. Full instructions: [English](docs/INSTALL.md) · [Русский](docs/INSTALL_RU.md). Remove with `sudo ./uninstall.sh`.

> `amfi=0x80` disables library validation system-wide: FairPlay video (Apple TV+, Netflix in Safari) stops working and some apps may refuse to run. The package does not include Lilu, VirtualSMC or AMFIPass. System sleep / S4 hibernation and hardware VCN decode are not working yet.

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

## What we achieved

- **Working 780M desktop at 120 Hz.** WindowServer composites on the GPU. A 260-card CoreAnimation scroll stress page measured **119.1 fps out of 120** (avg 8.40 ms, p95 10 ms, p99 11 ms, max 19 ms).
- **Dynamic 10-bit scan-out path, including `l10r`.** The plugin passes the copied surface pixel format with the flip (`0x102`); `PhxAMDFB` programs HUBP `DCSURF_SURFACE_CONFIG` (`b + 0x05e5`) in the same flip as the address: BGRA → ARGB8888 (`0x08`), l10r → ARGB2101010 (`0x0A`). The CPU fallback still narrows to 8 bits and declares `0x08`. After the fix, the live GPU-copy run verified ~60 copies/s, 1.27–1.30 ms average, `flips_err 0` and rising `phxfb_latched`; a live `l10r` surface switch (HUBP `0x0A`) was not observed in that run and is still to be confirmed.
- **GPU scan-out pipeline.** Double-buffered carve-out written by raw **PM4 DMA_DATA** through `nvmtl_cpdma.c`, with surface-ID/display-pipe matching, latch wait, DMA window self-check, heartbeat/deadline handshake and automatic CPU fallback. Measured **~1.3 ms** per 2880×1800 frame (20.7 MB), `flips_err 0`.
- **All 28 findings of the 780M-Audit closed** (8 Metal, 7 memory, 6 display, 6 power, 1 video): visible VRAM exhaustion, WebKit/Safari black tiles (`pendingUnmaps`, `doBoFree` Busy, scan-out memory-type/handle collision), 10-bit freeze, `VkImage` park/reuse (64 entries / 64 MiB), scheduler-friendly waits, BO/VA lifetime, deferred frees, upload and timeline reservation, command-buffer init failures.
- **Mesa fixes ready for upstream.** Patches `0001`–`0009` in `mesa-patches-phoenix/`; generic Darwin/RADV fixes isolated in the clean PR branch `pr/darwin-radv-lifetime-fixes` (BO lifetime and EBUSY frees, VA reuse, transactional uploads, failure-safe command buffers, honest VCN caps).
- **VCN 4.x host-checked V2–V5 framework.** Versioned video ABI (selectors 40–43), profile/firmware plans with SHA-256 checks and non-overlapping memory placement, async engine state machine with 64-bit fences, NV12/P010 validation, `SessionQueue` semantics and `tools/vcnprobe`. Hardware VCN is deliberately **not claimed**: caps stay zero until a real self-test passes.
- **Verification.** `make -B test-offline`: **PASS** — **115 Python tests across 23 suites, 23 C++ test binaries, 225 profile/mode/scenario matrix rows**. `python3 tools/phxctl/verify_audit_fixes.py`: **ALL PASS**.

## Still ahead

- Hardware VCN bring-up and real H.264 decode/encode, then RADV video and MediaExtension.
- System sleep / S4 hibernation (display sleep and wake work; full system suspend is not solved — the DarkWake watchdog panic remains).
- Direct zero-copy scan-out, HDR/EDR, variable refresh, external displays, and validating the stack on more than the 83D3 reference laptop.
- Upstreaming the Mesa/Darwin fixes and the driver changes where upstream accepts them.

## Verify and build from source

```sh
make -B test-offline
# Optional audit requires the Phoenix-patched Mesa source tree in ../mesa-phoenix
python3 tools/phxctl/verify_audit_fixes.py

(cd src/phxaccel && sh build.sh /path/to/MacKernelSDK)
(cd src/phxbringup && sh build.sh /path/to/MacKernelSDK)
```

Current status and roadmap: [GOAL.md](GOAL.md). Audit notes: [docs/AUDIT_FIXES_20261217.md](docs/AUDIT_FIXES_20261217.md). Installation: [docs/INSTALL.md](docs/INSTALL.md) · [docs/INSTALL_RU.md](docs/INSTALL_RU.md).

## Credits

Based on [nullarc](https://github.com/luuumi-dev/nullarc) by luuumi-dev and contributors. Original licensing terms remain in `LICENSE`; see also `THIRD_PARTY_NOTICES.md` and `LICENSES/`.
