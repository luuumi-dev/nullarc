#!/bin/bash
# nullarc-ng uninstaller. Run with sudo from the unpacked package or repository:
#
#   sudo ./uninstall.sh                    remove system files and the PhxBringup entry/kext from OpenCore
#   sudo ./uninstall.sh --keep-efi         keep the OpenCore entry and kext (remove them by hand later)
#   sudo ./uninstall.sh --efi-esp diskXs1  choose the EFI partition when more than one has OpenCore
#
# It removes what install.sh put on the system volume and the Data volume, and — unless --keep-efi is given —
# PhxBringup.kext and its Kernel -> Add entry from the OpenCore EFI (config.plist and kext are backed up under
# EFI/OC/Backups/nullarc-ng-uninstall-<time>/). Boot-args, csr-active-config and SecureBootModel are left as they are.
# /Users/Shared/gpu/backup and any other user files in /Users/Shared/gpu are kept. Reboot afterwards.
set -uo pipefail

G=/Users/Shared/gpu
H=/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU
L=/Library/GPUBundles
KC=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
PB=/usr/libexec/PlistBuddy
TS=$(date +%Y%m%d-%H%M%S)

FW="psp_13_0_4_toc.bin gc_11_0_1_pfp.bin gc_11_0_1_me.bin gc_11_0_1_mec.bin gc_11_0_1_mes_2.bin
    gc_11_0_1_mes1.bin gc_11_0_1_imu.bin gc_11_0_1_rlc.bin sdma_6_0_1.bin"

say() { printf '%s\n' "$*"; }

usage() {
    cat <<'EOF'
nullarc-ng uninstaller

  sudo ./uninstall.sh                    remove system files and the PhxBringup entry/kext from OpenCore
  sudo ./uninstall.sh --keep-efi         keep the OpenCore entry and kext (remove them by hand later)
  sudo ./uninstall.sh --efi-esp diskXs1  choose the EFI partition when more than one has OpenCore

EFI/OC/Backups/nullarc-ng-uninstall-<time>/ keeps a copy of config.plist and PhxBringup.kext.
/Users/Shared/gpu/backup and other user files in /Users/Shared/gpu are kept. Reboot afterwards.
EOF
}

KEEP_EFI=0
EFI_ESP_OVERRIDE=""
while [ "$#" -gt 0 ]; do
    case "$1" in
        --keep-efi) KEEP_EFI=1; shift ;;
        --efi-esp)
            [ "$#" -ge 2 ] || { echo "--efi-esp needs a device such as disk0s1"; exit 2; }
            EFI_ESP_OVERRIDE=${2#/dev/}; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "unknown option $1 (see --help)"; exit 2 ;;
    esac
done

[ "$(id -u)" = 0 ] || { echo "run it with sudo"; exit 1; }

EFI_VOL=""; EFI_ESP=""; EFI_MATCHES=""; EFI_MOUNTED_LIST=""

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
    for esp in $EFI_MOUNTED_LIST; do
        sync
        diskutil unmount "$esp" >/dev/null 2>&1 || true
    done
}
trap cleanup EXIT

