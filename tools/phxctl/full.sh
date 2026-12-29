#!/bin/bash
# full.sh <mesboot step>: power the GPU up (bringup5.sh), open the doorbells, unhalt the CP and start MES with the GART,
# then run one mesboot step with its options from the environment (phxboot: MC=1 CS=1 ADOPT=1 GFX=1 AG=1 ... kiqsched).
# Run as root (phxboot) or as a user with sudo. A reboot is armed for 4 minutes in case the GPU hangs the bus.
set -eo pipefail
SUDO=""; [ "$(id -u)" = 0 ] || SUDO=sudo
LOG=${PHXBOOT_LOG:-/var/log/phxboot.log}
{ : >>"$LOG"; } 2>/dev/null || LOG=/dev/null
checkpoint() { printf '%s full.sh: %s\n' "$(date '+%F %T')" "$*" >> "$LOG" 2>/dev/null || true; sync 2>/dev/null || true; }
checkpoint "begin step=${1:-unset} pid=$$"
checkpoint "bringup5 begin"
BRINGUP_LOG=${PHXBRINGUP_LOG:-/var/log/phxbringup5.log}
{ : >"$BRINGUP_LOG"; } 2>/dev/null || BRINGUP_LOG=/dev/null
bash ~/gpu/bringup5.sh >"$BRINGUP_LOG" 2>&1
checkpoint "bringup5 complete"
WATCHDOG_MARK="/tmp/phxboot-full-watchdog-$$"
: > "$WATCHDOG_MARK"
( sleep 240; if [ -e "$WATCHDOG_MARK" ]; then printf '%s full.sh: watchdog timeout, rebooting\n' "$(date '+%F %T')" >> "$LOG"; $SUDO /sbin/shutdown -r now; fi ) >/dev/null 2>&1 &
WATCHDOG_PID=$!
checkpoint "GPU reset watchdog armed pid=$WATCHDOG_PID marker=$WATCHDOG_MARK"
checkpoint "doorbell write 0xDE0 begin"
$SUDO ~/gpu/phxctl/phxctl wreg 0xDE0 1 | tail -1
checkpoint "doorbell write 0xDE0 complete"
checkpoint "CP unhalt write 0xA802 begin"
$SUDO ~/gpu/phxctl/phxctl wreg 0xA802 0 | tail -1
checkpoint "CP unhalt write 0xA802 complete"
checkpoint "CP control write 0xA803 begin"
$SUDO ~/gpu/phxctl/phxctl wreg 0xA803 0x01000000 | tail -1
checkpoint "CP control write 0xA803 complete"
checkpoint "mesboot gart begin"
$SUDO ~/gpu/phxctl/mesboot gart 2>&1 | tee -a "$LOG"
checkpoint "mesboot gart complete"
checkpoint "mesboot mes begin"
$SUDO ~/gpu/phxctl/mesboot mes 2>&1 | tee -a "$LOG"
checkpoint "mesboot mes complete"
checkpoint "mesboot $1 begin"
$SUDO env MESBOOT_MC=$MC MESBOOT_CS=$CS MESBOOT_VMT=$VMT PTE_SYS=$PS PTE_NOFB=$NF FAULT_DEFAULT=$FD PT_SYS=$PTS VARONLY=$VAR PTE_EXTRA=$PX ROOT_FL=$RF AGPTEST=$AGP CTX0_OFF=$C0 VM8=$V8 VM8_MT=$VMT8 IB0=$IB0 VM8_FLAT=$FLAT VM8_SYS=$VSYS ADOPT=$ADOPT MESBOOT_GFX=$GFX ADOPT_GFX=$AG VM8_IBSYS=$IBSYS VM8_HI=$VHI ~/gpu/phxctl/mesboot "$1" 2>&1 | tee -a "$LOG" | tail -12
checkpoint "mesboot $1 complete"
checkpoint "cancel GPU reset watchdog begin"
$SUDO rm -f "$WATCHDOG_MARK"
$SUDO /bin/kill "$WATCHDOG_PID" 2>/dev/null || true
wait "$WATCHDOG_PID" 2>/dev/null || true
checkpoint "cancel GPU reset watchdog complete"
checkpoint "complete step=$1"
