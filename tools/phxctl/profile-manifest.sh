#!/bin/bash
set -e

root=$(cd "$(dirname "$0")/../.." && pwd)
profile=${1:-}
if [ -z "$profile" ]; then
    echo "usage: profile-manifest.sh <off|bringup-diagnostic|display-only|full-accel|recovery-framebuffer>" >&2
    exit 2
fi
row=$(awk -F '\t' -v p="$profile" '$1==p {print; found=1} END {if (!found) exit 1}' "$root/tools/phxctl/profiles.tsv") || {
    echo "unknown profile: $profile" >&2
    exit 2
}
IFS=$'\t' read -r name components modePolicy activation <<EOF
$row
EOF

echo "profile=$name"
echo "components=$components"
echo "mode-policy=$modePolicy"
echo "activation=$activation"
echo "profile-state=$(cat "${PHX_PROFILE_PATH:-/Users/Shared/gpu/profile}" 2>/dev/null || echo unset)"

case "$profile" in
    off) sources=; artifacts= ;;
    bringup-diagnostic)
        sources="src/phxbringup/PhxBringup.cpp"
        artifacts="src/phxbringup/build/PhxBringup.kext/Contents/MacOS/PhxBringup" ;;
    display-only)
        sources="src/phxbringup/PhxBringup.cpp,src/phxaccel/accel/phxfb.cpp,src/phxaccel/accel/nvrm-accel.cpp"
        artifacts="src/phxbringup/build/PhxBringup.kext/Contents/MacOS/PhxBringup,src/phxaccel/build/PhxAccel.kext/Contents/MacOS/PhxAccel" ;;
    full-accel)
        sources="src/phxbringup/PhxBringup.cpp,src/phxaccel/accel/phxfb.cpp,src/phxaccel/accel/nvrm-accel.cpp,src/nmplugin/nvmtl_vk.c,src/nmplugin/nvmtl_scanout.c"
        artifacts="src/phxbringup/build/PhxBringup.kext/Contents/MacOS/PhxBringup,src/phxaccel/build/PhxAccel.kext/Contents/MacOS/PhxAccel,src/nmplugin/NVMTLDriver.new" ;;
    recovery-framebuffer)
        sources="src/phxcommon/PhxDisplayModel.h,src/phxcommon/PhxFrontendAdapter.h"
        artifacts= ;;
esac

source_list=()
[ -z "$sources" ] || IFS=',' read -r -a source_list <<< "$sources"
for path in "${source_list[@]}"; do
    [ -n "$path" ] || continue
    if [ -f "$root/$path" ]; then
        printf 'source sha256 %s %s\n' "$(shasum -a 256 "$root/$path" | awk '{print $1}')" "$path"
    else
        printf 'source missing %s\n' "$path"
    fi
done
artifact_list=()
[ -z "$artifacts" ] || IFS=',' read -r -a artifact_list <<< "$artifacts"
for path in "${artifact_list[@]}"; do
    [ -n "$path" ] || continue
    if [ -f "$root/$path" ]; then
        uuid=$(dwarfdump --uuid "$root/$path" 2>/dev/null | awk '/UUID:/{print $2; exit}')
        hash=$(shasum -a 256 "$root/$path" | awk '{print $1}')
        printf 'artifact uuid=%s sha256=%s path=%s\n' "${uuid:-unavailable}" "$hash" "$path"
    else
        printf 'artifact not-built path=%s\n' "$path"
    fi
done
echo "installed/loaded identity: run tools/phxctl/manifest.sh remote <host>"
echo "note: selecting profile stages a request; it does not edit OpenCore or Recovery Kernel Collections"
