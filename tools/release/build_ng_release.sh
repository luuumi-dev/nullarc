#!/bin/bash
# Build the complete nullarc-ng x86_64 release ZIP on the local Mac from:
#   - the nullarc-ng repository (scripts, installer, docs, kexts, plugin source),
#   - our Mesa RADV build,
#   - the upstream nullarc 0.4.0-alpha release ZIP (firmware, air-runtime/translate, Vulkan loader, ICD).
#
# Usage:
#   tools/release/build_ng_release.sh --upstream-zip /path/to/nullarc-0.4.0-alpha.zip [options]
#
# Options:
#   --out-dir DIR       output directory (default: parent of the repository)
#   --mesa-lib PATH     libvulkan_radeon.dylib built from mesa-phoenix (default: ../mesa-phoenix/build/src/amd/vulkan/libvulkan_radeon.dylib)
#   --vk-include DIR    Vulkan-Headers include directory (default: ~/gpu-tools/Vulkan-Headers/include)
#   --plugin-bin PATH   prebuilt NVMTLDriver binary (default: build from src/nmplugin)
#   --phxaccel KEXT     prebuilt PhxAccel.kext (default: src/phxaccel/build/PhxAccel.kext)
#   --phxbringup KEXT   prebuilt PhxBringup.kext (default: src/phxbringup/build/PhxBringup.kext)
set -euo pipefail

R=$(cd "$(dirname "$0")/../.." && pwd)
UPSTREAM_ZIP=""
OUT_DIR=$(cd "$R/.." && pwd)
MESA_LIB="$R/../mesa-phoenix/build/src/amd/vulkan/libvulkan_radeon.dylib"
VK_INCLUDE="${HOME}/gpu-tools/Vulkan-Headers/include"
PLUGIN_BIN=""
PHXACCEL="$R/src/phxaccel/build/PhxAccel.kext"
PHXBRINGUP="$R/src/phxbringup/build/PhxBringup.kext"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --upstream-zip) UPSTREAM_ZIP=$2; shift 2 ;;
        --out-dir)      OUT_DIR=$2; shift 2 ;;
        --mesa-lib)     MESA_LIB=$2; shift 2 ;;
        --vk-include)   VK_INCLUDE=$2; shift 2 ;;
        --plugin-bin)   PLUGIN_BIN=$2; shift 2 ;;
        --phxaccel)     PHXACCEL=$2; shift 2 ;;
        --phxbringup)   PHXBRINGUP=$2; shift 2 ;;
        -h|--help)      sed -n '2,20p' "$0"; exit 0 ;;
        *) echo "unknown option $1 (see --help)" >&2; exit 2 ;;
    esac
done

die() { echo "error: $*" >&2; exit 1; }
FW="psp_13_0_4_toc.bin gc_11_0_1_pfp.bin gc_11_0_1_me.bin gc_11_0_1_mec.bin gc_11_0_1_mes_2.bin
    gc_11_0_1_mes1.bin gc_11_0_1_imu.bin gc_11_0_1_rlc.bin sdma_6_0_1.bin"

[ -n "$UPSTREAM_ZIP" ] || die "--upstream-zip is required (nullarc 0.4.0-alpha release ZIP with firmware/loader/air-runtime)"
[ -f "$UPSTREAM_ZIP" ] || die "upstream ZIP not found: $UPSTREAM_ZIP"
[ -d "$PHXACCEL" ] || die "PhxAccel.kext not found: $PHXACCEL"
[ -d "$PHXBRINGUP" ] || die "PhxBringup.kext not found: $PHXBRINGUP"
[ -f "$MESA_LIB" ] || die "Mesa RADV library not found: $MESA_LIB"
[ -d "$OUT_DIR" ] || die "output directory does not exist: $OUT_DIR"
if [ -z "$PLUGIN_BIN" ] && [ ! -d "$VK_INCLUDE" ]; then
    die "Vulkan-Headers include directory not found: $VK_INCLUDE (pass --vk-include)"
fi

TMP=$(mktemp -d /tmp/nullarc-ng-release.XXXXXX)
cleanup() { rm -rf "$TMP"; }
trap cleanup EXIT

mkdir -p "$TMP/up"
unzip -q "$UPSTREAM_ZIP" -d "$TMP/up"
UP_PHX=$(find "$TMP/up" -maxdepth 3 -type d -name PhxGPU | head -1)
[ -n "$UP_PHX" ] || die "PhxGPU not found inside $UPSTREAM_ZIP"
UP=${UP_PHX%/PhxGPU}
[ -d "$UP/gpu/fw" ] || die "gpu/fw not found inside $UPSTREAM_ZIP"
[ -d "$UP/PhxGPU/nvmtl" ] || die "PhxGPU/nvmtl not found inside $UPSTREAM_ZIP"

