#!/bin/bash
# install_all.sh — один прогон с мака: EFI-kext, AuxKC-kext и плагин. Завершается инструкцией перезагрузить ноут.
# Запускать, когда ноут в сети. После ребута — tools/anim/scanout_test.sh <mode> <secs>.
#
# usage: install_all.sh user@host
set -eu
host=${1:?provide user@host}
here=$(cd "$(dirname "$0")" && pwd)

need() { [ -e "$1" ] || { echo "нет $1 — сначала собери:" >&2; echo "  (cd src/$2 && sh build.sh $3)" >&2; exit 1; }; }
need "$here/../../src/phxbringup/build/PhxBringup.kext" phxbringup "<MacKernelSDK>"
need "$here/../../src/phxaccel/build/PhxAccel.kext" phxaccel "<MacKernelSDK>"
need "$here/../../src/nmplugin/NVMTLDriver.new" nmplugin "<Vulkan-Headers>/include"

echo "1/3 PhxBringup -> EFI"
"$here/deploy_phxbringup.sh" "$host"
echo "2/3 PhxAccel -> /Library/Extensions + AuxKC"
"$here/deploy_phxaccel.sh" "$host"
echo "3/3 NVMTLDriver -> GPU bundle"
"$here/deploy_plugin.sh" "$host"

cat <<'EOF'

Готово. Дальше:
  1) перезагрузить ноут (EFI-kext и AuxKC вступают в силу только при загрузке);
  2) если macOS спросит про PhxAccel — подтвердить в System Settings → Privacy & Security;
  3) после входа: tools/anim/scanout_test.sh cpu-cache 10
                  tools/anim/scanout_test.sh cpu-bar 10
                  tools/anim/scanout_test.sh cpdma 10
EOF
