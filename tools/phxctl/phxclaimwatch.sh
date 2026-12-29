#!/bin/bash
# Persist debug.phxclaim_stage independently of the dmesg/sysctl hangwatch workers.
G=/Users/Shared/gpu
BOOT=$(sysctl -n kern.boottime 2>/dev/null | sed -E 's/^[^0-9]*([0-9]+).*/\1/')
[ -n "$BOOT" ] || BOOT=unknown
D=$G/hangwatch/boot-$BOOT
mkdir -p "$D"
LAST=
LAST_ACCEL=
LAST_START=
i=0
while :; do
    if [ ! -e /var/db/phxboot.pending ] || [ -e "$G/phxboot-off" ]; then
        sleep 1
        continue
    fi
    NOW=$(date '+%F %T')
    printf '%s\n' "$NOW" > "$D/claim-attempt.tmp" && mv -f "$D/claim-attempt.tmp" "$D/claim-attempt.txt"
    stage=$(/usr/bin/perl -e 'alarm 1; exec @ARGV' /usr/sbin/sysctl -n debug.phxclaim_stage 2>/dev/null)
    case "$stage" in
        0) name=idle;;
        1) name=entered;;
        2) name=gpu-ready;;
        3) name=setProperty-begin;;
        4) name=setProperty-returned;;
        5) name=registerService-begin;;
        6) name=registerService-returned;;
        7) name=claim-returning-success;;
        8) name=not-ready;;
        9) name=claim-property-failed;;
        *) name=unavailable;;
    esac
    if [ -n "$stage" ] && [ "$stage" != "$LAST" ]; then
        printf '%s stage=%s name=%s\n' "$NOW" "$stage" "$name" >> "$D/claim-stage.log"
        sync
        LAST=$stage
    fi
    accel_stage=$(/usr/bin/perl -e 'alarm 1; exec @ARGV' /usr/sbin/sysctl -n debug.nmxaccel_stage 2>/dev/null)
    case "$accel_stage" in
        0) accel_name=idle;;
        1) accel_name=probe-entered;;
        2) accel_name=device-accepted;;
        3) accel_name=family-probe-begin;;
        4) accel_name=family-probe-returned;;
        8) accel_name=driver-off-refusal;;
        9) accel_name=not-claimed-refusal;;
        10) accel_name=start-entered;;
        11) accel_name=property-claimed;;
        12) accel_name=family-start-begin;;
        13) accel_name=family-start-returned;;
        14) accel_name=service-register-begin;;
        15) accel_name=service-registered;;
        16) accel_name=fan-worker-begin;;
        17) accel_name=carrier-allocation-begin;;
        18) accel_name=carriers-ready-enable-begin;;
        19) accel_name=enable-returned;;
        20) accel_name=phxamdfb-match-begin;;
        21) accel_name=phxamdfb-match-returned;;
        22) accel_name=sysctls-installed;;
        23) accel_name=start-succeeded;;
        24) accel_name=start-failed;;
        *) accel_name=unknown;;
    esac
    if [ -n "$accel_stage" ] && [ "$accel_stage" != "$LAST_ACCEL" ]; then
        printf '%s stage=%s name=%s\n' "$NOW" "$accel_stage" "$accel_name" >> "$D/nmxaccel-stage.log"
        sync
        LAST_ACCEL=$accel_stage
    fi
    start_step=$(/usr/bin/perl -e 'alarm 1; exec @ARGV' /usr/sbin/sysctl -n debug.nmxaccel_start_step 2>/dev/null)
    start_index=$(/usr/bin/perl -e 'alarm 1; exec @ARGV' /usr/sbin/sysctl -n debug.nmxaccel_start_index 2>/dev/null)
    start_key="${start_step:-}:${start_index:-}"
    if [ -n "$start_step" ] && [ "$start_key" != "$LAST_START" ]; then
        case "$start_step" in
            1) start_name='start-entry';;
            2) start_name='IOGraphicsAccelerator2-start-begin-family-sweep';;
            3) start_name='IOGraphicsAccelerator2-start-returned';;
            4) start_name='accelerator-registerService-begin';;
            5) start_name='accelerator-registerService-returned';;
            6) start_name='fan-worker-setup-begin';;
            7) start_name='fan-worker-setup-returned';;
            10) start_name='carrier-alloc-begin';;
            11) start_name='carrier-alloc-returned';;
            12) start_name='carrier-init-begin';;
            13) start_name='carrier-init-returned';;
            14) start_name='carrier-attach-begin';;
            15) start_name='carrier-attach-returned';;
            16) start_name='carrier-start-begin';;
            17) start_name='carrier-start-returned';;
            18) start_name='carrier-ready';;
            20) start_name='enableFromHook-begin';;
            21) start_name='enableFromHook-returned';;
            22) start_name='framebuffer-sweep-count-begin';;
            23) start_name='framebuffer-sweep-count-returned';;
            24) start_name='PhxAMDFB-matching-begin';;
            25) start_name='PhxAMDFB-matching-returned';;
            26) start_name='accelerator-sysctl-install-begin';;
            27) start_name='accelerator-sysctl-install-returned';;
            28) start_name='start-returning-true';;
            29) start_name='start-returning-false';;
            30) start_name='config-begin';;
            31) start_name='config-filled';;
            32) start_name='config-rejected';;
            *) start_name='unknown-start-substep';;
        esac
        printf '%s step=%s index=%s name=%s\n' "$NOW" "$start_step" "${start_index:--1}" "$start_name" >> "$D/nmxaccel-start.log"
        sync
        LAST_START=$start_key
    fi
    i=$((i + 1))
    [ $((i % 5)) -eq 0 ] && sync
    sleep 0.2
done
