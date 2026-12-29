#!/bin/bash
# Once per boot (LaunchDaemon local.phxboot): GPU bring-up and the Metal accelerator claim; when PhxAMDFB took the panel
# (M2) also the display arming, before WindowServer opens the panel. PhxAMDFB holds the GPU busy from boot until this
# script releases it (or its 120 s timer does), so GPUWrangler publishes the GPU with its accelerator and WindowServer
# composites on the 780M from its first start. Fail-safes: a boot whose previous attempt never finished skips everything,
# turns itself off and leaves PhxAMDFB off (the marker survives a hang); WindowServer crashing 3 times in 90 s is taken
# off the GPU; NVRAM phxfb-boot is armed again only after a good M2 boot and only while $G/phxboot-m2 exists.
# Kill switch: the file $G/phxboot-off.
G=/Users/Shared/gpu; export HOME=/Users/Shared
LOG=/var/log/phxboot.log; MARK=/var/db/phxboot.pending; OFF=$G/phxboot-off
ALLOW=/Library/GPUBundles/nvmtl-allow.txt; DR=/Library/Logs/DiagnosticReports
exec >>"$LOG" 2>&1
echo "== $(date '+%F %T') phxboot"
release() { sysctl -w debug.phxfb_hold=0 >/dev/null; }
# The accelerator OIDs can appear a moment after PhxAccel starts (2026-12-08 12:54: debug.nvaccelfb was still unknown
# while PhxAMDFB was already on the panel). Retry instead of failing the whole bring-up on the first miss.
try_sysctl() {
    local oid=$1 val=$2 i
    for i in 1 2 3 4 5; do
        sysctl -w "$oid=$val" >/dev/null 2>&1 && return 0
        sleep 1
    done
    return 1
}
# NVRAM changes reach flash on a clean shutdown only, unless forced: the arming written after a good boot was lost when
# the battery ran out overnight, and the next boot left WindowServer on the firmware framebuffer (2026-10-22)
nv_commit() { nvram IONVRAM-FORCESYNCNOW-PROPERTY=phxfb >/dev/null 2>&1; }
apps_only() { printf '# phxboot: Metal for the built-in test tools only\n' > $ALLOW; }
# every process gets the Metal device; WindowServer too once the accelerator is armed (NullMoth's own default list).
# Denied ("-name", before "*"): the background neural-network users. mediaanalysisd (Photos analysis, which starts by
# itself on an idle Mac on power) ran Espresso convolution kernels and hung the GPU within seconds (2026-10-21), and
# Spotlight and photoanalysisd load the same MPS/Espresso kernels; on the CPU they only take longer.
# iconservicesagent was denied once too, for flat yellow/green icons; that was the plugin's storage-texture aliasing
# (fixed 2026-10-21).
DENY="mediaanalysisd photoanalysisd Spotlight"
all_apps() { { printf '# phxboot: Metal for every app%s\n' "$1"; for d in $DENY; do printf -- '-%s\n' "$d"; done
               if [ -n "$2" ]; then printf '%s\n' "$2"; else printf '%s\n' '-WindowServer'; fi
               printf '*\n'; } > $ALLOW; }
select_apps() {
    if [ "$PROFILE" = full-accel ]; then
        if [ "$M2" = 1 ]; then
            all_apps "; WindowServer composites on the 780M (armed only)" '!WindowServer'
        else
            all_apps " (WindowServer stays on the firmware framebuffer)" ""
        fi
    else
        apps_only
    fi
}
resolve_profile_mode() {
    PROFILE=$1; MODE=$2
    case "$PROFILE" in off|bringup-diagnostic|display-only|full-accel|recovery-framebuffer) ;; *) echo "invalid profile '$PROFILE'; using off"; PROFILE=off;; esac
    case "$MODE" in
        diagnostic) MODE_EFFECTIVE=diagnostic ;;
        cpu-fallback) MODE_EFFECTIVE=cpu-fallback ;;
        gpu-copy) MODE_EFFECTIVE=gpu-copy ;;
        direct-scanout) echo "direct-scanout unavailable; falling back to CPU copy"; MODE_EFFECTIVE=cpu-fallback ;;
        auto) MODE_EFFECTIVE=gpu-copy ;;
        *) echo "invalid mode '$MODE'; using CPU fallback"; MODE_EFFECTIVE=cpu-fallback ;;
    esac
    if [ "$PROFILE" != full-accel ] && [ "$MODE_EFFECTIVE" = gpu-copy ]; then
        echo "profile $PROFILE does not enable GPU-copy clients; falling back to CPU copy"
        MODE_EFFECTIVE=cpu-fallback
    fi
}
PROFILE=$(cat "$G/profile" 2>/dev/null); PROFILE=${PROFILE:-full-accel}
MODE=$(cat "$G/mode" 2>/dev/null); MODE=${MODE:-auto}
resolve_profile_mode "$PROFILE" "$MODE"
effective_tmp="$G/mode-effective.$$"
if printf '%s\n' "$MODE_EFFECTIVE" > "$effective_tmp" && mv -f "$effective_tmp" "$G/mode-effective"; then
    :
