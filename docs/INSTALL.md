# Installing nullarc-ng

**English** · [Русский](INSTALL_RU.md)

nullarc-ng is experimental software that runs in the kernel and inside WindowServer. Keep a way back before you start:
a second bootable macOS or a USB installer, and a copy of your EFI folder.

## What you need

| | |
|---|---|
| GPU | AMD Radeon 780M, 760M or 740M (Phoenix/Hawk Point; PCI 1002:15bf, 15c8, 1900, 164e). Tested on Lenovo IdeaPad Pro 5 83D3 (Ryzen 7 8845H, 2880×1800 120 Hz OLED, macOS Tahoe 26.7.1). |
| macOS | Tahoe 26, installed and booting with OpenCore. |
| OpenCore | A working setup for your machine: Lilu, VirtualSMC and AMFIPass at minimum, plus the rest of the kexts listed in `EFI/OC/REQUIRED_KEXTS.md`. Do not use the sample serials from `EFI/OC/Sample.plist`. |
| Package | `nullarc-ng-780M-v0.1.0-alpha-x86_64.zip` (the nullarc-ng v0.1.0-alpha release), unpacked. It contains the whole stack, firmware, tools and this installer. |

## 1. Install

In Terminal, from the unpacked folder:

```sh
unzip nullarc-ng-780M-v0.1.0-alpha-x86_64.zip
cd nullarc-ng
sudo ./install.sh --check   # optional: checks only, changes nothing
sudo ./install.sh           # install everything; WindowServer composites on the GPU
```

The default run is the complete turnkey install:

1. **OpenCore** — scans all EFI partitions (so a separate OpenCore disk works too), picks the one with
   `EFI/OC/config.plist`, and backs up `config.plist` and any existing `PhxBringup.kext` to
   `EFI/OC/Backups/nullarc-ng-<time>/`. If more than one EFI has OpenCore, it stops and asks for
   `--efi-esp diskXs1` instead of guessing. It copies `PhxBringup.kext` into
   `EFI/OC/Kexts/`, adds (or updates) its **Kernel → Add** entry, appends the required
   `amfi=0x80 amfi_get_out_of_my_way=0x1 -amfipassbeta phxdebug=1` tokens to `boot-args`, sets
   `csr-active-config` to `7F080000` (also in **NVRAM → Delete**) and sets **Misc → Security → SecureBootModel**
   to `Disabled`. It validates the result with `plutil` and restores the backup if anything fails.
2. **Boot-time GPU bring-up** — installs `phxboot.sh`, `full.sh`, `bringup5.sh`, `kinst.sh`, `phxctl`,
   `mesboot` and the nine GPU firmware files into `/Users/Shared/gpu`, plus the LaunchDaemon
   `local.phxboot`.
3. **Kernel driver** — installs `PhxAccel.kext` into `/Library/Extensions` and rebuilds the Auxiliary kernel
   collection (the previous collection is backed up).
4. **Metal + RADV** — installs `NVMTLDriver.bundle` and `nvmtl/` (our Mesa RADV, Vulkan loader, ICD manifest
   and `nvrm610.conf`) into `PhxGPU`, signs the plugin, and links both from `/Library/GPUBundles`.
5. **WindowServer** — arms `nvram phxfb-boot=1`, creates `/Users/Shared/gpu/phxboot-m2` and clears any old
   kill switch, so the desktop uses the 780M after the reboot. If NVRAM cannot be written while SIP is still
   enabled on the current boot, the installer says so and you simply run it once more after the reboot.

> **Before rebooting, enable automatic login** (System Settings → Users & Groups → Automatically log in as …).
> With WindowServer on the GPU the login window can come up black; automatic login avoids getting stuck there.
> The installer warns if it is off.

> `amfi=0x80` lets WindowServer load the ad-hoc signed driver. It turns library validation off for the whole
> system, so FairPlay video (Apple TV+, Netflix in Safari) stops working and some apps that check code signatures
> may refuse to run. The installer does not bundle Lilu, VirtualSMC or AMFIPass; install them from their upstream
> releases if they are not already in your OpenCore setup.

### Options

| Option | Effect |
|---|---|
| *(no option)* / `--windowserver` | Everything above: desktop composited on the 780M. |
| `--apps-only` | Same system install, but WindowServer stays on the firmware framebuffer; Metal apps use the GPU. Useful if you do not want automatic login or the GPU login screen risk. |
| `--no-efi` | Do not touch OpenCore; PhxBringup must already be in `EFI/OC/Kexts` and configured in OpenCore (with boot-args and SIP settings). |
| `--check` | Check the package, OS, GPU, signatures and current OpenCore state; change nothing. |
| `--efi-esp diskXs1` | Use this EFI partition when more than one has `EFI/OC/config.plist` (for example `disk0s1`). |

## 2. First boot

1. Reboot. On the first boot the GPU bring-up takes up to a couple of minutes after power-on.
2. If macOS blocks the new kernel extension or asks to allow it, open **System Settings → Privacy & Security**,
   allow it, and reboot again. If `/Users/Shared/gpu/phxboot-off` appears after a boot where the kext was not
   yet approved, run `sudo ./install.sh` once more from the package folder.
