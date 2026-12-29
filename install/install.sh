#!/bin/bash
# nullarc-ng installer for macOS Tahoe 26 on Radeon 780M/760M.
#
#   sudo ./install.sh                 install everything, including OpenCore and WindowServer on the GPU
#   sudo ./install.sh --apps-only     keep WindowServer on the firmware framebuffer (apps get Metal only)
#   sudo ./install.sh --no-efi        do not touch OpenCore (PhxBringup must already be configured there)
#   sudo ./install.sh --check         run the checks only, change nothing
#   sudo ./install.sh --windowserver  same as the default (kept for compatibility)
#   sudo ./install.sh --efi-esp diskXs1  choose the EFI partition when more than one has OpenCore
#
# The installer backs up OpenCore's config.plist and PhxBringup.kext under EFI/OC/Backups/nullarc-ng-<time>/,
# copies PhxBringup.kext into EFI/OC/Kexts, adds the Kernel -> Add entry, the required boot-args,
# csr-active-config 7F080000 and SecureBootModel Disabled. On macOS it installs the boot-time bring-up, the GPU
# firmware, PhxAccel.kext (into the Auxiliary kernel collection) and the Metal plugin with Mesa RADV.
set -euo pipefail

SRC=$(cd "$(dirname "$0")" && pwd)
G=/Users/Shared/gpu
H=/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU
L=/Library/GPUBundles
PB=/usr/libexec/PlistBuddy
PLUTIL=/usr/bin/plutil
GUID=7C436110-AB2A-4BBB-A880-FE41995C9F82
TS=$(date +%Y%m%d-%H%M%S)
EFI_ESP_OVERRIDE=""

FW="psp_13_0_4_toc.bin gc_11_0_1_pfp.bin gc_11_0_1_me.bin gc_11_0_1_mec.bin gc_11_0_1_mes_2.bin
    gc_11_0_1_mes1.bin gc_11_0_1_imu.bin gc_11_0_1_rlc.bin sdma_6_0_1.bin"

say()  { printf '%s\n' "$*"; }
ok()   { say "  ✓ $*"; }
warn() { say "  ! $*"; }
fail() { say "  ✗ $*"; FAILED=1; }
die()  { say "  ✗ $*"; exit 1; }

usage() {
    cat <<'EOF'
nullarc-ng installer

  sudo ./install.sh                 install everything, including OpenCore and WindowServer on the GPU
  sudo ./install.sh --apps-only     keep WindowServer on the firmware framebuffer (apps get Metal only)
  sudo ./install.sh --no-efi        do not touch OpenCore (PhxBringup must already be configured there)
  sudo ./install.sh --check         run the checks only, change nothing
  sudo ./install.sh --windowserver  same as the default (kept for compatibility)
  sudo ./install.sh --efi-esp diskXs1  choose the EFI partition when more than one has OpenCore

The installer finds every EFI partition with an OpenCore config.plist. If there is more than one, it stops
and asks for --efi-esp diskXs1 instead of guessing. Back up your EFI folder before the first install. The
installer keeps its own backup of config.plist and PhxBringup.kext in EFI/OC/Backups/nullarc-ng-<time>/.
EOF
}

pb_set_string() {
    local cfg=$1 path=$2 val=$3
    if "$PB" -c "Print $path" "$cfg" >/dev/null 2>&1; then
        "$PB" -c "Set $path $val" "$cfg" >/dev/null 2>&1
    else
        "$PB" -c "Add $path string $val" "$cfg" >/dev/null 2>&1
    fi
}

pb_set_bool() {
    local cfg=$1 path=$2 val=$3
    if "$PB" -c "Print $path" "$cfg" >/dev/null 2>&1; then
        "$PB" -c "Set $path $val" "$cfg" >/dev/null 2>&1
    else
        "$PB" -c "Add $path bool $val" "$cfg" >/dev/null 2>&1
    fi
}

