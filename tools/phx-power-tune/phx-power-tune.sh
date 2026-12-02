#!/bin/bash
# Standalone boot-time power tuning for nullarc on Phoenix / Hawk Point (Radeon 780M):
# #14 PhxBringup SMU power management (debug.phx_pm_*) and #21 PhxCPPC (debug.phx_cppc_*).
# Writes sysctls only: never modifies EFI, kexts, SIP or phxboot.
# Kill switch: touch /Users/Shared/gpu/phxpm-off
# Config file: /Library/Preferences/local.nullarc.phx-power-tune.conf
# PHX_TUNE_DRY_RUN=1 logs the writes without making them; PHX_TUNE_* override the paths (tests).
set -u

CONF="${PHX_TUNE_CONF:-/Library/Preferences/local.nullarc.phx-power-tune.conf}"
KILL_SWITCH="${PHX_TUNE_OFF:-/Users/Shared/gpu/phxpm-off}"
PHXBOOT_MARK="${PHX_TUNE_MARK:-/var/db/phxboot.pending}"
LOG="${PHX_TUNE_LOG:-/var/log/phx-power-tune.log}"
WAIT_MAX_S="${PHX_TUNE_WAIT_MAX:-180}"
GUARD_S="${PHX_TUNE_GUARD_S:-2}"
DRY_RUN="${PHX_TUNE_DRY_RUN:-0}"

# Defaults (empirically verified on Ryzen 8845HS / H 255 + Radeon 780M)
PM_CG=1
PM_MODE=1
PM_GFX_MAX=0
CPPC_ENABLE=1
CPPC_BOOST=1
CPPC_MIN=-2
CPPC_MAX=-2
CPPC_EPP=128

log() {
    local ts
    ts="$(date '+%F %T')"
    printf '%s [phx-power-tune] %s\n' "$ts" "$*" >>"$LOG" 2>/dev/null || true
    printf '%s [phx-power-tune] %s\n' "$ts" "$*"
}

is_int() {
    case "$1" in
        ''|'-') return 1 ;;
        -* ) case "${1#-}" in *[!0-9]*) return 1 ;; esac ;;
        *  ) case "$1" in *[!0-9]*) return 1 ;; esac ;;
    esac
    return 0
}

in_range() {
    is_int "$1" && [ "$1" -ge "$2" ] && [ "$1" -le "$3" ]
}

load_conf() {
    [ -f "$CONF" ] || return 0
    local line key val
    while IFS= read -r line || [ -n "$line" ]; do
        line="${line%%#*}"
        line="$(printf '%s' "$line" | tr -d ' \t\r')"
        [ -n "$line" ] || continue
        key="${line%%=*}"
        val="${line#*=}"
        [ "$key" != "$line" ] || continue
        if ! is_int "$val"; then
            log "WARN: ignoring non-integer $key=$val in $CONF"
            continue
        fi
        case "$key" in
            PM_CG)       in_range "$val" 0 1     && PM_CG="$val"       || log "WARN: PM_CG out of range: $val" ;;
            PM_MODE)     in_range "$val" 0 2     && PM_MODE="$val"     || log "WARN: PM_MODE out of range: $val" ;;
            PM_GFX_MAX)  in_range "$val" 0 4000  && PM_GFX_MAX="$val"  || log "WARN: PM_GFX_MAX out of range: $val" ;;
            CPPC_ENABLE) in_range "$val" 0 1     && CPPC_ENABLE="$val" || log "WARN: CPPC_ENABLE out of range: $val" ;;
            CPPC_BOOST)  in_range "$val" 0 1     && CPPC_BOOST="$val"  || log "WARN: CPPC_BOOST out of range: $val" ;;
            CPPC_MIN)    in_range "$val" -2 255  && CPPC_MIN="$val"    || log "WARN: CPPC_MIN out of range: $val" ;;
            CPPC_MAX)    in_range "$val" -2 255  && CPPC_MAX="$val"    || log "WARN: CPPC_MAX out of range: $val" ;;
            CPPC_EPP)    in_range "$val" -1 255  && CPPC_EPP="$val"    || log "WARN: CPPC_EPP out of range: $val" ;;
            *)           log "WARN: unknown config key $key" ;;
        esac
    done <"$CONF"
}

