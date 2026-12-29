#!/bin/bash
# Stand-alone copy of watch_hangs() from phxboot.sh: starting phxboot.sh again would redo the whole bring-up, so the
# already-running watcher is replaced by this file (keep the two in sync). One hang writes two files — the .ips crash
# report and the watchdog .spin sample; only .ips counts as the event, otherwise a single hang looks like two.
G=/Users/Shared/gpu; DR=/Library/Logs/DiagnosticReports
echo "== $(date '+%F %T') phxwatch"
base=$(ls "$DR" | grep -Ec '^WindowServer[-_].*\.ips$')
previous=0
while sleep 15; do
    n=$(ls "$DR" | grep -Ec '^WindowServer[-_].*\.ips$')
    if [ "$n" -lt "$base" ]; then base=$n; previous=0; continue; fi
    added=$((n - base)); base=$n
    [ "$added" -gt 0 ] || continue
    now=$(date +%s)
    if [ "$added" -ge 2 ] || { [ "$previous" -gt 0 ] && [ "$now" -ge "$previous" ] && [ $((now - previous)) -le 120 ]; }; then
        echo "$(date '+%F %T') WindowServer crashed twice within 2 minutes: rebooting"
        echo $now >> $G/hang-reboots
        if [ $(awk -v t=$((now - 120)) '$1 > t' $G/hang-reboots | wc -l) -ge 3 ]; then
            echo "3 crashes within 2 minutes: WindowServer goes back to the firmware framebuffer"
            rm -f $G/phxboot-m2; nvram -d phxfb-boot
            nvram IONVRAM-FORCESYNCNOW-PROPERTY=phxfb >/dev/null 2>&1
        fi
        sync; ${PHX_REBOOT:-shutdown -r now}; exit
    fi
    previous=$now
done