ensure_dict() {
    local cfg=$1 path=$2 parent
    if "$PB" -c "Print $path" "$cfg" >/dev/null 2>&1; then return 0; fi
    if [ "$path" = ":" ]; then return 0; fi
    parent=${path%:*}
    if [ -z "$parent" ] || [ "$parent" = "$path" ]; then parent=":"; fi
    ensure_dict "$cfg" "$parent" || return 1
    "$PB" -c "Add $path dict" "$cfg" >/dev/null 2>&1
}

ensure_array() {
    local cfg=$1 path=$2 parent
    if "$PB" -c "Print $path" "$cfg" >/dev/null 2>&1; then return 0; fi
    parent=${path%:*}
    if [ -z "$parent" ] || [ "$parent" = "$path" ]; then parent=":"; fi
    ensure_dict "$cfg" "$parent" || return 1
    "$PB" -c "Add $path array" "$cfg" >/dev/null 2>&1
}

ensure_array_item() {
    local cfg=$1 path=$2 val=$3 i=0 cur
    ensure_array "$cfg" "$path" || return 1
    while "$PB" -c "Print $path:$i" "$cfg" >/dev/null 2>&1; do
        cur=$("$PB" -c "Print $path:$i" "$cfg" 2>/dev/null || true)
        if [ "$cur" = "$val" ]; then return 0; fi
        i=$((i + 1))
    done
    "$PB" -c "Add $path:$i string $val" "$cfg" >/dev/null 2>&1
}

config_kext_enabled() {
    local cfg=$1 name=$2 i=0 bpath en
    while "$PB" -c "Print :Kernel:Add:$i" "$cfg" >/dev/null 2>&1; do
        bpath=$("$PB" -c "Print :Kernel:Add:$i:BundlePath" "$cfg" 2>/dev/null || true)
        if [ "$bpath" = "$name" ]; then
            en=$("$PB" -c "Print :Kernel:Add:$i:Enabled" "$cfg" 2>/dev/null || true)
            if [ "$en" = "true" ]; then return 0; fi
        fi
        i=$((i + 1))
    done
    return 1
}

patch_oc_config() {
    local cfg=$1 found="" i=0 bpath oldargs newargs tok val
    "$PLUTIL" -lint "$cfg" >/dev/null 2>&1 || return 1

    if ! "$PB" -c "Print :Kernel:Add" "$cfg" >/dev/null 2>&1; then
        ensure_dict "$cfg" ":Kernel" || return 1
        "$PB" -c "Add :Kernel:Add array" "$cfg" >/dev/null 2>&1 || return 1
    fi
    while "$PB" -c "Print :Kernel:Add:$i" "$cfg" >/dev/null 2>&1; do
        bpath=$("$PB" -c "Print :Kernel:Add:$i:BundlePath" "$cfg" 2>/dev/null || true)
        if [ "$bpath" = "PhxBringup.kext" ]; then found=$i; break; fi
        i=$((i + 1))
    done
    if [ -z "$found" ]; then
        found=$i
        "$PB" -c "Add :Kernel:Add:$found dict" "$cfg" >/dev/null 2>&1 || return 1
    fi
    pb_set_string "$cfg" ":Kernel:Add:$found:BundlePath" "PhxBringup.kext" || return 1
    pb_set_string "$cfg" ":Kernel:Add:$found:Arch" "x86_64" || return 1
    pb_set_string "$cfg" ":Kernel:Add:$found:Comment" "nullarc-ng AMD Radeon 780M bring-up" || return 1
    pb_set_bool   "$cfg" ":Kernel:Add:$found:Enabled" true || return 1
    pb_set_string "$cfg" ":Kernel:Add:$found:ExecutablePath" "Contents/MacOS/PhxBringup" || return 1
    pb_set_string "$cfg" ":Kernel:Add:$found:PlistPath" "Contents/Info.plist" || return 1
    pb_set_string "$cfg" ":Kernel:Add:$found:MinKernel" "25.0.0" || return 1
    pb_set_string "$cfg" ":Kernel:Add:$found:MaxKernel" "25.99.99" || return 1

    ensure_dict "$cfg" ":NVRAM" || return 1
    ensure_dict "$cfg" ":NVRAM:Add" || return 1
    ensure_dict "$cfg" ":NVRAM:Add:$GUID" || return 1
    oldargs=$("$PB" -c "Print :NVRAM:Add:$GUID:boot-args" "$cfg" 2>/dev/null || true)
    newargs=$oldargs
    for tok in amfi=0x80 amfi_get_out_of_my_way=0x1 -amfipassbeta phxdebug=1; do
        case " $newargs " in
            *" $tok "*) ;;
            *) if [ -n "$newargs" ]; then newargs="$newargs $tok"; else newargs="$tok"; fi ;;
        esac
    done
    "$PLUTIL" -replace "NVRAM.Add.$GUID.boot-args" -string "$newargs" "$cfg" >/dev/null 2>&1 || return 1
    # 7f 08 00 00 = 7F080000, base64 for plutil -data
    "$PLUTIL" -replace "NVRAM.Add.$GUID.csr-active-config" -data fwgAAA== "$cfg" >/dev/null 2>&1 || return 1

    ensure_dict "$cfg" ":NVRAM:Delete" || return 1
    ensure_array "$cfg" ":NVRAM:Delete:$GUID" || return 1
    ensure_array_item "$cfg" ":NVRAM:Delete:$GUID" "boot-args" || return 1
    ensure_array_item "$cfg" ":NVRAM:Delete:$GUID" "csr-active-config" || return 1

    "$PLUTIL" -replace "Misc.Security.SecureBootModel" -string "Disabled" "$cfg" >/dev/null 2>&1 || return 1
    "$PLUTIL" -lint "$cfg" >/dev/null 2>&1 || return 1
    return 0
}

