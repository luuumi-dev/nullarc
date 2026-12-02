#!/bin/bash
# Install and activate the standalone local.nullarc.phx-power-tune LaunchDaemon.
# Zero EFI, kext and phxboot edits: the daemon only writes sysctls at boot.
set -euo pipefail

KIT_DIR="$(cd "$(dirname "$0")" && pwd)"
LABEL="local.nullarc.phx-power-tune"
SCRIPT_DIR="/Library/Application Support/Nullarc"
SCRIPT_DST="$SCRIPT_DIR/phx-power-tune.sh"
CONF_DST="/Library/Preferences/${LABEL}.conf"
PLIST_DST="/Library/LaunchDaemons/${LABEL}.plist"

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: run as root" >&2
    exit 1
fi

plutil -lint "$KIT_DIR/${LABEL}.plist" >/dev/null
bash -n "$KIT_DIR/phx-power-tune.sh"
bash -n "$KIT_DIR/install.sh"
bash -n "$KIT_DIR/uninstall.sh"

mkdir -p "$SCRIPT_DIR"
chown root:wheel "$SCRIPT_DIR"
chmod 0755 "$SCRIPT_DIR"

install -o root -g wheel -m 0755 "$KIT_DIR/phx-power-tune.sh" "$SCRIPT_DST"
if [ ! -f "$CONF_DST" ]; then
    install -o root -g wheel -m 0644 "$KIT_DIR/${LABEL}.conf" "$CONF_DST"
else
    echo "KEEPING EXISTING CONFIG: $CONF_DST"
fi
install -o root -g wheel -m 0644 "$KIT_DIR/${LABEL}.plist" "$PLIST_DST"
plutil -lint "$PLIST_DST" >/dev/null

# Reload cleanly into the system domain
launchctl bootout "system/${LABEL}" 2>/dev/null || true
launchctl bootstrap system "$PLIST_DST"
echo "INSTALLED AND BOOTSTRAPPED: system/${LABEL}"
