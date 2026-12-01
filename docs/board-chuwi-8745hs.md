# Board notes: Chuwi AuBox, Ryzen 7 8745HS (Radeon 780M, PCI 1002:1900 rev b3)

macOS Tahoe 26.7.3, OpenCore. Field results from bringing up nullarc on this Chuwi AuBox HDMI/DP
mini PC (the reference `hardware/` config is a desktop 8500G; mini PCs differ in display wiring).

## What works
- **Native DisplayPort (full-size socket, direct from the APU):** the firmware GOP lights it at
  **3840x2160@60** and `PhxAMDFB` adopts it; macOS offers HiDPI "looks like 1920x1080". Metal 3.
  This is the reliable 4K path on this board — no runtime modeset required.
- GPU bring-up (PSP/MES/GPUVM), `PhxAccel` + `NVMTLDriver.bundle` desktop compositing.

## Display wiring differences vs the reference
- **HDMI is rate-limited by the firmware GOP to HDMI 1.4 (~300 MHz, width <= 1920).** Forcing
  3840x2160 or 2560x1440 in OpenCore falls back to 800x600; only <=1920-wide modes are produced.
  4K@60 over HDMI therefore needs a runtime HDMI 2.0 modeset (SCDC), not the GOP.
- **The HDMI monitor is not on DDC line 0.** `phx_dcn_i2c.h` (`Ddc1`) assumes GOP left DDC1 in
  hardware-I2C mode (true on the reference desktop). On this board EDID reads return a bad header
  and SCDC writes do not land, so a HDMI 2.0 modeset blacks out (monitor never told to scramble,
  or left scrambled). The correct DDC line for the HDMI-A-1 connector must be detected/probed.
- **USB-C display outputs go through the USB4 router (NHI, PCI 1022:1669)**, which has no macOS
  driver — so USB-C/DP-alt-mode is unusable; only the direct full-size DP works.

## VBIOS
- Fetched from ACPI **VFCT** (Linux: `amdgpu_vbios` debugfs). ATOM BIOS `113-PHXGENERIC-001`,
  16896 bytes. Needed by the DAL DMUB firmware for PHY/PLL programming in a runtime modeset.

## Runtime modeset
- `tools/phxctl/phxmode.cpp` (this PR) exposes the otherwise test-only `phxdcn314::modeset()` at
  runtime, with a 10 s auto-revert watchdog for safe live testing. HDMI 2.0 (>340 MHz) still needs
  the DDC-line fix above; sub-340 MHz and the DP path are the tractable cases.