P="$TMP/nullarc-ng"
mkdir -p "$P/EFI/OC/Kexts" "$P/Library/Extensions" "$P/PhxGPU/nvmtl" \
         "$P/gpu/phxctl" "$P/gpu/fw" "$P/extras/firebat-u6c"

# Kernel extensions
ditto "$PHXACCEL" "$P/Library/Extensions/PhxAccel.kext"
ditto "$PHXBRINGUP" "$P/EFI/OC/Kexts/PhxBringup.kext"
cp "$R/hardware/Sample.plist" "$R/hardware/REQUIRED_KEXTS.md" "$P/EFI/OC/"
if [ -f "$R/hardware/acpi/SSDT-ADP1.aml" ] && [ -f "$R/hardware/acpi/SSDT-ADP1.dsl" ]; then
    cp "$R/hardware/acpi/SSDT-ADP1.aml" "$R/hardware/acpi/SSDT-ADP1.dsl" "$P/extras/firebat-u6c/"
elif [ -d "$UP/extras/firebat-u6c" ]; then
    cp "$UP/extras/firebat-u6c/"SSDT-ADP1.* "$P/extras/firebat-u6c/"
else
    die "SSDT-ADP1 sources not found"
fi

# Metal plugin: upstream bundle shell + our NVMTLDriver binary built from src/nmplugin
if [ -z "$PLUGIN_BIN" ]; then
    mkdir -p "$TMP/plugin"
    xcrun clang -arch x86_64 -bundle -fobjc-arc -O1 -Wno-protocol -Wno-incomplete-implementation \
        -I"$VK_INCLUDE" -o "$TMP/plugin/NVMTLDriver" "$R/src/nmplugin/NVMTLDevice.m" \
        -framework CoreFoundation -framework Foundation -framework IOKit -framework IOSurface -framework Metal
    PLUGIN_BIN="$TMP/plugin/NVMTLDriver"
fi
[ -f "$PLUGIN_BIN" ] || die "plugin binary not found: $PLUGIN_BIN"
ditto "$UP/PhxGPU/NVMTLDriver.bundle" "$P/PhxGPU/NVMTLDriver.bundle"
cp "$PLUGIN_BIN" "$P/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
chmod 755 "$P/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
rm -f "$P"/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvdec_* "$P"/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvenc_*
rm -rf "$P/PhxGPU/NVMTLDriver.bundle/Contents/Resources/sass"
codesign --force --sign - "$P/PhxGPU/NVMTLDriver.bundle" >/dev/null 2>&1 || die "cannot sign NVMTLDriver.bundle"
codesign --verify --strict "$P/PhxGPU/NVMTLDriver.bundle" || die "NVMTLDriver.bundle signature verification failed"

# Mesa RADV (ours), Vulkan loader / ICD / conf (upstream release)
cp "$MESA_LIB" "$P/PhxGPU/nvmtl/libvulkan_radeon.dylib"
codesign --force --sign - "$P/PhxGPU/nvmtl/libvulkan_radeon.dylib" >/dev/null 2>&1 || die "cannot sign libvulkan_radeon.dylib"
codesign --verify --strict "$P/PhxGPU/nvmtl/libvulkan_radeon.dylib" || die "libvulkan_radeon.dylib signature verification failed"
LOADER=$(find "$UP/PhxGPU/nvmtl" -maxdepth 1 -type f -name 'libvulkan.1.*.dylib' | head -1)
[ -n "$LOADER" ] || die "Vulkan loader libvulkan.1.*.dylib not found in upstream release"
LOADER_NAME=$(basename "$LOADER")
cp "$LOADER" "$P/PhxGPU/nvmtl/$LOADER_NAME"
ln -s "$LOADER_NAME" "$P/PhxGPU/nvmtl/libvulkan.1.dylib"
ln -s libvulkan.1.dylib "$P/PhxGPU/nvmtl/libvulkan.dylib"
cp "$UP/PhxGPU/nvmtl/radeon_icd.json" "$P/PhxGPU/nvmtl/radeon_icd.json"
if [ -f "$UP/PhxGPU/nvmtl/nvrm610.conf" ]; then
    cp "$UP/PhxGPU/nvmtl/nvrm610.conf" "$P/PhxGPU/nvmtl/nvrm610.conf"
else
    printf 'NVMTL_WS_WAIT_INTERNAL=1\n' > "$P/PhxGPU/nvmtl/nvrm610.conf"
fi

# Boot-time scripts and tools from the repository, firmware from the upstream release
for f in phxboot.sh full.sh bringup5.sh kinst.sh; do
    install -m 755 "$R/tools/phxctl/$f" "$P/gpu/$f"
