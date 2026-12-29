#!/bin/bash
# Install the per-login HiDPI selector on the 83D3.
# usage: install_hidpi.sh user@host
set -eu
here=$(cd "$(dirname "$0")" && pwd)
host=${1:?provide user@host}

scp -q "$here/set_hidpi.c" "$here/local.phxhidpi.plist" "$host:/tmp/"

ssh "$host" '
set -eu
clang -Wall -Wextra -Werror -framework CoreGraphics -framework CoreFoundation -o /tmp/phxhidpi /tmp/set_hidpi.c
sudo -n mkdir -p /usr/local/bin
sudo -n install -m 755 -o root -g wheel /tmp/phxhidpi /usr/local/bin/phxhidpi
uid=$(id -u)
mkdir -p "$HOME/Library/LaunchAgents"
install -m 644 /tmp/local.phxhidpi.plist "$HOME/Library/LaunchAgents"/local.phxhidpi.plist
plutil -lint "$HOME/Library/LaunchAgents"/local.phxhidpi.plist
launchctl bootout "gui/$uid/local.phxhidpi" 2>/dev/null || true
launchctl bootstrap "gui/$uid" "$HOME/Library/LaunchAgents"/local.phxhidpi.plist
launchctl kickstart -k "gui/$uid/local.phxhidpi"
sleep 1
cat /tmp/phxhidpi.log 2>/dev/null || true
'

echo "installed; the mode is re-applied at every login"
