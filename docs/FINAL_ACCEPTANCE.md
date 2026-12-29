# Final acceptance: offline evidence and hardware-only checks

This file is the closing checklist for the branch. It names the single entry point, the artifacts it must produce with
their expected values, the focused commands for individual contracts, and the exact list of checks that cannot be
answered without the 83D3 stand. Nothing below certifies GPU execution on its own.

## 1. One entry point

```sh
make -B test-offline
```

Recorded on 2026-12-12 with `make -B test-offline`.

- `build/offline-report.md` — `Result: **PASS**`;
- Python tests: **97** across **23** suites;
- Native C++ test binaries: **22**;
- `profile × mode × scenario` rows: **225**;
- CPU fallback after injected GPU faults: **10**;
- Device-reset recovery combinations: **5** (full-accel);
- Profile-gated N/A rows: **80**.

Artifacts written by the run:

| File | Content |
|---|---|
| `build/offline-test.log` | full host-test output |
| `build/phx-profile-mode-scenario-matrix.txt` | one row per profile, requested mode, scenario |
| `build/offline-report.md` | PASS/FAIL and the baseline selected path per profile/mode |
| `build/phx-mode-matrix.txt` | mode planner matrix |

## 2. Focused contracts

```sh
make build/tests/test_phx_hardware_ops build/tests/test_phx_core_model \
     build/tests/test_phx_display_frontends build/tests/test_phx_mode_present \
     build/tests/test_phx_optional_engines build/tests/test_phx_page_table \
     build/tests/test_phx_surface_tracker build/tests/test_phx_host_transfer_range
```

`PhxHardwareOps` (ABI 2) now covers MMIO, memory allocate/release, offset-aware VM map/unmap, queue/fence, vblank and
firmware through one explicit contract. `tests/test_phx_hardware_ops.cpp` asserts host-model binding, rejection of an
empty/unspecified backend, and that a backend error code (`-12`, `kIOReturnNoMemory`) survives `phxHardwareMapRange`.
Native call sites already on the contract: BAR5 `rreg/wreg`, BO allocate/release (`doBoCreate`, `boRelease`,
`retireDeferred`), client fence wait (`doWaitSeq` → `retiredRead`), `PhxBringup::vmMap/vmUnmap` via
`vmMapRange`/`vmUnmapRange`, IB submission (`PhxBringup::gpuSubmit` → `submitIb`, backend `IOReturn` preserved)
per-queue fence wait (`fenceWaitRange`; ring-space wait in `gpuSubmitNative` waits on the oldest pending fence) and
the vblank tick (`NVDisplayPipe::isTransactionComplete` reads it through `phxHardwareVblankRead`).
Firmware images: the driver keeps a copy of the staged range in `fwImg[]` and `loadIpFw` reads it back through
`phxHardwareLoadFirmware` (`gFwVerified`/`gFwMismatch`). The BAR0 byte copy into `fw_buf` in `fwStage` stays direct:
the ABI has no device-memory copy operation.

## 3. Kext build and production contract

```sh
sh tools/rebuild-phxbringup.sh "$HOME/gpu-tools/MacKernelSDK" both
codesign --verify --strict src/phxaccel/build/PhxAccel.kext
strings src/phxbringup/build/PhxBringup.kext/Contents/MacOS/PhxBringup | grep -c HostModel   # must be 0
```

`PhxBringup` is injected by OpenCore and is unsigned by design; `PhxAccel` is signed ad-hoc. The build prints the
per-file SHA-256 of every produced artifact; record them in `TIMELINE.md` when the kext is deployed.

## 4. Hardware-only checks (not provable offline)

Each item needs a live capture on 83D3 and an entry in `TIMELINE.md`; host models cannot substitute for it.

- [ ] PT0: `CP_GFX_HQD_VMID=0`, actual table base, full walk of the main and nested IB (every 4 KiB leaf, READ/EXEC),
      and confirmation that ME can read the whole IB, not just the `INDIRECT_BUFFER` header.