else
    rm -f "$effective_tmp"
    echo "could not record effective mode; using diagnostic-only boot policy"
    MODE_EFFECTIVE=diagnostic
fi
echo "selected profile=$PROFILE requested-mode=$MODE effective-mode=$MODE_EFFECTIVE"
case "$PROFILE" in
    off|recovery-framebuffer)
        echo "profile $PROFILE leaves boot orchestration to firmware/Recovery"
        apps_only; release; rm -f "$MARK"; exit 0 ;;
esac
# PhxAMDFB without the arming leaves the panel black: give up on M2 (until $G/phxboot-m2 is put back) and reboot into
# the firmware framebuffer
m2_fail() {
    echo "M2 failed ($1): PhxAMDFB off, rebooting"
    touch "$OFF" || echo "cannot persist kill switch"
    apps_only; sysctl -w debug.phxagdc=0 >/dev/null 2>&1
    nvram -d phxfb-boot; nv_commit; rm -f "$G/phxboot-m2"; [ ! -e "$OFF" ] || rm -f "$MARK"; sync; shutdown -r now; exit 0
}
gpu_fail() {
    [ "$M2" = 1 ] && m2_fail "$1"
    echo "$1"; release; rm -f "$MARK"; exit 1
}
# PhxAMDFB comes from the Aux KC, which loads well after PhxBringup: wait for the panel's framebuffer (PhxAMDFB, or
# IONDRV when PhxAMDFB was not armed) before telling which one took it
panel_present() { ioreg -rc PhxAMDFB -d0 | grep -Eq '<class PhxAMDFB,'; }
wait_fb() { for i in $(seq 1 90); do ioreg -rc IOFramebuffer -d0 | grep -q 'class ' && break; sleep 1; done; }
if [ -e "$OFF" ]; then echo "kill switch present: nothing to do"; release; exit 0; fi
if [ -e "$MARK" ]; then
    echo "previous attempt did not finish: phxboot and PhxAMDFB off"
    touch "$OFF"; rm -f "$MARK"; nvram -d phxfb-boot; nv_commit; sync
    wait_fb; panel_present && { echo "PhxAMDFB took the panel: rebooting"; shutdown -r now; }
    release; exit 0
