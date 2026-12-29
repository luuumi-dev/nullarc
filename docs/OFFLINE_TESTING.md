# Offline verification

`make test-offline` is the single entry point for the host-only suite. It does not load a kext, open an IOKit service, touch MMIO, or exercise a physical GPU. It runs the existing regression suite, compiles deterministic PhxCore/PhxDisplay/PhxPresent/frontend/optional-engine models, injects queue and display faults, and produces a mode/profile matrix.

The run writes:

- `build/offline-test.log` — full test output;
- `build/phx-profile-mode-scenario-matrix.txt` — one row per profile, requested mode, and scenario;
- `build/offline-report.md` — concise summary and the baseline selected path per profile/mode.

The host suite also validates the explicit `PhxHardwareOps` boundary for MMIO, memory/VM mapping, queue/fence,
vblank, and firmware calls. Tests bind only `HostModel`; an empty or unspecified backend is rejected. The same tested
`PhxMmioWindow` callbacks now back native BAR5 `rreg/wreg`, with alignment and aperture bounds checked before access.
The display model validates connector modes, primary-plane formats and scaling, fences, target vblank, backend
acknowledgement, and commit rollback without touching DCN.

Run the smaller focused binaries with `make build/tests/test_phx_core_model build/tests/test_phx_display_frontends build/tests/test_phx_mode_present build/tests/test_phx_hardware_ops build/tests/test_phx_optional_engines build/tests/test_phx_page_table build/tests/test_phx_surface_tracker build/tests/test_phx_host_transfer_range` and execute the desired binary from `build/tests/`. `tests/test_surface_wait_contract.py` checks that the native pageoff and sync/async flip call sites honor the same fail-closed contract.

## Profiles and modes

| Profile | Offline policy |
|---|---|
| `off` | Diagnostic path only; no modeled driver startup |
| `bringup-diagnostic` | Bring-up diagnostics; no client GPU submit |
| `display-only` | Display frontend and CPU presentation; no modeled GPU client submit |
| `full-accel` | GPU-copy path may be selected when its prerequisites are present |
| `recovery-framebuffer` | Display/framebuffer lifecycle only; no modeled GPU client submit |

| Requested mode | Offline behavior |
|---|---|
| `diagnostic` | No presentation work |
| `cpu-fallback` | Requires an available CPU framebuffer |
| `gpu-copy` | Requires `full-accel`, a ready display, and GPU-copy capability |
| `direct-scanout` | Requires explicit direct-scanout capability; otherwise selects CPU fallback when available |
| `auto` | Tries direct scanout, then GPU copy for `full-accel`, then CPU fallback |

`phxctl profile|mode set <name>` stores a request for the next boot. It does not rewrite OpenCore configuration, install/uninstall kexts, edit Recovery Kernel Collections, or dynamically change the live hardware path. `PhxModeState` separately models a runtime path commit and rejects it unless the queue is drained, display is idle, capability checks pass, and the generation matches. `direct-scanout` has no hardware implementation in this branch.

The profile manifest is inspectable with `tools/phxctl/profile-manifest.sh <profile>`. It prints source hashes and reports artifacts as not built when no binary exists. A profile description is a planned component set; it is not proof that the matching kext is installed or loaded.

## Fault scenarios

The deterministic matrix covers normal selection, allocation failure, stalled fence, TLB timeout, stale generation, display failure, invalid surface format, missing CPU framebuffer, and device-reset recovery. The reset case proves the offline state machine retains CPU fallback and quarantine until firmware, memory, engines, display, VMID invalidations, and a post-reset retry fence are all acknowledged. Dedicated native-header tests cover PT0 leaf permissions and complete page ranges, bounded base/CTA EDID and DPCD capability parsing, AUX ACK/NACK/DEFER/timeout behavior, explicit HostModel hardware-op binding and tested MMIO window bounds, idempotent VRAM reservation, surface timeout/overflow quarantine, refresh-rate hysteresis, and host-transfer bounds. Source-contract tests check pageoff, CPU read leases, scanout leases through accepted flips, GPU-copy source leases, lease cleanup on fallback, and refusal of a conflicting write before GPU submit. GPU fault cases must either switch to a proven CPU framebuffer path or remain diagnostic; unsafe BO/scanout leases stay quarantined. Profile-gated submissions are reported as N/A rather than counted as successful GPU work.

## Hardware checks still required

- Build and load the kext with the exact MacKernelSDK and target Tahoe SDK.
- Capture the actual `GCVM_CONTEXT0` root and PT0 walk for every page of the stuck IB; host page-table tests only verify the walker and reader contract.
- Verify queue adoption, TLB invalidation, PFP synchronization, watchdog kill behavior, recovery, vblank latch, and buffer ownership on the 83D3 GPU.
- Inventory the installed and Recovery Kernel Collections and confirm IONDRV/Recovery ABI availability before claiming R1.
- Confirm OLED modes, colors, backlight, cursor, sleep/wake, GPU-copy fallback, direct scanout, VCN/DMUB, and performance/scroll stability on the machine.

Until those checks run on hardware, this suite demonstrates host-code behavior only. It cannot certify GPU execution, display output, Recovery integration, or measured performance.
