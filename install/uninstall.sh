#!/bin/bash
# nullarc-ng uninstaller. Run with sudo from the unpacked package or repository:
#
#   sudo ./uninstall.sh              remove system files and the PhxBringup entry/kext from OpenCore
#   sudo ./uninstall.sh --keep-efi   keep the OpenCore entry and kext (remove them by hand later)
#
# It removes what install.sh put on the system volume and the Data volume, and — unless --keep-efi is given —
# PhxBringup.kext and its Kernel -> Add entry from the OpenCore EFI (config.plist and kext are backed up under
# EFI/OC/Backups/nullarc-ng-uninstall-<time>/). Boot-args, csr-active-config and SecureBootModel are left as they are.
# Reboot afterwards.
set -uo pipefail

G=/Users/Shared/gpu
H=/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU
L=/Library/GPUBundles
PB=/usr/libexec/PlistBuddy
TS=$(date +%Y%m%d-%H%M%S)
GUID=7C436110-AB2A-4BBB-A880-FE41995C9F82

say() { printf '%s\n' "$*"; }

KEEP_EFI=0
for a in "$@"; do
    case "$a" in
        --keep-efi) KEEP_EFI=1 ;;
        -h|--help) sed -n '2,12p' "$0"; exit 0 ;;
        *) echo "unknown option $a (see --help)"; exit 2 ;;
    esac
done

[ "$(id -u)" = 0 ] || { echo "run it with sudo"; exit 1; }

EFI_VOL=""; EFI_ESP=""; EFI_MOUNTED_BY_US=0

find_efi() {
    local root_dev store esp mount
    root_dev=$(diskutil info / 2>/dev/null | awk -F': *' '/Part of Whole/ {print $2}' | head -1 || true)
    [ -n "$root_dev" ] || return 1
    store=$(diskutil apfs list "$root_dev" 2>/dev/null | grep -m1 'Physical Store' | grep -oE 'disk[0-9]+s[0-9]+' | head -1 || true)
    [ -n "$store" ] || return 1
    esp="${store%s*}s1"
    EFI_ESP="$esp"
    mount=$(diskutil info "$esp" 2>/dev/null | awk -F': *' '/Mount Point/ {print $2}' | head -1 || true)
    if [ -z "$mount" ]; then
        diskutil mount "$esp" >/dev/null 2>&1 || return 1
        EFI_MOUNTED_BY_US=1
        mount=$(diskutil info "$esp" 2>/dev/null | awk -F': *' '/Mount Point/ {print $2}' | head -1 || true)
    fi
    [ -n "$mount" ] || return 1
    [ -f "$mount/EFI/OC/config.plist" ] || return 1
    EFI_VOL="$mount"
    return 0
}

cleanup() {
    if [ "$EFI_MOUNTED_BY_US" = 1 ] && [ -n "$EFI_ESP" ]; then
        sync
        diskutil unmount "$EFI_ESP" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

say "== boot-time bring-up"
rm -f /Library/LaunchDaemons/local.phxboot.plist /var/db/phxboot.pending
nvram -d phxfb-boot >/dev/null 2>&1 || true
nvram IONVRAM-FORCESYNCNOW-PROPERTY=phxfb >/dev/null 2>&1 || true

say "== Metal plugin"
for n in NVMTLDriver.bundle nvmtl; do
    [ -L "$L/$n" ] && rm -f "$L/$n"
done
rm -f "$L/nvmtl-allow.txt"
rm -rf "$H"

say "== PhxAccel.kext"
rm -rf /Library/Extensions/PhxAccel.kext
if [ -x "$G/kinst.sh" ]; then
    if ! BK=/var/tmp "$G/kinst.sh"; then
        say "  ✗ could not rebuild the Auxiliary kernel collection: keeping the working collection, $G and OpenCore untouched"
        exit 1
    fi
else
    rm -f /Library/KernelCollections/AuxiliaryKernelExtensions.kc
    say "  removed the Auxiliary kernel collection"
fi

rm -rf "$G"
say "  removed $G"

if [ "$KEEP_EFI" = 1 ]; then
    say ""
    say "System files removed. EFI was not touched (--keep-efi)."
    say "Remove EFI/OC/Kexts/PhxBringup.kext and its Kernel -> Add entry manually, then reboot."
    exit 0
fi

say "== OpenCore EFI"
if find_efi; then
    CFG="$EFI_VOL/EFI/OC/config.plist"
    OLD_KEXT="$EFI_VOL/EFI/OC/Kexts/PhxBringup.kext"
    BK="$EFI_VOL/EFI/OC/Backups/nullarc-ng-uninstall-$TS"
    mkdir -p "$BK"
    if ! cp -p "$CFG" "$BK/config.plist"; then
        say "  ✗ cannot back up config.plist: EFI left untouched"
        exit 1
    fi
    if [ -d "$OLD_KEXT" ]; then
        if ! ditto "$OLD_KEXT" "$BK/PhxBringup.kext" >/dev/null 2>&1; then
            say "  ✗ cannot back up PhxBringup.kext: EFI left untouched"
            exit 1
        fi
    fi

    removed=0
    while :; do
        idx=""; i=0
        while "$PB" -c "Print :Kernel:Add:$i" "$CFG" >/dev/null 2>&1; do
            bpath=$("$PB" -c "Print :Kernel:Add:$i:BundlePath" "$CFG" 2>/dev/null || true)
            if [ "$bpath" = "PhxBringup.kext" ]; then idx=$i; fi
            i=$((i + 1))
        done
        [ -n "$idx" ] || break
        if "$PB" -c "Delete :Kernel:Add:$idx" "$CFG" >/dev/null 2>&1; then
            removed=$((removed + 1))
        else
            break
        fi
    done

    if plutil -lint "$CFG" >/dev/null 2>&1; then
        rm -rf "$OLD_KEXT"
        say "  removed PhxBringup Kernel -> Add entr$([ "$removed" = 1 ] && echo y || echo ies) and EFI/OC/Kexts/PhxBringup.kext"
        say "  backup: $BK"
    else
        cp -p "$BK/config.plist" "$CFG"
        say "  config.plist validation failed: restored the backup and left PhxBringup.kext in place"
    fi
    say "  boot-args, csr-active-config and SecureBootModel were left unchanged; edit them in OpenCore if you want them gone"
else
    say "  OpenCore EFI was not found; remove EFI/OC/Kexts/PhxBringup.kext and its Kernel -> Add entry manually"
fi

say ""
say "Removed. Reboot now."