3. Check:

```sh
tail -n 5 /var/log/phxboot.log                 # must end with "done"
ioreg -l | grep phx-build                      # PhxBringup attached (build N)
sysctl debug.phxfb_published debug.phxfb_latched  # grow while the screen changes
```

On the GPU copy path `debug.nvaccel_iop_ok` can stay flat; `debug.phxfb_published` and `debug.phxfb_latched`
are the presentation counters that grow while frames are shown. System Information → Graphics/Displays should
show **AMD Radeon 780M** with **Metal Support: Metal 3**. The
first time a new visual effect appears, its shader is translated and compiled: expect a 1–3 second pause once;
afterwards it comes from the on-disk cache.

With `--apps-only`, apps get Metal on the GPU while the desktop remains on the firmware framebuffer. Run
`sudo ./install.sh` later to move WindowServer to the GPU too.

## Where things go

| What | Where |
|---|---|
| `PhxBringup.kext` and its OpenCore entry | `EFI/OC/Kexts/PhxBringup.kext`, `EFI/OC/config.plist` |
| Backup of the old `config.plist` and `PhxBringup.kext` | `EFI/OC/Backups/nullarc-ng-<time>/` |
| Boot-time GPU bring-up (`phxboot.sh`, scripts, `phxctl`, `mesboot`) and firmware | `/Users/Shared/gpu` |
| LaunchDaemon that runs it at every boot | `/Library/LaunchDaemons/local.phxboot.plist` |
| `PhxAccel.kext`, built into the Auxiliary kernel collection | `/Library/Extensions` |
| Metal plugin `NVMTLDriver.bundle` and Mesa RADV `nvmtl/` | `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU`, linked from `/Library/GPUBundles` |

The plugin lives under `/System/Library/CoreServices` because sandboxed GPU processes (Safari's, Chromium's) may
load code only from system paths. That folder is a firmlink into the Data volume: the sealed system volume stays
untouched.

## When something goes wrong

phxboot guards each boot:

- a boot where the bring-up did not finish is detected on the next one: that boot leaves the GPU off and creates
  `/Users/Shared/gpu/phxboot-off`;
- if WindowServer crashes or hangs 3 times within 90 seconds during the guarded first boot, phxboot returns to
  the firmware framebuffer and reboots;
- later in the session, two WindowServer hang reports within 2 minutes trigger a reboot; three such reboots
  within 2 minutes take WindowServer back off the GPU;
- background neural-network work (`mediaanalysisd`, `photoanalysisd`, `Spotlight`) is kept off the GPU: its
  convolution kernels hung the GPU in testing. It runs on the CPU as before.

To turn the GPU off by hand: `sudo touch /Users/Shared/gpu/phxboot-off` and reboot. To turn it on again:
`sudo rm /Users/Shared/gpu/phxboot-off` and run `sudo ./install.sh` (or reboot). If macOS no longer boots,
start without PhxBringup: restore the backup `config.plist` and `PhxBringup.kext` from your EFI copy (or disable
the entry in OpenCore), boot, and run the uninstaller.

## Updating

Unpack the new package and run `sudo ./install.sh` again (same option as before). The installer refreshes its
EFI backup, replaces the kexts, plugin, RADV and tools, and keeps the plugin's `aircache`/`spvcache`. Reboot.
If the release notes mention a new `PhxBringup.kext`, the installer copies it automatically.

## Uninstalling

```sh
sudo ./uninstall.sh                    # system files + PhxBringup entry and kext in OpenCore (with backup)
sudo ./uninstall.sh --keep-efi         # system files only; remove the OpenCore pieces by hand
sudo ./uninstall.sh --efi-esp diskXs1  # choose the OpenCore EFI when several exist
```

The uninstaller backs up `config.plist` and `PhxBringup.kext` under `EFI/OC/Backups/nullarc-ng-uninstall-<time>/`
before removing the entry and folder. It leaves `boot-args`, `csr-active-config` and `SecureBootModel`
unchanged; remove or restore them in OpenCore if nothing else needs them.

The Auxiliary kernel collection is rebuilt without `PhxAccel` but with every other bundle it contained; it is
never deleted wholesale, and if a safe rebuild cannot be verified the old collection is kept and the uninstaller
stops with a message. In `/Users/Shared/gpu` only the installed scripts, tools, firmware and state markers are
removed; `/Users/Shared/gpu/backup` and any other files you keep there survive. Reboot afterwards.

## Not part of nullarc-ng

- **Audio:** macOS Tahoe no longer ships `AppleHDA.kext`. AppleALC alone gives no sound; AppleHDA has to be
  restored (OpenCore Legacy Patcher does it). nullarc-ng does not redistribute Apple software.
- **Battery, Wi-Fi, Bluetooth:** regular hackintosh kexts, see `EFI/OC/REQUIRED_KEXTS.md` (repository:
  `hardware/REQUIRED_KEXTS.md`). The `extras/firebat-u6c/` SSDT is for the reference Firebat U6C, not the Lenovo.
- **Not verified yet:** hardware VCN video decode/encode, system sleep / S4 hibernation, HDR/EDR and variable
  refresh rate. See `GOAL.md` in the repository for the current status.