done
install -m 644 "$R/tools/phxctl/local.phxboot.plist" "$P/gpu/local.phxboot.plist"
xcrun clang -O2 -o "$P/gpu/phxctl/phxctl" "$R/tools/phxctl/phxctl.c" -framework IOKit -framework CoreFoundation
xcrun clang -O2 -o "$P/gpu/phxctl/mesboot" "$R/tools/phxctl/mesboot.c" -I"$R/tools/phxctl" -framework IOKit -framework CoreFoundation
chmod 755 "$P/gpu/phxctl/phxctl" "$P/gpu/phxctl/mesboot"
codesign --force --sign - "$P/gpu/phxctl/phxctl" >/dev/null 2>&1 || true
codesign --force --sign - "$P/gpu/phxctl/mesboot" >/dev/null 2>&1 || true
for f in $FW; do
    [ -f "$UP/gpu/fw/$f" ] || die "firmware missing in upstream release: gpu/fw/$f"
    cp "$UP/gpu/fw/$f" "$P/gpu/fw/$f"
done

# Installer, docs and licenses
install -m 755 "$R/install/install.sh" "$P/install.sh"
install -m 755 "$R/install/uninstall.sh" "$P/uninstall.sh"
cp "$R/docs/INSTALL.md" "$R/docs/INSTALL_RU.md" "$R/LICENSE" "$R/THIRD_PARTY_NOTICES.md" "$P/"
cp -R "$R/LICENSES" "$P/LICENSES"
find "$P" -name '.DS_Store' -delete 2>/dev/null || true

