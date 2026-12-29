#!/bin/bash
# Persist the kernel log of every boot to disk. The machine can die in the middle of the GPU bring-up, so the writer
# flushes every line and keeps a per-boot directory; a dmesg snapshot and the last five minutes of the unified log are
# also saved at start, before the streaming part takes over.
G=/Users/Shared/gpu
BOOT=$(/usr/sbin/sysctl -n kern.boottime | /usr/bin/sed -E 's/^[^0-9]*([0-9]+).*/\1/')
DIR="$G/bootlogs/boot-$BOOT"
/bin/mkdir -p "$DIR"
[ -f "$DIR/started" ] || /bin/date '+%F %T' > "$DIR/started"
/usr/bin/find "$G/bootlogs" -maxdepth 1 -type d -name 'boot-*' 2>/dev/null | /usr/bin/sort -r | /usr/bin/tail -n +11 | while read -r d; do
  /bin/rm -rf "$d"
done
/sbin/dmesg > "$DIR/dmesg-at-start.txt" 2>/dev/null || true
/usr/bin/log show --last 2m --style compact --predicate 'process == "kernel"' > "$DIR/history-at-start.txt" 2>/dev/null || true
while :; do
  /usr/bin/log stream --style compact --predicate 'process == "kernel"' 2>/dev/null \
    | /usr/bin/awk '{ print; fflush(); }' >> "$DIR/kernel.log"
  /bin/sleep 1
done
