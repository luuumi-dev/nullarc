#!/bin/bash
# deploy_phxbringup.sh — кладёт локально собранный PhxBringup.kext в EFI (OpenCore → Kexts) на 83D3.
# Вступает в силу после ребута. Запускается С МАКА. Требует, чтобы EFI был доступен как disk0s1 (скрипт сам монтирует).
#
# usage: deploy_phxbringup.sh user@host
set -eu
host=${1:?provide user@host}
here=$(cd "$(dirname "$0")/../.." && pwd)
kext=$here/src/phxbringup/build/PhxBringup.kext
[ -d "$kext" ] || { echo "no $kext — собери: (cd src/phxbringup && sh build.sh <MacKernelSDK>)" >&2; exit 1; }

rm -rf /tmp/PhxBringup.kext
ditto "$kext" /tmp/PhxBringup.kext
# scp -r into an existing directory nests the bundle one level deeper, which silently shipped the previous build.
ssh -o BatchMode=yes "$host" 'rm -rf /tmp/PhxBringup.kext'
scp -q -r /tmp/PhxBringup.kext "$host:/tmp/"
ssh -o BatchMode=yes "$host" 'sudo -n /bin/bash -c "
set -e
diskutil mount disk0s1 >/dev/null 2>&1 || true
[ -d /Volumes/EFI/EFI/OC/Kexts ] || { echo \"EFI not mounted at /Volumes/EFI\"; exit 1; }
[ -f /Volumes/EFI/EFI/OC/config.plist ] || { echo \"no OC config.plist under /Volumes/EFI - wrong volume?\"; exit 1; }
# DEP-01: sign and verify a staged copy first; the ESP is replaced only when the staged bundle is valid.
S=/tmp/PhxBringup.stage.kext
rm -rf \$S
cp -R /tmp/PhxBringup.kext \$S
codesign --force --sign - \$S >/dev/null 2>&1 || true
codesign --verify --strict \$S || { echo \"staged PhxBringup signature invalid, EFI untouched\"; exit 1; }
BK=/Volumes/EFI/EFI/OC/Kexts/PhxBringup.kext.bak-\$(date +%Y%m%d-%H%M%S)
[ -d /Volumes/EFI/EFI/OC/Kexts/PhxBringup.kext ] && cp -R /Volumes/EFI/EFI/OC/Kexts/PhxBringup.kext \$BK
rm -rf /Volumes/EFI/EFI/OC/Kexts/PhxBringup.kext
cp -R \$S /Volumes/EFI/EFI/OC/Kexts/PhxBringup.kext
chown -R root:wheel /Volumes/EFI/EFI/OC/Kexts/PhxBringup.kext
sync
echo \"PhxBringup updated (backup: \$BK)\"
"'
echo "нужен ребут, чтобы EFI-версия загрузилась"