fi
release_and_monitor() {
    # WindowServer's process starts early but opens the panel only once GPUWrangler publishes the GPU, which the busy
    # hold delays. A panel opened before the arming (the hold timed out) stays black, and a restarted WindowServer then
    # asserts in CoreDisplay_CreateDisplayForCGXDisplayDevice and hangs: no way back but a reboot.
    ioreg -rc PhxAMDFB -d2 | grep -q IOFramebufferUserClient && m2_fail "WindowServer opened the panel before the arming"
    # Keep pending durable through the entire observation window. A hard
    # reset after release must leave the next boot on the firmware path.
    reports() { (set -o pipefail; ls "$DR" | awk '/^WindowServer[-_].*\.ips$/ {n++} END {print n+0}'); }
    panel_frames() { sysctl -n debug.nvaccel_iop_ok_h0 2>/dev/null || echo unknown; }
    ws_crashes() {
        launchctl print system/com.apple.WindowServer 2>/dev/null |
            awk '/successive crashes = [0-9]+/ {print $NF; found=1; exit} END {if (!found) print 0}'
    }
    before=$(reports) || before=unknown
    baseline=$(ws_crashes)
    initial=$(panel_frames)
    echo "pre-release pid=$(pgrep -x WindowServer) head0=$initial reports=$before"
    sync
    release || m2_fail "panel release failed"
    echo "armed and released at $(date '+%T'); agdc $(sysctl -n debug.phxagdc)"
    sync
    echo "post-release pid=$(pgrep -x WindowServer) head0=$(panel_frames)"
    sync
    healthy=1
    for ((t = 0; t < 90; t += 5)); do
        sleep 5
        now=$(reports) || now=unknown
        if [ "$before" = unknown ] || [ "$now" = unknown ]; then
            healthy=0
        else
            n=$((now - before))
            [ "$n" -ge 3 ] && m2_fail "WindowServer crashed or hung $n times on the 780M"
            [ "$n" -eq 0 ] || healthy=0
        fi
        crashes=$(( $(ws_crashes) - baseline ))
        [ "$crashes" -ge 3 ] && m2_fail "WindowServer crashed $crashes times (launchd)"
        [ "$crashes" -eq 0 ] || healthy=0
        frames=$(panel_frames)
        echo "release +$((t+5))s pid=$(pgrep -x WindowServer) head0=$frames reports=$now crashes=$crashes"
        [ "$t" != 0 ] || sync
    done
    pgrep -qx WindowServer || m2_fail "no WindowServer"
    if [ "$PROFILE" = display-only ]; then
        # Direct framebuffer presentation has no IOAccel transactions. Never
        # infer accelerated success or persist this diagnostic boot.
        ioreg -rc PhxAMDFB -d2 | grep -q IOFramebufferUserClient || m2_fail "panel not opened"
        echo "display-only: WindowServer present, panel opened, healthy=$healthy; one-shot complete"
        touch "$OFF" && rm -f "$MARK"
        sync
    elif [ "$healthy" != 1 ] || ! [ "$frames" -gt "$initial" ] 2>/dev/null; then
        echo "M2 unconfirmed: disabling automatic bring-up for next boot"
        touch "$OFF" && rm -f "$MARK"
        sync
    else
        rm -f "$MARK" && sync
        if [ -e "$G/phxboot-m2" ] && [ ! -e "$OFF" ] && [ ! -e "$MARK" ]; then
            nvram phxfb-boot=1 && nv_commit && echo "PhxAMDFB armed for the next boot"
        fi
    fi
}
# The panel is published by PhxAMDFB before the accelerator claim. Keep
# display-only independent of queue adoption, Metal and IOAccelDisplayPipe.
if [ "$PROFILE" = display-only ] && [ "$MODE_EFFECTIVE" != diagnostic ]; then
    wait_fb
    if ! panel_present; then
        echo "display-only: firmware owns the panel; skipping GPU startup"
        apps_only; release; exit 0
    fi
    touch "$MARK" || m2_fail "cannot persist boot marker"
    sync
    apps_only || m2_fail "cannot restrict Metal clients"
    # IORegistry can expose the service while start() is still dumping OTG.
    # phxAgdcInstall registers this OID only after phxHoldInit.
    for ((attempt = 0; attempt < 30; ++attempt)); do
        if hold=$(sysctl -n debug.phxfb_hold 2>&1); then
            echo "display-only: hold=$hold after ${attempt}s"
            break
        fi
        [ "$attempt" != 0 ] || echo "waiting for panel hold: $hold"
        sleep 1
    done
    [ "$attempt" -lt 30 ] || m2_fail "hold unavailable: $hold"
    release_and_monitor
    exit 0
fi
for i in $(seq 1 60); do ioreg -l | grep -q '"phx-build"' && break; sleep 1; done
wait_fb
M2=0; panel_present && M2=1
# A hard reset can consume the one-shot before this daemon creates MARK.
# Never try the accelerator-only path on the following firmware boot.
if [ "$M2" = 0 ] && [ -e "$G/phxboot-m2" ]; then
    echo "M2 requested but not claimed: staying on firmware until manual retry"
    touch "$OFF"; nvram -d phxfb-boot; nv_commit; sync
    apps_only; release; exit 0
fi
ioreg -l | grep -q '"phx-build"' || { [ $M2 = 1 ] && m2_fail "PhxBringup not loaded"; echo "PhxBringup not loaded"; exit 0; }
echo "PhxAMDFB on the panel: $M2"
touch "$MARK" || gpu_fail "cannot persist boot marker"
sync
apps_only || gpu_fail "cannot restrict Metal clients"
(set -o pipefail; MC=1 CS=1 ADOPT=1 GFX=1 AG=1 bash $G/full.sh kiqsched | grep -E "^compute:|^gfx:|adopt") || gpu_fail "GPU bring-up failed"
if [ "$PROFILE" = bringup-diagnostic ] || [ "$MODE_EFFECTIVE" = diagnostic ]; then
    sysctl -w debug.phxfb_hold=1 >/dev/null 2>&1
    ( setsid sh -c 'i=0; while [ $i -lt 180 ]; do /usr/sbin/sysctl -w debug.phxfb_hold=1 >/dev/null 2>&1; i=$((i+1)); sleep 5; done' >/dev/null 2>&1 & )
    rm -f "$MARK"; sync; echo "diagnostic-only profile complete: queues adopted, panel hold kept 15 min, no gc/release/claim"; exit 0