list_efi_candidates() {
    if [ -n "$EFI_ESP_OVERRIDE" ]; then
        printf '%s\n' "$EFI_ESP_OVERRIDE"
        return
    fi
    {
        diskutil list 2>/dev/null | awk '$2 == "EFI" {print $NF}'
        local root_dev store
        root_dev=$(diskutil info / 2>/dev/null | awk -F': *' '/Part of Whole/ {print $2}' | head -1 || true)
        if [ -n "$root_dev" ]; then
            store=$(diskutil apfs list "$root_dev" 2>/dev/null | grep -m1 'Physical Store' | grep -oE 'disk[0-9]+s[0-9]+' | head -1 || true)
            if [ -n "$store" ]; then printf '%s\n' "${store%s*}s1"; fi
        fi
    } | awk 'NF && !seen[$0]++'
}

find_efi() {
    local esp mount was_mounted count=0 chosen_esp="" chosen_mount=""
    EFI_VOL=""; EFI_ESP=""; EFI_MATCHES=""
    for esp in $(list_efi_candidates); do
        mount=$(diskutil info "$esp" 2>/dev/null | awk -F': *' '/Mount Point/ {print $2}' | head -1 || true)
        was_mounted=0
        if [ -z "$mount" ]; then
            diskutil mount "$esp" >/dev/null 2>&1 || continue
            was_mounted=1
            EFI_MOUNTED_LIST="$EFI_MOUNTED_LIST $esp"
            mount=$(diskutil info "$esp" 2>/dev/null | awk -F': *' '/Mount Point/ {print $2}' | head -1 || true)
        fi
        if [ -n "$mount" ] && [ -f "$mount/EFI/OC/config.plist" ]; then
            count=$((count + 1))
            EFI_MATCHES="$EFI_MATCHES
    $esp at $mount"
            chosen_esp=$esp; chosen_mount=$mount
        elif [ "$was_mounted" = 1 ]; then
            diskutil unmount "$esp" >/dev/null 2>&1 || true
        fi
    done
    if [ "$count" = 1 ]; then
        EFI_ESP=$chosen_esp; EFI_VOL=$chosen_mount
        return 0
    elif [ "$count" -gt 1 ]; then
        return 2
    fi
    return 1
}

