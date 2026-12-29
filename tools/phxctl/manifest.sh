#!/bin/bash
# manifest.sh — DEP-02: identify the exact component set instead of trusting CFBundleVersion.
#
# A kext's identity is its Mach-O LC_UUID (codesign does not change it); kmutil showloaded prints the
# same UUID, so prepared, installed and loaded can be compared without ambiguity. Raw SHA-256 is kept
# for the record; PhxBringup and the plugin are re-signed during deploy, so their file hash changes
# while the UUID does not.
#
# usage:
#   manifest.sh local                 print commit/dirty, source hashes and local artifacts
#   manifest.sh remote user@host         print installed artifacts and loaded kext UUIDs
#   manifest.sh check  user@host         compare local vs installed vs loaded, exit 1 on any mismatch
set -eu

root=$(cd "$(dirname "$0")/../.." && pwd)
mode=${1:-local}
host=${2:-}
if [ "$mode" = remote ] || [ "$mode" = check ]; then : "${host:?provide user@host}"; fi

inputs=(
    src/phxbringup/PhxBringup.cpp
    src/phxaccel/accel/phxfb.cpp
    src/phxaccel/accel/nvrm-accel.cpp
    src/nmplugin/nvmtl_cpdma.c
    src/nmplugin/nvmtl_scanout.c
    src/nmplugin/NVMTLEventSync.m
)

uuid_of() { dwarfdump --uuid "$1" 2>/dev/null | awk '/UUID:/{print $2; exit}'; }
sha_of()  { shasum -a 256 "$1" 2>/dev/null | awk '{print $1; exit}'; }

local_rows() {
    cd "$root"
    echo "COMMIT $(git rev-parse HEAD 2>/dev/null || echo none)"
    echo "DIRTY $(git status --porcelain 2>/dev/null | wc -l | tr -d ' ')"
    echo "TOOLCHAIN $(clang --version 2>/dev/null | head -1) | SDK $(xcrun --show-sdk-version 2>/dev/null || echo none) | macOS $(sw_vers -productVersion 2>/dev/null || echo none) $(uname -m)"
    for f in "${inputs[@]}"; do
        [ -f "$f" ] && echo "INPUT $(basename "$f") $(sha_of "$f")"
    done
    local comp file
    for comp_file in \
        "phxbringup:src/phxbringup/build/PhxBringup.kext/Contents/MacOS/PhxBringup" \
        "phxaccel:src/phxaccel/build/PhxAccel.kext/Contents/MacOS/PhxAccel" \
        "plugin:src/nmplugin/NVMTLDriver.new"; do
        comp=${comp_file%%:*}; file=${comp_file#*:}
        if [ -f "$file" ]; then
            echo "LOCAL $comp $(uuid_of "$file") $(sha_of "$file")"
        else
            echo "LOCAL $comp missing -"
        fi
    done
    if [ -f tools/phxctl/mesboot ]; then
        echo "LOCAL mesboot $(uuid_of tools/phxctl/mesboot) $(sha_of tools/phxctl/mesboot)"
    else
        echo "LOCAL mesboot not-built -"
    fi
    # The release copies Mesa RADV from here; two packages with the same plugin but different RADV are not the same.
    for mesa in libvulkan_radeon.dylib libvulkan.1.dylib; do
        if [ -f "/Users/Shared/gpu/nvmtl/$mesa" ]; then
            echo "LOCAL mesa-$mesa - $(sha_of "/Users/Shared/gpu/nvmtl/$mesa")"
        fi
    done
}

remote_rows() {
    ssh -o BatchMode=yes "$host" 'sudo -n /bin/bash -s' <<'EOS'
set -eu
diskutil mount disk0s1 >/dev/null 2>&1 || true
u() { dwarfdump --uuid "$1" 2>/dev/null | awk '/UUID:/{print $2; exit}'; }
s() { shasum -a 256 "$1" 2>/dev/null | awk '{print $1; exit}'; }
echo "REMOTE phxbringup $(u /Volumes/EFI/EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup) $(s /Volumes/EFI/EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup)"
echo "REMOTE phxaccel $(u /Library/Extensions/PhxAccel.kext/Contents/MacOS/PhxAccel) $(s /Library/Extensions/PhxAccel.kext/Contents/MacOS/PhxAccel)"
P=/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver
echo "REMOTE plugin $(u $P) $(s $P)"
echo "LOADED phxbringup $(kmutil showloaded --list-only | grep org.drip.PhxBringup | grep -oE '[0-9A-F]{8}-([0-9A-F]{4}-){3}[0-9A-F]{12}' | head -1)"
echo "LOADED phxaccel $(kmutil showloaded --list-only | grep com.luuumi.PhxAccel | grep -oE '[0-9A-F]{8}-([0-9A-F]{4}-){3}[0-9A-F]{12}' | head -1)"
echo "UPTIME $(uptime | sed 's/^ *//')"
EOS
}

field() { awk -v kind="$1" -v comp="$2" '$1==kind && $2==comp {print $3; exit}' "$3"; }

compare() {
    local L=$1 R=$2 comp lu ru lo pu ri fail=0
    for comp in phxbringup phxaccel; do
        lu=$(field LOCAL "$comp" "$L")
        ru=$(field REMOTE "$comp" "$R")
        lo=$(field LOADED "$comp" "$R")
        [ "$lu" = "$ru" ] || { echo "MISMATCH $comp prepared=$lu installed=$ru"; fail=1; }
        [ "$ru" = "$lo" ] || { echo "MISMATCH $comp installed=$ru loaded=$lo"; fail=1; }
    done
    pu=$(field LOCAL plugin "$L"); ri=$(field REMOTE plugin "$R")
    [ "$pu" = "$ri" ] || { echo "MISMATCH plugin prepared=$pu installed=$ri"; fail=1; }
    return "$fail"
}

case "$mode" in
local)
    local_rows
    ;;
