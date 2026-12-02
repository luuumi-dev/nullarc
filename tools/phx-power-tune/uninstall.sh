#!/bin/bash
# Cleanly uninstall the local.nullarc.phx-power-tune LaunchDaemon.
# --revert-runtime also puts the GPU PM sysctls back to their defaults until the next reboot.
set -euo pipefail

LABEL="local.nullarc.phx-power-tune"
SCRIPT_DST="/Library/Application Support/Nullarc/phx-power-tune.sh"
CONF_DST="/Library/Preferences/${LABEL}.conf"
PLIST_DST="/Library/LaunchDaemons/${LABEL}.plist"

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: run as root" >&2
    exit 1
fi

launchctl bootout "system/${LABEL}" 2>/dev/null || true
rm -f "$PLIST_DST" "$SCRIPT_DST" "$CONF_DST"
rmdir "/Library/Application Support/Nullarc" 2>/dev/null || true

if [ "${1:-}" = "--revert-runtime" ]; then
    sysctl -w debug.phx_pm_gfx_max=0 debug.phx_pm_mode=0 debug.phx_pm_cg=0 >/dev/null 2>&1 || true
    echo "REVERTED RUNTIME GPU PM TO DEFAULTS (cg=0, mode=0, gfx_max=0)"
fi

echo "UNINSTALLED: ${LABEL}"