fi
# Retry a deferred probe, but never republish PCI while start is active.
# A missed sample after observing start must not trigger another claim.
echo "kiqsched returned; entering accelerator poll"; sync
NMX_READY=0
NMX_STARTED=0
for i in $(seq 1 20); do
    NMX_STAGE=$(/usr/bin/perl -e 'alarm 1; exec @ARGV' /usr/sbin/sysctl -n debug.nmxaccel_stage 2>/dev/null || true)
    echo "NMXAccel poll $i/20 stage=${NMX_STAGE:-unavailable}"
    case "$NMX_STAGE" in
        1[0-9]|2[0-2]) NMX_STARTED=1 ;;
        23|24) ;;
        *)
            if [ "$NMX_STARTED" = 0 ] && [ "$i" -lt 20 ]; then
                echo "NMXAccel claim $i begin"; sync
                $G/phxctl/mesboot claim || gpu_fail "accelerator claim failed (attempt $i)"
                echo "NMXAccel claim $i returned"; sync
            fi ;;
    esac
    if [ "$NMX_STAGE" = 24 ]; then
        gpu_fail "NMXAccel start failed (stage 24)"
    fi
    if [ "$NMX_STAGE" = 23 ]; then
        NMX_READY=1
        break
    fi
    sleep 1
done
if [ $NMX_READY = 0 ]; then
    gpu_fail "NMXAccel start did not return after 20 asynchronous claim attempts"
fi
NMX_NODE=$(/usr/bin/perl -e 'alarm 3; exec @ARGV' /usr/sbin/ioreg -rc NMXAccel -d0 2>/dev/null || true)
if ! printf '%s\n' "$NMX_NODE" | grep -q NMXAccel; then
    gpu_fail "NMXAccel start returned but its service was not published"
fi
# no BO cache flushing per submit/wait (the GPU maps system memory snooped): 41 fps window drag instead of 13, and no
# artifacts seen (2026-10-20)
sysctl -w debug.phxbos_flush=0 >/dev/null 2>&1
if [ $M2 = 1 ]; then
    if ! sysctl -n debug.nvaccelfb >/dev/null 2>&1; then
        kmutil load -p /Library/Extensions/PhxAccel.kext >/dev/null 2>&1 || true
        sleep 1
    fi
    try_sysctl debug.nvaccelfb 1 || m2_fail "framebuffer preparation failed"; sleep 1
    try_sysctl debug.nvaccel_iop 1 || m2_fail "scanout preparation failed"; try_sysctl debug.nvaccelfb 3 || m2_fail "framebuffer arming failed"; sleep 1
    try_sysctl debug.phxagdc 1 || m2_fail "AGDC arming failed"; sleep 1
    # frames copied with SSE streaming loads (XMM saved around them): 1.0 ms a frame against 2.1 (2026-10-20)
    sysctl -w debug.nvaccel_iop_sse=1 >/dev/null
    # a copied frame completes on the next VBL tick, as a flip latches: fewer frames presented twice within one refresh
    # and then a skipped one (2026-10-21)
    sysctl -w debug.nvaccel_iop_vsync=1 >/dev/null 2>&1
    select_apps || m2_fail "cannot select Metal clients"
    release_and_monitor
else
    release
    select_apps
    rm -f "$MARK"; sync
fi
echo "done $(date '+%T')"

# A GPU hang leaves WindowServer waiting on a fence until watchdogd kills it, and every WindowServer after it hangs the
# same way: the session is logged out and the screen stays black. There is no GPU reset yet. The safety window is two
# minutes: two WindowServer crash reports inside it reboot the Mac, three such reboots inside it take WindowServer off
# the GPU. A hang isolated in time must NOT accumulate into the fallback — the 2026-12-11 arm was dropped by three hangs
# spread over 36 minutes, which is exactly what this window excludes.
# One hang writes two files: the .ips crash report and the watchdog's .spin sample, and counting both made a single
# hang look like two inside one 15 s tick (00:14:15 .ips + 00:14:17 .spin, 00:25:53 + 00:25:55) and rebooted twice.
# Every crash and every watchdog kill writes a .ips, so it alone is the event.
watch_hangs() {
    local base n now added previous=0
    base=$(ls "$DR" | grep -Ec '^WindowServer[-_].*\.ips$')
    while sleep 15; do
        n=$(ls "$DR" | grep -Ec '^WindowServer[-_].*\.ips$')
        if [ "$n" -lt "$base" ]; then
            base=$n; previous=0; continue
        fi
        added=$((n - base)); base=$n
        [ "$added" -gt 0 ] || continue
        now=$(date +%s)
        if [ "$added" -ge 2 ] || { [ "$previous" -gt 0 ] && [ "$now" -ge "$previous" ] && [ $((now - previous)) -le 120 ]; }; then
            echo "$(date '+%F %T') WindowServer hung twice within 2 minutes on the GPU: rebooting"
            echo $now >> $G/hang-reboots
            if [ $(awk -v t=$((now - 120)) '$1 > t' $G/hang-reboots | wc -l) -ge 3 ]; then
                echo "3 GPU hangs within 2 minutes: WindowServer goes back to the firmware framebuffer"
                rm -f $G/phxboot-m2; nvram -d phxfb-boot; nv_commit
            fi
            sync; ${PHX_REBOOT:-shutdown -r now}; return
        fi
        previous=$now
    done
}
[ $M2 = 1 ] && watch_hangs
