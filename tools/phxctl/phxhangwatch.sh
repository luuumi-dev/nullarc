#!/bin/bash
# Continuous on-disk snapshot of the GPU hang state. The machine now reboots within a second of the gfx queue stopping:
# no .ips, no watch_hangs line, no SSH window. A one-second loop leaves the last state on disk, so after the reboot the
# newest boot-<boottime> directory holds the registers from just before the reset.
# Each boot gets its own directory: the first version wrote to one shared path and the next boot overwrote the dump
# before it could be read (2026-12-11 01:20).
G=/Users/Shared/gpu
BOOT=$(sysctl -n kern.boottime 2>/dev/null | sed -E 's/^[^0-9]*([0-9]+).*/\1/')
[ -n "$BOOT" ] || BOOT=unknown
D=$G/hangwatch/boot-$BOOT
mkdir -p "$D"
DMESG_RING=$D/dmesg-ring
mkdir -p "$DMESG_RING"
# Keep the ten newest boot directories, drop the rest.
ls -1dt "$G"/hangwatch/boot-* 2>/dev/null | tail -n +11 | while read -r old; do rm -rf "$old"; done
snap_dmesg() {
    local stamp tmp
    stamp=$(date '+%Y%m%d-%H%M%S')
    tmp="$DMESG_RING/dmesg-$stamp.txt.tmp"
    if dmesg > "$tmp" 2>/dev/null; then
        mv -f "$tmp" "$DMESG_RING/dmesg-$stamp.txt"
        ls -1t "$DMESG_RING"/dmesg-*.txt 2>/dev/null | tail -n +6 | while read -r old; do rm -f "$old"; done
        sync
    else
        rm -f "$tmp"
    fi
}
snap() {
    local name=$1
    sysctl -n "$2" > "$D/$name.tmp" 2>/dev/null && mv -f "$D/$name.tmp" "$D/$name.txt"
}
# Keep the last ~10 seconds of the kernel message ring in five atomic snapshots. A reboot can erase dmesg before SSH
# or DiagnosticReports are available; the newest complete snapshot is at most two seconds old.
snap_dmesg
i=0
while :; do
    snap kills debug.phx_hang_kills
    snap queues debug.phxb_queues
    snap regs debug.phxb_regs
    snap hist debug.phxb_hist
    date "+%F %T" > "$D/ts.tmp" && mv -f "$D/ts.tmp" "$D/ts.txt"
    k=$(cat "$D/kills.txt" 2>/dev/null)
    if [ -n "$k" ] && [ "$k" != "0" ]; then
        snap ibtree debug.phxb_ibtree
        snap trace debug.phxb_trace
    fi
    i=$((i + 1))
    [ $((i % 2)) -eq 0 ] && snap_dmesg
    # Flush the page cache periodically: a reset can come before the metadata writeback.
    [ $((i % 5)) -eq 0 ] && sync
    sleep 1
done