# Safe fallback when /Users/Shared/gpu/kinst.sh is gone: never drop the whole Aux KC; build a candidate,
# make sure every existing bundle except PhxAccel is still present, back up the old one and only then publish.
rebuild_aux_kc_without_kinst() {
    local kc=$1 new="$1.phx-uninstall-new" log=/tmp/phx-uninstall-kmutil.log
    local hda=/Library/Extensions/AppleHDA.kext
    local b id missing="" old_ids new_ids
    local extra=()
    if [ -d "$hda" ]; then
        for b in "$hda" "$hda/Contents/PlugIns/IOHDAFamily.kext" "$hda/Contents/PlugIns/AppleHDAController.kext" \
                 "$hda/Contents/PlugIns/DspFuncLib.kext" "$hda/Contents/PlugIns/AppleHDAHardwareConfigDriver.kext" \
                 "$hda/Contents/PlugIns/AppleMikeyDriver.kext"; do
            extra+=(--bundle-path "$b")
        done
    fi
    rm -f "$new"
    if ! kmutil create -n aux --volume-root / --allow-missing-kdk --kernel /System/Library/Kernels/kernel \
        -B /System/Library/KernelCollections/BootKernelExtensions.kc \
        -S /System/Library/KernelCollections/SystemKernelExtensions.kc \
        --repository /Library/Extensions --repository /Library/Apple/System/Library/Extensions \
        ${extra[@]+"${extra[@]}"} -A "$new" -z >"$log" 2>&1; then
        rm -f "$new"
        say "  ✗ kmutil create failed (see $log); keeping the existing Auxiliary kernel collection"
        return 1
    fi
    if ! old_ids=$(kmutil inspect -a x86_64 -A "$kc" 2>/dev/null | awk '$1 ~ /^[A-Za-z0-9_.-]+$/ && $3 ~ /^\// {print $1}' | sort -u); then
        rm -f "$new"
        say "  ✗ cannot inspect the existing Auxiliary kernel collection; keeping it"
        return 1
    fi
    if ! new_ids=$(kmutil inspect -a x86_64 -A "$new" 2>/dev/null | awk '$1 ~ /^[A-Za-z0-9_.-]+$/ && $3 ~ /^\// {print $1}' | sort -u); then
        rm -f "$new"
        say "  ✗ cannot inspect the rebuilt Auxiliary kernel collection; keeping the existing one"
        return 1
    fi
    if printf '%s\n' "$new_ids" | grep -Fqx 'com.luuumi.PhxAccel'; then
        rm -f "$new"
        say "  ✗ rebuilt Auxiliary kernel collection still contains com.luuumi.PhxAccel; keeping the existing one"
        return 1
    fi
    for id in $old_ids; do
        [ "$id" = "com.luuumi.PhxAccel" ] && continue
        if ! printf '%s\n' "$new_ids" | grep -Fqx "$id"; then
            missing=$id
            break
        fi
    done
    if [ -n "$missing" ]; then
        rm -f "$new"
        say "  ✗ rebuilt Auxiliary kernel collection would lose $missing; keeping the existing one"
        return 1
    fi
    mkdir -p "$G/backup" || { rm -f "$new"; say "  ✗ cannot create $G/backup; keeping the existing Auxiliary kernel collection"; return 1; }
    if ! cp -p "$kc" "$G/backup/aux.kc.uninstall-$TS"; then
        rm -f "$new"
        say "  ✗ cannot back up the Auxiliary kernel collection; keeping the existing one"
        return 1
    fi
    if ! mv -f "$new" "$kc"; then
        rm -f "$new"
        say "  ✗ cannot publish the rebuilt Auxiliary kernel collection; keeping the existing one"
        return 1
    fi
    say "  rebuilt Auxiliary kernel collection without PhxAccel (backup: $G/backup/aux.kc.uninstall-$TS)"
    return 0
}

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
if [ -f "$KC" ]; then
    if [ -x "$G/kinst.sh" ]; then
        if ! BK="$G/backup" "$G/kinst.sh"; then
            say "  ✗ could not rebuild the Auxiliary kernel collection: keeping the working collection, $G and OpenCore untouched"
            exit 1
        fi
    else
        if ! rebuild_aux_kc_without_kinst "$KC"; then
            say "  ✗ Auxiliary kernel collection was left intact: remove PhxAccel from it manually or reinstall and run the uninstaller again"
            exit 1
        fi
    fi
else
    say "  no Auxiliary kernel collection found; nothing to rebuild"
fi

say "== /Users/Shared/gpu"
if [ -d "$G" ]; then
    for f in phxboot.sh full.sh bringup5.sh kinst.sh; do rm -f "$G/$f"; done
    rm -f "$G/profile" "$G/mode" "$G/mode-effective" "$G/phxboot-m2" "$G/phxboot-off" "$G/hang-reboots"
    rm -f "$G/phxctl/phxctl" "$G/phxctl/mesboot"
    for f in $FW; do rm -f "$G/fw/$f"; done
    rmdir "$G/phxctl" 2>/dev/null || true
    rmdir "$G/fw" 2>/dev/null || true
    if [ -n "$(ls -A "$G" 2>/dev/null)" ]; then
        say "  removed installed scripts, tools and firmware; kept backups and other files in $G"
    else
        rmdir "$G" 2>/dev/null && say "  removed $G" || say "  kept $G"
    fi
else
    say "  $G is not present"
fi

if [ "$KEEP_EFI" = 1 ]; then
    say ""
    say "System files removed. EFI was not touched (--keep-efi)."
    say "Remove EFI/OC/Kexts/PhxBringup.kext and its Kernel -> Add entry manually, then reboot."
    exit 0
fi

say "== OpenCore EFI"
EFI_RC=0
find_efi || EFI_RC=$?
if [ "$EFI_RC" = 0 ]; then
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
elif [ "$EFI_RC" = 2 ]; then
    say "  several OpenCore EFI partitions found:$EFI_MATCHES"
    say "  choose one with --efi-esp diskXs1 (or --keep-efi); EFI was left untouched"
    exit 1
else
    if [ -n "$EFI_ESP_OVERRIDE" ]; then
        say "  no EFI/OC/config.plist on $EFI_ESP_OVERRIDE; EFI was left untouched"
        exit 1
    fi
    say "  OpenCore EFI was not found; remove EFI/OC/Kexts/PhxBringup.kext and its Kernel -> Add entry manually"
fi

say ""
say "Removed. Reboot now."
