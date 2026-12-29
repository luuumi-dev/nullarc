#!/bin/bash
# Install the local.phxgpu LaunchDaemon on the 83D3 and start it once.
# usage: install_phxgpu_autostart.sh user@host
set -eu
here=$(cd "$(dirname "$0")" && pwd)
host=${1:?provide user@host}

scp "$here/phxgpu-autostart" "$here/local.phxgpu.plist" "$host:/tmp/"
ssh "$host" '
set -eu
sudo -n mkdir -p /usr/local/bin
sudo -n install -m 755 -o root -g wheel /tmp/phxgpu-autostart /usr/local/bin/phxgpu-autostart
sudo -n install -m 644 -o root -g wheel /tmp/local.phxgpu.plist /Library/LaunchDaemons/local.phxgpu.plist
plutil -lint /Library/LaunchDaemons/local.phxgpu.plist
sudo -n launchctl bootout system/local.phxgpu 2>/dev/null || true
sudo -n launchctl bootstrap system /Library/LaunchDaemons/local.phxgpu.plist
sudo -n launchctl kickstart -k system/local.phxgpu
'
