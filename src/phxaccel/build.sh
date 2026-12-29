#!/bin/sh
# Builds PhxAccel.kext (the NullMoth accelerator in its AMD/Tahoe configuration) natively on macOS.
# Usage: ./build.sh <path-to-MacKernelSDK>
set -eu
MKSDK=${1:?usage: build.sh <MacKernelSDK>}
HERE=$(cd "$(dirname "$0")" && pwd)
CARRIERS=${PHX_CARRIERS:-32}
case "$CARRIERS" in
  [1-9]|[12][0-9]|3[012]) ;;
  *) echo "PHX_CARRIERS must be 1..32" >&2; exit 2 ;;
esac
BUILD="$HERE/build"
if [ "$CARRIERS" != 32 ]; then BUILD="$HERE/build-carriers-$CARRIERS"; fi
OUT="$BUILD/PhxAccel.kext"
rm -rf "$BUILD"
mkdir -p "$OUT/Contents/MacOS"
clang++ -arch x86_64 -mmacosx-version-min=11.0 -fapple-kext -mkernel -nostdinc -I"$MKSDK/Headers" -I"$HERE" \
  -I"$HERE/accel" -I"$HERE/accel/iofam" -I"$HERE/accel/re" \
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -DNMX_ACCEL "-DNV_CARRIERS=$CARRIERS" -DNM_TAHOE -DPHX_FB \
  -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common -O2 \
  -Wall -Wno-unused-parameter -Wno-inconsistent-missing-override -Wno-unused-function -Wno-unused-variable \
  -c "$HERE/accel/nvrm-accel.cpp" -o "$BUILD/accel.o"
clang++ -arch x86_64 -mmacosx-version-min=11.0 -fapple-kext -mkernel -nostdinc -I"$MKSDK/Headers" -I"$HERE" \
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common -O2 \
  -Wall -Wno-unused-parameter -Wno-inconsistent-missing-override -c "$HERE/accel/phxfb.cpp" -o "$BUILD/phxfb.o"
clang++ -arch x86_64 -mmacosx-version-min=11.0 -fapple-kext -mkernel -nostdinc -I"$MKSDK/Headers" -I"$HERE" \
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common -O2 \
  -Wall -Wno-unused-parameter -Wno-inconsistent-missing-override -c "$HERE/accel/phxagdc.cpp" -o "$BUILD/phxagdc.o"
clang++ -arch x86_64 -mmacosx-version-min=11.0 -nostdlib -Xlinker -kext -L"$MKSDK/Library/universal" -L"$MKSDK/Library/x86_64" \
  -lkmodc++ -lkmod "$BUILD/accel.o" "$BUILD/phxfb.o" "$BUILD/phxagdc.o" -o "$OUT/Contents/MacOS/PhxAccel"
cp "$HERE/Info.plist" "$OUT/Contents/Info.plist"
codesign --force --sign - "$OUT"
echo "built $OUT"
