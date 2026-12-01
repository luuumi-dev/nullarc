# S4 hibernate + wake on an HDMI/DP mini PC (Chuwi AuBox, Ryzen 8745HS / Radeon 780M)

macOS Tahoe 26.7.3. The firmware has no usable S3; only S4 hibernation works.

## Recipe
- ACPI `XS3_`->`_S3_` (DSDT) so macOS initiates sleep (S3 itself is never used).
- `WujieSleepPolicy.kext` right after Lilu: force hibernate, copy `IOHibernateRTCVariables` to NVRAM.
- OpenCore `HibernateMode=Auto`, `HibernateSkipsPicker=true`.
- `sudo pmset -a hibernatemode 25 standby 0 autopoweroff 0 powernap 0`.
- Kexts: QiRanChenk `hibernate-resume` branch (wake gate + PhxBringup sleep-hold/VMID-resume) merged with
  gem12 VRAM pool (3840/{2048,1024,512}) + fixed backlight, and the K8 vbl-timing/dbuf patch.
- `tools/phxwake/` daemon: on wake, re-run GPU bring-up, `phxfb_wake=1`, `nvaccelfb=9` then `nvaccelfb=3`,
  re-arm `phxfb_dbuf`/`phxfb_timing`, re-apply clock cap/gating.

Validated: hibernate -> power-button wake restores the 4K@60 desktop in ~4 s (Metal 3, vsync on).

## Known limitation
A post-wake timer-driven capture/composite pass can SIGABRT WindowServer when resuming video
(`CaptureSurfaceMetal::Populate -> MetalIOSurfaceBacking::PrepareForUse -> MetalBacking::AbortWithTextureInfo`).
The `nvaccelfb=3` surface refresh is required for clean display resume but does NOT prevent this abort;
post-hibernation Metal/IOSurface capture-readback state remains inconsistent (see the unimplemented
capture/readback path). For stable video after wake, use display-sleep only (system awake, GPU up), or
accept a compositor restart. A fix requires post-hibernate IOSurface/capture restoration upstream.
