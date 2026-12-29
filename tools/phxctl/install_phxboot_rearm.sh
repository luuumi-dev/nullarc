#!/bin/bash
# Install the phxboot re-arm daemon on the 83D3.
# usage: install_phxboot_rearm.sh user@host
set -eu
here=$(cd "$(dirname "$0")" && pwd)
host=${1:?provide user@host}

scp -q "$here/phxboot-rearm.sh" "$here/local.phxboot-rearm.plist" "$host:/tmp/"

ssh "$host" '
set -eu
sudo -n mkdir -p /usr/local/bin
sudo -n install -m 755 -o root -g wheel /tmp/phxboot-rearm.sh /usr/local/bin/phxboot-rearm
sudo -n install -m 644 -o root -g wheel /tmp/local.phxboot-rearm.plist /Library/LaunchDaemons/local.phxboot-rearm.plist
plutil -lint /Library/LaunchDaemons/local.phxboot-rearm.plist
sudo -n launchctl bootout system/local.phxboot-rearm 2>/dev/null || true
sudo -n launchctl bootstrap system /Library/LaunchDaemons/local.phxboot-rearm.plist
sudo -n launchctl kickstart -k system/local.phxboot-rearm
sleep 1
cat /var/log/phxboot-rearm.log 2>/dev/null || true
'

echo "installed; it re-arms phxfb-boot after a safety trip (max 2/hour)"
