#!/bin/bash
# Installs local.caffeinate on 83D3: a LaunchDaemon that keeps the machine awake across reboots.
# pmset on that box is sleep 30, and a sleep attempt hangs it ("ноут пытается заснуть - и пиздец виснет"),
# so the assertion has to exist from boot, not from an ssh session. Idempotent.
set -eu
host=${1:?provide user@host}
here=$(cd "$(dirname "$0")" && pwd)
scp -q "$here/local.caffeinate.plist" "$host:/tmp/local.caffeinate.plist"
ssh -o BatchMode=yes "$host" 'sudo -n /bin/bash -c "
set -e
P=/Library/LaunchDaemons/local.caffeinate.plist
/bin/launchctl bootout system/local.caffeinate 2>/dev/null || true
/usr/bin/install -o root -g wheel -m 644 /tmp/local.caffeinate.plist \$P
/usr/bin/plutil -lint \$P
/bin/launchctl bootstrap system \$P
sleep 2
/bin/launchctl print system/local.caffeinate | sed -n \"1,6p\"
/usr/bin/pgrep -fl caffeinate || true
/usr/bin/pmset -g assertions | grep -i caffeinate || true
"'
echo "local.caffeinate установлен"