cleanup() {
    local esp
    for esp in ${EFI_MOUNTED_LIST:-}; do
        sync
        diskutil unmount "$esp" >/dev/null 2>&1 || true
    done
}

if [ "${NULLARC_INSTALL_LIBONLY:-0}" = 1 ]; then
    return 0 2>/dev/null || exit 0
fi

WS=1; CHECK=0; EFI_MODE=auto
while [ "$#" -gt 0 ]; do
    case "$1" in
        --windowserver) WS=1; shift ;;
        --apps-only)    WS=0; shift ;;
        --no-efi)       EFI_MODE=none; shift ;;
        --check)        CHECK=1; shift ;;
        --efi-esp)
            [ "$#" -ge 2 ] || die "--efi-esp needs a device such as disk0s1"
            EFI_ESP_OVERRIDE=${2#/dev/}; shift 2 ;;
        -h|--help)      usage; exit 0 ;;
        *) echo "unknown option $1 (see --help)"; exit 2 ;;
    esac
done

FAILED=0
EFI_VOL=""; EFI_ESP=""; EFI_MATCHES=""; EFI_MOUNTED_LIST=""; CFG=""; EFI_BACKUP=""
trap cleanup EXIT

say "== checks"
[ "$(id -u)" = 0 ] || die "run it with sudo"

ver=$(sw_vers -productVersion)
case "$ver" in
    26.*) ok "macOS $ver" ;;
    *) fail "macOS $ver: nullarc-ng is built for macOS Tahoe 26" ;;
esac

IOR=$(ioreg -l -w0)
build=$(printf '%s\n' "$IOR" | grep -m1 '"phx-build"' | grep -oE '[0-9]+$' || true)
if [ -n "$build" ]; then
    say "  ✓ PhxBringup attached and started (build $build)"
else
    if [ "${EFI_MODE:-}" = auto ]; then
        say "  ! PhxBringup is not loaded yet (will be installed into EFI; it loads after reboot)"
    else
        fail "PhxBringup has no attached service (phx-build is absent)"
    fi
    LOADED=$(kmutil showloaded 2>/dev/null || true)
    if printf '%s\n' "$LOADED" | grep -q 'org.drip.PhxBringup'; then
        say "    The binary is loaded, but no attached service started on the GPU."
    else
        say "    Check EFI/OC/Kexts/PhxBringup.kext and OpenCore Kernel -> Add, then reboot."
    fi
    say "    OpenCore injection Success confirms binary inclusion, not PCI attachment."
    say "    Inspect the GPU PCI/subsystem IDs, kext IOPCIMatch and Console kernel PhxBringup messages."
fi

for f in EFI/OC/Kexts/PhxBringup.kext Library/Extensions/PhxAccel.kext \
         PhxGPU/NVMTLDriver.bundle PhxGPU/nvmtl/libvulkan_radeon.dylib \
         PhxGPU/nvmtl/libvulkan.1.dylib PhxGPU/nvmtl/radeon_icd.json PhxGPU/nvmtl/nvrm610.conf \
         gpu/phxboot.sh gpu/full.sh gpu/bringup5.sh gpu/kinst.sh gpu/local.phxboot.plist \
         gpu/phxctl/phxctl gpu/phxctl/mesboot; do
    [ -e "$SRC/$f" ] || fail "package file $f is missing"
done
for f in $FW; do
    [ -f "$SRC/gpu/fw/$f" ] || fail "package firmware gpu/fw/$f is missing"
done
for f in EFI/OC/Kexts/PhxBringup.kext Library/Extensions/PhxAccel.kext PhxGPU/NVMTLDriver.bundle; do
    [ -e "$SRC/$f" ] || continue
    if codesign --verify --strict "$SRC/$f" >/dev/null 2>&1; then
        ok "signature: $f"
    else
        fail "signature check failed: $f (package is damaged or incomplete)"
    fi