# Normalize archive permissions: installed system files must be readable by users and WindowServer.
find "$P" -type d -exec chmod 755 {} +
find "$P" -type f -exec chmod 644 {} +
chmod 755 "$P/install.sh" "$P/uninstall.sh" "$P"/gpu/*.sh "$P"/gpu/phxctl/phxctl "$P"/gpu/phxctl/mesboot
chmod 755 "$P/EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup"
chmod 755 "$P/Library/Extensions/PhxAccel.kext/Contents/MacOS/PhxAccel"
chmod 755 "$P"/PhxGPU/nvmtl/libvulkan*.dylib
chmod 755 "$P"/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver \
          "$P"/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/*.dylib \
          "$P"/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/air-runtime/*.dylib

cat > "$P/README.txt" <<'EOF'
nullarc-ng v0.1.0-alpha — AMD Radeon 780M driver stack for macOS Tahoe

This is the complete x86_64 package: PhxBringup.kext, PhxAccel.kext, NVMTLDriver.bundle,
Mesa RADV with patches 0001-0009, Vulkan loader, ICD manifest, nvrm610.conf, nine GPU
firmware files, bring-up scripts, phxctl/mesboot, OpenCore samples, licenses and installer.

  INSTALL.md / INSTALL_RU.md   how to install, check, update and remove it
  sudo ./install.sh --check    check the package and current system (changes nothing)
  sudo ./install.sh            install everything, including OpenCore and WindowServer on the GPU
  sudo ./install.sh --efi-esp diskXs1  pick the OpenCore EFI if several EFI partitions exist
  sudo ./uninstall.sh          remove system files and the OpenCore entry/kext (with backup;
                               keeps /Users/Shared/gpu/backup and other user files)

Back up your EFI folder first. Enable automatic login before the first reboot if the
installer arms WindowServer on the GPU (the GPU login window can be black).
If macOS asks to allow the kext: System Settings -> Privacy & Security, allow it, reboot.
If /Users/Shared/gpu/phxboot-off appears after a failed boot, run sudo ./install.sh again.

Warning: amfi=0x80 disables library validation system-wide; FairPlay video (Apple TV+,
Netflix in Safari) will not work and some apps that check signatures may refuse to run.
Lilu, VirtualSMC and AMFIPass are not bundled; install them from their upstream releases
(see EFI/OC/REQUIRED_KEXTS.md). System sleep / S4 hibernation and hardware VCN decode are
not working yet. This is experimental alpha software.

Parts derived from NullMoth's driver are licensed under PolyForm Noncommercial 1.0.0;
see LICENSE, LICENSES/ and THIRD_PARTY_NOTICES.md.
Required Notice: Copyright (c) 2026 NullMoth Systems (https://nullmothsystems.com)
EOF

COMMIT=$(git -C "$R" rev-parse HEAD 2>/dev/null || echo unknown)
DIRTY=$(git -C "$R" status --porcelain 2>/dev/null | wc -l | tr -d ' ' || echo '?')
MESA_REV=$(git -C "$R/../mesa-phoenix" log -1 --format='%h %s' 2>/dev/null || echo unknown)
MESA_BRANCH=$(git -C "$R/../mesa-phoenix" rev-parse --abbrev-ref HEAD 2>/dev/null || echo unknown)
UP_SHA=$(shasum -a 256 "$UPSTREAM_ZIP" | awk '{print $1}')
BR_UUID=$(xcrun dwarfdump --uuid "$P/EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup" 2>/dev/null | awk '{print $2}' | head -1 || true)
AC_UUID=$(xcrun dwarfdump --uuid "$P/Library/Extensions/PhxAccel.kext/Contents/MacOS/PhxAccel" 2>/dev/null | awk '{print $2}' | head -1 || true)
PLUGIN_SHA=$(shasum -a 256 "$P/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver" | awk '{print $1}')
MESA_SHA=$(shasum -a 256 "$P/PhxGPU/nvmtl/libvulkan_radeon.dylib" | awk '{print $1}')
LOADER_SHA=$(shasum -a 256 "$P/PhxGPU/nvmtl/$LOADER_NAME" | awk '{print $1}')
cat > "$P/BUILD.txt" <<EOF
nullarc-ng v0.1.0-alpha | AMD Radeon 780M | complete experimental x86_64 package
Built (UTC): $(date -u +%Y-%m-%dT%H:%M:%SZ)
Source: nullarc-ng commit $COMMIT (dirty files: $DIRTY)
PhxBringup: UUID ${BR_UUID:-unknown}
PhxAccel:   UUID ${AC_UUID:-unknown}
NVMTLDriver (built from src/nmplugin): sha256 $PLUGIN_SHA
libvulkan_radeon.dylib: sha256 $MESA_SHA
  from mesa-phoenix branch $MESA_BRANCH, commit $MESA_REV (patches 0001-0009 + PR lifetime/upload fixes)
Vulkan loader $LOADER_NAME: sha256 $LOADER_SHA (from upstream nullarc release)
Upstream release assets (air-runtime/translate, firmware, loader, ICD): sha256 $UP_SHA
phxctl/mesboot: built from tools/phxctl in this source tree, ad-hoc signed
Kexts, plugin and Mesa RADV are ad-hoc signed. Verify checksums with SHA256SUMS.
This package includes the full stack and installer; see INSTALL.md / INSTALL_RU.md.
Required Notice: Copyright (c) 2026 NullMoth Systems (https://nullmothsystems.com)
EOF

( cd "$P" && find . -type f ! -name SHA256SUMS | sed 's|^\./||' | LC_ALL=C sort | \
    while IFS= read -r f; do shasum -a 256 "$f"; done > SHA256SUMS )

OUT_ZIP="$OUT_DIR/nullarc-ng-780M-v0.1.0-alpha-x86_64.zip"
rm -f "$OUT_ZIP" "$OUT_ZIP.sha256"
( cd "$TMP" && ditto -c -k --sequesterRsrc --keepParent "$P" "$OUT_ZIP" )
( cd "$OUT_DIR" && shasum -a 256 "$(basename "$OUT_ZIP")" > "$(basename "$OUT_ZIP").sha256" )
chmod 644 "$OUT_ZIP" "$OUT_ZIP.sha256"

# quick offline sanity of the produced archive
mkdir -p "$TMP/verify"
unzip -q "$OUT_ZIP" -d "$TMP/verify"
V="$TMP/verify/nullarc-ng"
[ -x "$V/install.sh" ] || die "archive check: install.sh is not executable"
[ -x "$V/uninstall.sh" ] || die "archive check: uninstall.sh is not executable"
[ -L "$V/PhxGPU/nvmtl/libvulkan.dylib" ] || die "archive check: libvulkan.dylib symlink missing"
[ -f "$V/PhxGPU/nvmtl/libvulkan_radeon.dylib" ] || die "archive check: Mesa RADV missing"
[ "$(ls "$V"/gpu/fw/*.bin | wc -l | tr -d ' ')" = 9 ] || die "archive check: firmware count is not 9"
bash -n "$V/install.sh" || die "archive check: install.sh syntax error"
bash -n "$V/uninstall.sh" || die "archive check: uninstall.sh syntax error"
plutil -lint "$V/EFI/OC/Sample.plist" >/dev/null || die "archive check: Sample.plist invalid"
codesign --verify --strict "$V/EFI/OC/Kexts/PhxBringup.kext" || die "archive check: PhxBringup signature"
codesign --verify --strict "$V/Library/Extensions/PhxAccel.kext" || die "archive check: PhxAccel signature"
codesign --verify --strict "$V/PhxGPU/NVMTLDriver.bundle" || die "archive check: plugin signature"
codesign --verify --strict "$V/PhxGPU/nvmtl/libvulkan_radeon.dylib" || die "archive check: RADV signature"

ls -lh "$OUT_ZIP"
cat "$OUT_ZIP.sha256"