remote)
    remote_rows
    ;;
check)
    tmp=${TMPDIR:-/tmp}
    L=$tmp/phx-manifest.local.$$; R=$tmp/phx-manifest.remote.$$
    trap 'rm -f "$L" "$R"' EXIT
    local_rows >"$L"
    remote_rows >"$R"
    cat "$L" "$R"
    if compare "$L" "$R"; then echo "MANIFEST OK: prepared == installed == loaded"; else exit 1; fi
    ;;
self-test)
    tmp=${TMPDIR:-/tmp}
    L=$tmp/phx-manifest.selftest.local.$$; R=$tmp/phx-manifest.selftest.remote.$$
    trap 'rm -f "$L" "$R"' EXIT
    cat >"$L" <<'EOF'
LOCAL phxbringup 11111111-1111-1111-1111-111111111111 aaaa
LOCAL phxaccel 22222222-2222-2222-2222-222222222222 bbbb
LOCAL plugin 33333333-3333-3333-3333-333333333333 cccc
EOF
    cat >"$R" <<'EOF'
REMOTE phxbringup 11111111-1111-1111-1111-111111111111 -
REMOTE phxaccel 22222222-2222-2222-2222-222222222222 -
REMOTE plugin 33333333-3333-3333-3333-333333333333 -
LOADED phxbringup 11111111-1111-1111-1111-111111111111
LOADED phxaccel 22222222-2222-2222-2222-222222222222
EOF
    compare "$L" "$R" || { echo "self-test: matching manifest rejected" >&2; exit 1; }
    sed 's/^LOADED phxaccel .*/LOADED phxaccel 44444444-4444-4444-4444-444444444444/' "$R" >"$R.mixed"
    if compare "$L" "$R.mixed"; then echo "self-test: mixed manifest accepted" >&2; rm -f "$R.mixed"; exit 1; fi
    rm -f "$R.mixed"
    echo "SELF-TEST OK: matching accepted, mixed rejected"
    ;;
*)
    echo "usage: $0 local | remote user@host | check user@host | self-test" >&2
    exit 2
    ;;
esac