sget() {
    sysctl -n "$1" 2>/dev/null || echo ""
}

sset() {
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY_RUN: sysctl -w $1=$2"
        return 0
    fi
    sysctl -w "$1=$2" >/dev/null 2>&1
}

# Ensure log is readable without root
touch "$LOG" 2>/dev/null && chmod 0644 "$LOG" 2>/dev/null || true

log "start (pid=$$ dry_run=$DRY_RUN conf=$CONF)"

if [ -e "$KILL_SWITCH" ]; then
    log "kill switch present ($KILL_SWITCH): exiting without changes"
    exit 0
fi

if [ "$(sget kern.safeboot)" = "1" ]; then
    log "safe boot detected: exiting without changes"
    exit 0
fi

load_conf
log "target config: PM_CG=$PM_CG PM_MODE=$PM_MODE PM_GFX_MAX=$PM_GFX_MAX CPPC_ENABLE=$CPPC_ENABLE CPPC_BOOST=$CPPC_BOOST CPPC_MIN=$CPPC_MIN CPPC_MAX=$CPPC_MAX CPPC_EPP=$CPPC_EPP"

if [ "$DRY_RUN" = "1" ]; then
    sset debug.phx_pm_gfx_max "$PM_GFX_MAX"
    sset debug.phx_pm_cg "$PM_CG"
    sset debug.phx_pm_mode "$PM_MODE"
    [ "$CPPC_ENABLE" = "1" ] && sset debug.phx_cppc_enable 1
    sset debug.phx_cppc_boost "$CPPC_BOOST"
    sset debug.phx_cppc_min "$CPPC_MIN"
    sset debug.phx_cppc_max "$CPPC_MAX"
    sset debug.phx_cppc_epp "$CPPC_EPP"
    sset debug.phx_cppc_apply 1
    log "dry-run complete"
    exit 0
fi

if [ "$(id -u)" -ne 0 ]; then
    log "ERROR: must run as root"
    exit 1
fi

# Wait for phxboot to finish (it removes its pending marker), WindowServer to be up and the kext
# sysctls to register. Without them the wait times out and what is missing is skipped below.
waited=0
while [ "$waited" -lt "$WAIT_MAX_S" ]; do
    if [ -e "$KILL_SWITCH" ]; then
        log "kill switch appeared during wait: exiting"
        exit 0
    fi
    pm_state="$(sget debug.phx_pm_state)"
    cppc_sup="$(sget debug.phx_cppc_supported)"
    if [ ! -e "$PHXBOOT_MARK" ] && pgrep -qx WindowServer && [ "$pm_state" = "1" ] && [ -n "$cppc_sup" ]; then
        break
    fi
    sleep 2
    waited=$((waited + 2))
done

# The loop can end on its time limit right after the switch appeared, without another look.
if [ -e "$KILL_SWITCH" ]; then
    log "kill switch appeared during wait: exiting"
    exit 0
fi

log "post-wait (${waited}s): phxboot_pending=$([ -e "$PHXBOOT_MARK" ] && echo 1 || echo 0) ws=$(pgrep -x WindowServer | head -n1 || echo none) pm_state=$(sget debug.phx_pm_state) cppc_supported=$(sget debug.phx_cppc_supported)"

