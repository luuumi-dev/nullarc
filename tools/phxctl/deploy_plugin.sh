#!/bin/bash
# deploy_plugin.sh — доставляет локально собранный NVMTLDriver.new на 83D3, ставит его в бандл, подписывает и
# проверяет подпись. Запускается С МАКА (ssh до ноута), после этого нужен рестарт WindowServer или ребут.
#
# usage: deploy_plugin.sh user@host
set -eu
host=${1:?provide user@host}
here=$(cd "$(dirname "$0")/../.." && pwd)
src=$here/src/nmplugin/NVMTLDriver.new
[ -f "$src" ] || { echo "no $src — собери сначала: (cd src/nmplugin && sh build.sh <Vulkan-Headers>/include)" >&2; exit 1; }

scp -q "$src" "$host:/tmp/NVMTLDriver.new"
ssh -o BatchMode=yes "$host" 'sudo -n /bin/bash -c "
set -e
H=/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle
B=\$H/Contents/MacOS
mkdir -p /Users/Shared/gpu/backup
cp \$B/NVMTLDriver /Users/Shared/gpu/backup/NVMTLDriver.\$(date +%Y%m%d-%H%M%S)
# DEP-01: sign and verify a staged bundle first; the live bundle is replaced only after both succeed.
S=/tmp/NVMTLDriver.stage.bundle
rm -rf \$S
cp -R \$H \$S
cp /tmp/NVMTLDriver.new \$S/Contents/MacOS/NVMTLDriver
chown -R root:wheel \$S
chmod 755 \$S/Contents/MacOS/NVMTLDriver
codesign --force --sign - \$S
codesign --verify --strict \$S || { echo \"staged signature invalid, live bundle untouched\"; exit 1; }
rm -rf \$H
cp -R \$S \$H
chown -R root:wheel \$H
codesign --verify --strict \$H && echo PLUGIN_INSTALLED
"'
echo "готово: рестарт WindowServer (sudo launchctl kickstart -k system/com.apple.WindowServer) или ребут"