done
if [ -e "$SRC/PhxGPU/nvmtl/libvulkan_radeon.dylib" ]; then
    if codesign --verify --strict "$SRC/PhxGPU/nvmtl/libvulkan_radeon.dylib" >/dev/null 2>&1; then
        ok "signature: PhxGPU/nvmtl/libvulkan_radeon.dylib"
    else
        fail "signature check failed: PhxGPU/nvmtl/libvulkan_radeon.dylib"
    fi
fi

if [ "$EFI_MODE" = auto ]; then
    EFI_RC=0
    find_efi || EFI_RC=$?
    if [ "$EFI_RC" = 0 ]; then
        CFG="$EFI_VOL/EFI/OC/config.plist"
        ok "OpenCore EFI on $EFI_ESP at $EFI_VOL"
    elif [ "$EFI_RC" = 2 ]; then
        fail "several OpenCore EFI partitions found:$EFI_MATCHES"
        warn "choose one with --efi-esp diskXs1 (or --no-efi to skip OpenCore)"
    else
        if [ -n "$EFI_ESP_OVERRIDE" ]; then
            fail "no EFI/OC/config.plist on $EFI_ESP_OVERRIDE"
        else
            fail "no OpenCore EFI with EFI/OC/config.plist was found on any EFI partition"
        fi
    fi
fi

args=$(nvram boot-args 2>/dev/null | cut -f2- || true)
for a in amfi=0x80 amfi_get_out_of_my_way=0x1 -amfipassbeta phxdebug=1; do
    case " $args " in
        *" $a "*) ok "boot-arg $a" ;;
        *) if [ "$EFI_MODE" = auto ]; then warn "boot-arg $a is missing (will add it to OpenCore)"; else fail "boot-arg $a is missing (add it in OpenCore NVRAM -> boot-args)"; fi ;;
    esac
done

sip=$(csrutil status 2>&1 || true)
if printf '%s\n' "$sip" | grep -q "status: enabled"; then
    if [ "$EFI_MODE" = auto ]; then warn "System Integrity Protection is on (will set csr-active-config 7F080000 in OpenCore)"; else fail "System Integrity Protection is on (OpenCore csr-active-config 7F080000 is required)"; fi
else
    ok "System Integrity Protection is not fully enabled"
fi

if printf '%s\n' "$IOR" | grep -qE '"compatible" = <[^>]*"pci1002,(15bf|15c8|1900|164e)"'; then
    ok "Radeon 780M/760M/740M found"
else
    fail "no Radeon 780M/760M/740M (PCI 1002:15bf/15c8/1900/164e) found: this package supports only RDNA3 Phoenix/Hawk Point"
fi

if [ -n "$CFG" ]; then
    for k in Lilu.kext VirtualSMC.kext AMFIPass.kext; do
        if config_kext_enabled "$CFG" "$k"; then
            ok "OpenCore has $k enabled"
        else
            warn "OpenCore has no enabled $k: install the required kexts (see EFI/OC/REQUIRED_KEXTS.md)"
        fi
    done
fi

if [ "$FAILED" = 1 ]; then
    say "Fix the items marked ✗ and run it again."
    exit 1
fi
if [ "$CHECK" = 1 ]; then
    say "All checks passed; nothing was changed (--check)."
    exit 0
fi