- [ ] If PT0 is correct, remove the missing-mapping hypothesis and move to PM4/IB, ME/PFP state, doorbell and RPTR.
- [ ] Queue/sequence/watchdog/TLB: adopted queue, real RPTR/WPTR, TLB invalidation, PFP_SYNC_ME, killWaves behavior
      and recovery sequence.
- [ ] Baseline of the working configuration: versions, build IDs, kext/plugin hashes, display mode, known limits,
      rollback procedure.
- [ ] Scroll-soak with a per-failure snapshot taken before any restart.
- [ ] GPU-06 read-only snapshot: VRAM, BAR0, owner arena, firmware/PSP, GART, rings, WB/fences, scanout buffers,
      mapping generations, active queues.
- [ ] Recovery inventory: installed and Recovery Kernel Collections, available IOGraphics/IOGPU/IOAccelerator
      components, IONDRV and AppleParavirt ABI availability.
- [ ] R1: stock Recovery framebuffer with correct colors, EDID/modes, backlight and cursor, independent of the
      installed system. R2/R3/R4 stay separate and are not implied by R1.
- [ ] Display: OLED modes, colors, backlight, hardware cursor, vblank flip completion, DPMS and sleep/wake.
- [ ] Presentation: GPU-copy fallback, direct-scanout eligibility, measured latency and scroll stability.
- [ ] Optional engines: VCN 4.0.2 H.264 VideoToolbox decode, DMUB/PSR timeout and exit behavior.

Until these run on the stand, the branch demonstrates host-code behavior only and must not be described as
hardware-verified.

## Startup and memory lifecycle audit, 2026-12-12

These x86_64 artifacts were built and signature-checked locally. Hardware verification is pending.

| Component | Mach-O UUID |
|---|---|
| PhxAccel | `201DAAC3-6F46-3FFA-9BA7-4FB353137851` |
| PhxBringup | `2D239D72-3532-341C-8208-85F806A00B90` |
| NVMTLDriver.new | `2A2797C8-B472-379F-BE78-6FF461CD22E7` |

Deploy or roll back the accelerator and the Metal plugin together. Selector 0x103 now only reads
the two surface IDs. Selector 0x104 takes three scalars for acquisition (`buffer, 1, sourceID`)
and two for release (`buffer, 0`). An old plugin cannot acquire a destination on this kext.
A confirmed DMA completion releases the source even if the flip failed. A CP DMA timeout holds
both resources until the fence retires. Uncertain Vulkan completion keeps them quarantined.
Do not force a release on heartbeat loss. A reboot may be needed after device loss.

A deferred GPUVA stays reserved until the fence and unmap both succeed. An overlapping MAP
returns busy during that interval. Pending ranges count toward map slots. Deferred BO bytes count
each backing allocation once, without an extra charge for standalone VA unmaps.
On the laptop, verify map slots return to baseline after client exit. Collect TLB failures, outstanding
fences and deferred bytes together if they do not. Test both CP DMA and Vulkan copy, including
skipped frames, display sleep and reconnect. Verify the actual framebuffer pitch fits the 20 MiB slot.

Use the matching phxboot.sh and phxclaimwatch.sh. Claim stage 9 indicates failure to set the PCI property.
After observing accelerator stages 10–22, phxboot polls without requesting another claim.
Stage numbers are event identifiers. Registration stages 14 and 15 now follow notifier setup.
Only stage 23 means successful start. Stage 24 indicates failure. Check the separate start-step log for
30 (config entry), 31 (fields written) or 32 (config rejected). Polling may miss short transitions.

The host tests exercise nested enable, stamp preparation failure, property publication failure, boot retries
and claim cleanup. They do not prove the Tahoe class layout, real callback ordering or successful teardown
under WindowServer. On the 83D3 check the loaded UUIDs, framebuffer registration, accelerator stage 23,
Metal availability and a working display before exercising suspend or sustained rendering.
