#!/bin/sh
# Rebuild the x86_64 bundle with the toolchain recorded for this branch.
# Usage: sh tools/rebuild-phxbringup.sh <MacKernelSDK checkout> [both]
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
sdk=$(cd "${1:?supply a MacKernelSDK checkout}" && pwd)

require_version() {
    if [ "$2" != "$3" ]; then
        printf '%s: expected %s, found %s\n' "$1" "$3" "$2" >&2
        exit 1
    fi
}

require_version MacKernelSDK "$(git -C "$sdk" rev-parse HEAD)" 3f750085caa17ec3a7880f11c11bf4f48cd6a164
if [ -n "$(git -C "$sdk" status --porcelain --untracked-files=all)" ]; then
    printf 'MacKernelSDK must be a clean checkout\n' >&2
    exit 1
fi

PATH="$(dirname "$(xcrun --find clang)"):$PATH"
export PATH
require_version clang "$(clang --version | sed -n '1s/.*(clang-\(.*\)).*/\1/p')" 1700.3.19.1
require_version ld "$(ld -version_details | awk -F '"' '/"version":/ {print $4; exit}')" 1221.4

sh "$root/src/phxbringup/build.sh" "$sdk"
if [ "${2:-}" = both ]; then
    sh "$root/src/phxaccel/build.sh" "$sdk"
fi
printf 'nullarc commit: %s\n' "$(git -C "$root" rev-parse HEAD)"
cd "$root"
shasum -a 256 src/phxbringup/build/PhxBringup.kext/Contents/Info.plist \
    src/phxbringup/build/PhxBringup.kext/Contents/MacOS/PhxBringup
if [ "${2:-}" = both ]; then
    shasum -a 256 src/phxaccel/build/PhxAccel.kext/Contents/Info.plist \
        src/phxaccel/build/PhxAccel.kext/Contents/MacOS/PhxAccel \
        src/phxaccel/build/PhxAccel.kext/Contents/_CodeSignature/CodeResources
fi
