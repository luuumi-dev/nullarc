#!/bin/bash
# Measures the scan-out path while the cursor is moving — the Goal requires every timing to be taken under motion,
# because a still screen produces almost no frames and the numbers mean nothing.
#
# usage: bench_scanout.sh [seconds] [label]
# Run on the 83D3 itself (needs debug.phxfb_* and the GUI session).
set -u
here=$(cd "$(dirname "$0")" && pwd)
secs=${1:-12}
label=${2:-run}
bin=/tmp/anim-cursor

clang -O2 -o "$bin" "$here/cursor.c" -framework ApplicationServices || exit 1

vbl0=$(sysctl -n debug.phxfb_vbl_n 2>/dev/null || echo 0)
iop0=$(sysctl -n debug.nvaccel_iop_ok 2>/dev/null || echo 0)
log0=$(date +%s)

# launchctl asuser needs root to enter the GUI session; without it the cursor tool is refused
# ("Could not switch to audit session … Operation not permitted") and nothing moves, so the numbers are meaningless.
sudo -n launchctl asuser "$(id -u "$USER")" "$bin" "$secs"

vbl1=$(sysctl -n debug.phxfb_vbl_n 2>/dev/null || echo 0)
iop1=$(sysctl -n debug.nvaccel_iop_ok 2>/dev/null || echo 0)

printf '%-10s %ss  vbl %+d (%.1f/s)  iop %+d (%.1f/s)\n' \
  "$label" "$secs" $((vbl1 - vbl0)) "$(echo "scale=1; ($vbl1 - $vbl0) / $secs" | bc)" \
  $((iop1 - iop0)) "$(echo "scale=1; ($iop1 - $iop0) / $secs" | bc)"

# The kext logs the copy time itself ("iop: ... us"); print anything it wrote during the run.
sudo -n log show --last "${secs}s" --predicate 'process == "kernel" AND eventMessage CONTAINS "iop"' 2>/dev/null \
  | grep -E 'iop' | tail -6