# ---- 1. Apply #14 GPU SMU PM safely with post-apply health verification & auto-revert ----
# The counters are compared before and after; one a kext does not export reads as 0 and never trips.
pm_state="$(sget debug.phx_pm_state)"
if [ "$pm_state" = "1" ]; then
    ws_before="$(pgrep -x WindowServer | head -n1 || echo 0)"
    err_before="$(sget debug.phx_pm_errors)"; err_before="${err_before:-0}"
    hang_before="$(sget debug.phx_hang_kills)"; hang_before="${hang_before:-0}"
    uma_before="$(sget debug.phx_uma_vram_faults)"; uma_before="${uma_before:-0}"
    zc_before="$(sget debug.phxfb_zc_faults)"; zc_before="${zc_before:-0}"

    if [ "$err_before" != "0" ] || [ "$hang_before" != "0" ] || [ "$uma_before" != "0" ] || [ "$zc_before" != "0" ]; then
        log "WARN: skipping GPU PM due to non-zero pre-existing faults (pm_err=$err_before hangs=$hang_before uma=$uma_before zc=$zc_before)"
    else
        sset debug.phx_pm_gfx_max "$PM_GFX_MAX" || log "WARN: failed setting debug.phx_pm_gfx_max"
        sset debug.phx_pm_cg "$PM_CG"           || log "WARN: failed setting debug.phx_pm_cg"
        sset debug.phx_pm_mode "$PM_MODE"       || log "WARN: failed setting debug.phx_pm_mode"
        sleep "$GUARD_S"
        ws_after="$(pgrep -x WindowServer | head -n1 || echo 0)"
        err_after="$(sget debug.phx_pm_errors)"; err_after="${err_after:-0}"
        hang_after="$(sget debug.phx_hang_kills)"; hang_after="${hang_after:-0}"
        uma_after="$(sget debug.phx_uma_vram_faults)"; uma_after="${uma_after:-0}"
        zc_after="$(sget debug.phxfb_zc_faults)"; zc_after="${zc_after:-0}"

        if [ "$ws_after" != "$ws_before" ] || [ "$err_after" -gt "$err_before" ] || [ "$hang_after" -gt "$hang_before" ] || [ "$uma_after" -gt "$uma_before" ] || [ "$zc_after" -gt "$zc_before" ]; then
            log "ERROR: GPU PM health guard tripped (ws $ws_before->$ws_after err $err_before->$err_after hang $hang_before->$hang_after uma $uma_before->$uma_after zc $zc_before->$zc_after); reverting cg=0 mode=0 gfx_max=0"
            sset debug.phx_pm_gfx_max 0 || true
            sset debug.phx_pm_mode 0 || true
            sset debug.phx_pm_cg 0 || true
        else
            log "GPU PM OK: cg=$(sget debug.phx_pm_cg)/state=$(sget debug.phx_pm_cg_state) mode=$(sget debug.phx_pm_mode) range=$(sget debug.phx_pm_hardmin)..$(sget debug.phx_pm_softmax)MHz gfxclk=$(sget debug.phx_pm_gfxclk)MHz busy=$(sget debug.phx_pm_busy)% socket=$(sget debug.phx_pm_socket_mw)mW vdd=$(sget debug.phx_pm_vdd_mw)mW throt=$(sget debug.phx_pm_throttler)"
        fi
    fi
else
    log "WARN: debug.phx_pm_state=${pm_state:-missing}; skipping GPU PM"
fi

# ---- 2. Apply #21 PhxCPPC safely ----
cppc_sup="$(sget debug.phx_cppc_supported)"
if [ "$cppc_sup" = "1" ] && [ "$CPPC_ENABLE" = "1" ]; then
    if [ "$(sget debug.phx_cppc_enable)" != "1" ]; then
        sset debug.phx_cppc_enable 1 || log "WARN: failed enabling debug.phx_cppc_enable"
    fi
    if [ "$(sget debug.phx_cppc_enable)" = "1" ]; then
        sset debug.phx_cppc_boost "$CPPC_BOOST" || log "WARN: failed setting debug.phx_cppc_boost"
        sset debug.phx_cppc_min "$CPPC_MIN"     || log "WARN: failed setting debug.phx_cppc_min"
        sset debug.phx_cppc_max "$CPPC_MAX"     || log "WARN: failed setting debug.phx_cppc_max"
        sset debug.phx_cppc_epp "$CPPC_EPP"     || log "WARN: failed setting debug.phx_cppc_epp"
        sset debug.phx_cppc_apply 1             || log "WARN: failed applying PhxCPPC request"
        log "CPU CPPC OK: enable=$(sget debug.phx_cppc_enable) boost=$(sget debug.phx_cppc_boost) min=$(sget debug.phx_cppc_min) max=$(sget debug.phx_cppc_max) epp=$(sget debug.phx_cppc_epp)"
    else
        log "WARN: debug.phx_cppc_enable did not become 1; skipped apply"
    fi
else
    log "INFO: PhxCPPC skipped (supported=${cppc_sup:-missing}, CPPC_ENABLE=$CPPC_ENABLE)"
fi

log "done"
exit 0
