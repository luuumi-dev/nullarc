#!/bin/bash
# deploy_phxaccel.sh — доставляет локально собранный PhxAccel.kext на 83D3, кладёт его в /Library/Extensions и
# пересобирает AuxKC скриптом kinst.sh. Вступает в силу после ребута (и подтверждения kext в System Settings,
# если macOS его спросит). Запускается С МАКА. PhxBringup не трогает.
#
# usage: deploy_phxaccel.sh user@host
set -eu
host=${1:?provide user@host}
here=$(cd "$(dirname "$0")/../.." && pwd)
kext=$here/src/phxaccel/build/PhxAccel.kext
[ -d "$kext" ] || { echo "no $kext — собери: (cd src/phxaccel && sh build.sh <MacKernelSDK>)" >&2; exit 1; }

rm -rf /tmp/PhxAccel.kext
ditto "$kext" /tmp/PhxAccel.kext
# scp -r into an existing directory nests the bundle one level deeper and ships the wrong tree.
ssh -o BatchMode=yes "$host" 'rm -rf /tmp/PhxAccel.kext'
scp -q -r /tmp/PhxAccel.kext "$host:/tmp/PhxAccel.kext"
ssh -o BatchMode=yes "$host" 'sudo -n /bin/bash -c "
set -e
# DEP-01: verify the staged kext before removing the live one; a failed copy/signature no longer leaves no kext.
S=/tmp/PhxAccel.stage.kext
rm -rf \$S
cp -R /tmp/PhxAccel.kext \$S
chown -R root:wheel \$S
chmod -R go-w,a+rX \$S
codesign --force --sign - \$S >/dev/null 2>&1 || true
codesign --verify --strict \$S || { echo \"staged PhxAccel signature invalid, live untouched\"; exit 1; }
rm -rf /Library/Extensions/PhxAccel.kext
cp -R \$S /Library/Extensions/PhxAccel.kext
chown -R root:wheel /Library/Extensions/PhxAccel.kext
chmod -R go-w,a+rX /Library/Extensions/PhxAccel.kext
/Users/Shared/gpu/kinst.sh
"'
echo "kext установлен: нужен ребут и, если macOS спросит, подтверждение в System Settings → Privacy & Security"
