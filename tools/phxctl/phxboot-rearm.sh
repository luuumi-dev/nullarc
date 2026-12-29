#!/bin/bash
# Re-arm only after a completed M2 boot. Recovery markers belong to phxboot.
set -u
G=/Users/Shared/gpu
LOG=/var/log/phxboot-rearm.log
MARK=$G/phxboot-m2
OFF=$G/phxboot-off
PENDING=/var/db/phxboot.pending
RETRIES=$G/phxboot-rearms
exec >>"$LOG" 2>&1

log() { echo "$(date '+%F %T') $*"; }

[ -e "$MARK" ] || { log "no phxboot-m2: not re-arming"; exit 0; }

# Only after a real login: on loginwindow there is no session to prove the boot healthy.
for _ in $(seq 1 60); do
    [ "$(stat -f %Su /dev/console 2>/dev/null)" != root ] && pgrep -x WindowServer >/dev/null && break
    sleep 2
done
[ "$(stat -f %Su /dev/console 2>/dev/null)" != root ] && pgrep -x WindowServer >/dev/null || { log "no GUI: not re-arming"; exit 0; }

[ ! -e "$OFF" ] && [ ! -e "$PENDING" ] || exit 0
nvram phxfb-boot >/dev/null 2>&1 && exit 0

now=$(date +%s)
last=$(awk '$1 ~ /^[0-9]+$/ { if ($1 > max) max=$1 } END { if (max) print max }' "$RETRIES" 2>/dev/null)
if [ -n "$last" ]; then
    elapsed=$((now - last))
else
    elapsed=120
fi
if [ "$elapsed" -lt 120 ]; then
    remaining=$((120 - elapsed))
    log "re-arm cooldown ${remaining}s remaining; max interval about 3 minutes"
    exit 0
fi

log "re-arming phxfb-boot (off=$([ -e "$OFF" ] && echo yes || echo no), elapsed=${elapsed}s)"
echo "$now" >> "$RETRIES"
[ -e "$MARK" ] && [ ! -e "$OFF" ] && [ ! -e "$PENDING" ] || exit 0
nvram phxfb-boot=1 || exit 1
nvram IONVRAM-FORCESYNCNOW-PROPERTY=phxfb >/dev/null 2>&1
log "phxfb-boot armed for the next boot"