if [ "$EFI_MODE" = auto ]; then
    say "== OpenCore EFI -> $EFI_VOL"
    EFI_BACKUP="$EFI_VOL/EFI/OC/Backups/nullarc-ng-$TS"
    OLD_KEXT="$EFI_VOL/EFI/OC/Kexts/PhxBringup.kext"
    STAGE="$EFI_VOL/EFI/OC/Kexts/.PhxBringup.kext.new"
    HAD_KEXT=0
    mkdir -p "$EFI_BACKUP" "$EFI_VOL/EFI/OC/Kexts" || die "cannot write to the EFI partition"
    cp -p "$CFG" "$EFI_BACKUP/config.plist" || die "cannot back up config.plist"
    if [ -d "$OLD_KEXT" ]; then
        ditto "$OLD_KEXT" "$EFI_BACKUP/PhxBringup.kext" || die "cannot back up the existing PhxBringup.kext; EFI untouched"
        HAD_KEXT=1
    fi
    rm -rf "$STAGE"
    ditto "$SRC/EFI/OC/Kexts/PhxBringup.kext" "$STAGE" || die "cannot stage PhxBringup.kext"
    restore_efi() {
        cp -p "$EFI_BACKUP/config.plist" "$CFG" >/dev/null 2>&1 || true
        rm -rf "$OLD_KEXT" "$STAGE" >/dev/null 2>&1 || true
        if [ "$HAD_KEXT" = 1 ] && [ -d "$EFI_BACKUP/PhxBringup.kext" ]; then
            ditto "$EFI_BACKUP/PhxBringup.kext" "$OLD_KEXT" >/dev/null 2>&1 || true
        fi
    }
    if ! patch_oc_config "$CFG"; then
        restore_efi
        die "OpenCore config.plist update failed; original config and kext restored (backup: $EFI_BACKUP)"
    fi
    if ! rm -rf "$OLD_KEXT" || ! mv "$STAGE" "$OLD_KEXT"; then
        restore_efi
        die "cannot install PhxBringup.kext into EFI; original config and kext restored (backup: $EFI_BACKUP)"
    fi
    ok "PhxBringup.kext copied to EFI/OC/Kexts"
    ok "Kernel -> Add entry, boot-args, csr-active-config and SecureBootModel patched"
    say "    backup: $EFI_BACKUP"
    SYNC_ARGS=$("$PB" -c "Print :NVRAM:Add:$GUID:boot-args" "$CFG" 2>/dev/null || true)
    say "    boot-args: $SYNC_ARGS"
fi

say "== GPU bring-up -> $G"
mkdir -p "$G/phxctl" "$G/fw" "$G/backup"
for f in phxboot.sh full.sh bringup5.sh kinst.sh; do
    install -m 755 "$SRC/gpu/$f" "$G/$f"
done
install -m 755 "$SRC/gpu/phxctl/phxctl" "$SRC/gpu/phxctl/mesboot" "$G/phxctl/"
install -m 644 "$SRC"/gpu/fw/*.bin "$G/fw/"
chown -R root:wheel "$G"
rm -f "$G/phxboot-off" /var/db/phxboot.pending
ok "scripts, tools and firmware installed"

say "== PhxAccel.kext -> Auxiliary kernel collection"
if [ -d /Library/Extensions/PhxAccel.kext ]; then
    ditto /Library/Extensions/PhxAccel.kext "$G/backup/PhxAccel.kext.$TS" >/dev/null 2>&1 || true
fi
rm -rf /Library/Extensions/PhxAccel.kext
ditto "$SRC/Library/Extensions/PhxAccel.kext" /Library/Extensions/PhxAccel.kext
chown -R root:wheel /Library/Extensions/PhxAccel.kext
chmod -R go+rX /Library/Extensions/PhxAccel.kext
chmod -R go-w /Library/Extensions/PhxAccel.kext
BK="$G/backup" "$G/kinst.sh"

say "== Metal plugin -> $H"
mkdir -p "$H"
for n in NVMTLDriver.bundle nvmtl; do
    rm -rf "$H/.$n.new"
    ditto "$SRC/PhxGPU/$n" "$H/.$n.new"
    if [ "$n" = nvmtl ]; then
        for c in aircache spvcache; do
            if [ -d "$H/nvmtl/$c" ]; then mv "$H/nvmtl/$c" "$H/.$n.new/"; fi
        done
    fi
    if [ -e "$H/$n" ]; then mv "$H/$n" "$H/.$n.old.$TS"; fi
    mv "$H/.$n.new" "$H/$n"
    rm -rf "$H/.$n.old.$TS"
done
chown -R root:wheel "$H"
chmod -R go+rX "$H"
chmod -R go-w "$H"
codesign --force --sign - "$H/NVMTLDriver.bundle" >/dev/null 2>&1 || die "cannot sign NVMTLDriver.bundle"
codesign --verify --strict "$H/NVMTLDriver.bundle" || die "plugin signature verification failed"
if ! codesign --verify --strict "$H/nvmtl/libvulkan_radeon.dylib" >/dev/null 2>&1; then
    codesign --force --sign - "$H/nvmtl/libvulkan_radeon.dylib" >/dev/null 2>&1 || die "cannot sign libvulkan_radeon.dylib"
fi
ok "plugin and Mesa RADV installed and signed"

mkdir -p "$L"
for n in NVMTLDriver.bundle nvmtl; do
    if [ -e "$L/$n" ] && [ ! -L "$L/$n" ]; then
        mkdir -p "/Library/GPUBundles-backup/$TS"
        mv "$L/$n" "/Library/GPUBundles-backup/$TS/"
    fi
    ln -sfn "$H/$n" "$L/$n"
done
printf '# phxboot: Metal for the built-in test tools only\n' > "$L/nvmtl-allow.txt"
chmod 644 "$L/nvmtl-allow.txt"

say "== LaunchDaemon local.phxboot"
install -m 644 -o root -g wheel "$SRC/gpu/local.phxboot.plist" /Library/LaunchDaemons/local.phxboot.plist
launchctl enable system/local.phxboot >/dev/null 2>&1 || warn "could not enable launchd service now; it will load on the next boot"

ARMED=0
if [ "$WS" = 1 ]; then
    say "== WindowServer on the GPU"
    if out=$(nvram phxfb-boot=1 2>&1); then
        nvram IONVRAM-FORCESYNCNOW-PROPERTY=phxfb >/dev/null 2>&1 || true
        armed_val=$(nvram phxfb-boot 2>/dev/null || true)
        case "$armed_val" in *1*) ARMED=1 ;; esac
    else
        warn "could not arm NVRAM phxfb-boot: $out"
    fi
    if [ "$ARMED" = 1 ]; then
        touch "$G/phxboot-m2"
        ok "WindowServer will composite on the 780M; NVRAM phxfb-boot armed"
    else
        rm -f "$G/phxboot-m2"
        warn "NVRAM phxfb-boot is not armed; after the next reboot (with SIP relaxed) run: sudo ./install.sh"
    fi
else
    rm -f "$G/phxboot-m2"
    nvram -d phxfb-boot >/dev/null 2>&1 || true
    nvram IONVRAM-FORCESYNCNOW-PROPERTY=phxfb >/dev/null 2>&1 || true
    ok "WindowServer stays on the firmware framebuffer (--apps-only)"
fi

if [ "$WS" = 1 ] && [ "$ARMED" = 1 ]; then
    al=$(defaults read /Library/Preferences/com.apple.loginwindow autoLoginUser 2>/dev/null || true)
    if [ -n "$al" ]; then
        ok "Automatic login is enabled ($al)"
    else
        warn "Automatic login is off: enable it in System Settings -> Users & Groups before rebooting, otherwise the GPU login window may be black"
    fi
fi

sync
say ""
if [ "$WS" = 1 ] && [ "$ARMED" = 1 ]; then
    say "Installed. Next steps:"
    say "  1. If automatic login is off, enable it now (System Settings -> Users & Groups)."
    say "  2. Reboot and wait up to two minutes for the GPU bring-up."
    say "  3. If macOS asks to allow the system extension/kext: open System Settings -> Privacy & Security, allow it,"
    say "     reboot again. If /Users/Shared/gpu/phxboot-off exists, run this installer once more."
    say "  4. Verify: /var/log/phxboot.log ends with \"done\"; sysctl debug.phxfb_published debug.phxfb_latched grow while the screen changes."
else
    say "Installed. Reboot now; /var/log/phxboot.log should end with \"done\" once the GPU is up."
fi
if [ "$EFI_MODE" = auto ]; then
    say "OpenCore backup: $EFI_BACKUP"
fi
if [ "$EFI_MODE" = none ]; then
    say "EFI was not touched (--no-efi)."
fi
say "Details: INSTALL.md / INSTALL_RU.md. Uninstall: sudo ./uninstall.sh"
