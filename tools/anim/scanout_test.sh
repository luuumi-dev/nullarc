#!/bin/bash
# scanout_test.sh — переключает путь вывода кадра и снимает замеры при ДВИЖЕНИИ КУРСОРА (требование Goal: без движения
# экран почти не перерисовывается и цифры ничего не значат).
#
# usage:
#   scanout_test.sh cpu       [secs] — штатный CPU-путь kext'а (артефактов нет; дефолт после ребута)
#   scanout_test.sh cpu-bar   [secs] — CPU-копия в carve-out через BAR (write-combining), базовая линия ~28 мс
#   scanout_test.sh dirty     [secs] — CPU-копия только изменившихся строк (debug.nvaccel_dirty=1)
#   scanout_test.sh cpu-cache [secs] — CPU-копия в carve-out через write-back маппинг (debug.phxfb_cache=1), ~1.4 мс
#   scanout_test.sh cpdma     [secs] — копия через CP DMA (nvmtl_cpdma.c), без RADV
#   scanout_test.sh cpdma-l2  [secs] — то же + ACQUIRE_MEM (GL2_INV|GL2_WB) перед цепочкой (NVMTL_CPDMA_BARRIER=1)
#   scanout_test.sh vsync     [secs] — GPU-копия + flip по VBL (NVMTL_CPDMA_VSYNC=1)
#   scanout_test.sh radv      [secs] — копия через Vulkan/RADV (nvmtl_scanout.c), нужен рестарт WindowServer
#   scanout_test.sh cursor          — аппаратный курсор HUBP0 вместо софтверного в кадре (debug.phxfb_cursor=1)
#   scanout_test.sh off             — вернуть CPU-путь и снять переключатели
#
# Запускать на самом ноуте (нужны debug.phxfb_* и GUI-сессия).
set -u
here=$(cd "$(dirname "$0")" && pwd)
mode=${1:-cpu}
secs=${2:-10}

# Every mode starts from a known state. A switch left over from the previous run (cache, dirty, cursor, carveout)
# silently turns the measurement into another backend than the one in the label.
reset_flags() {
    sudo -n sysctl -w debug.phxfb_gpucopy=0 >/dev/null 2>&1 || true
    sudo -n sysctl -w debug.nvaccel_dirty=0 >/dev/null 2>&1 || true
    sudo -n sysctl -w debug.phxfb_cache=0 >/dev/null 2>&1 || true
    sudo -n sysctl -w debug.phxfb_cursor=0 >/dev/null 2>&1 || true
    sudo -n sysctl -w debug.phxfb_carveout=0 >/dev/null 2>&1 || true
}
reset_flags

case "$mode" in
  cpu)
    sudo -n sysctl -w debug.phxfb_gpucopy=0 >/dev/null
    ;;
  cpu-cache)
    # Write-back CPU mapping of the carve-out instead of the write-combining BAR window. The mapping is built inside
    # setCarveOut, so carve-out has to go 0 -> 1 for the new attribute to take effect.
    sudo -n sysctl -w debug.phxfb_gpucopy=0 >/dev/null
    sudo -n sysctl -w debug.phxfb_carveout=0 >/dev/null
    sudo -n sysctl -w debug.phxfb_cache=1 >/dev/null
    sleep 1
    sudo -n sysctl -w debug.phxfb_carveout=1 >/dev/null
    ;;
  cpu-bar)
    # The same CPU copy through the write-combining BAR window — the baseline the cache mode is compared against.
    sudo -n sysctl -w debug.phxfb_gpucopy=0 >/dev/null
    sudo -n sysctl -w debug.phxfb_carveout=0 >/dev/null
    sudo -n sysctl -w debug.phxfb_cache=0 >/dev/null
    sleep 1
    sudo -n sysctl -w debug.phxfb_carveout=1 >/dev/null
    ;;
  cpdma)
    sudo -n sysctl -w debug.phxfb_carveout=1 >/dev/null
    sleep 1
    sudo -n sysctl -w debug.phxfb_gpucopy=1 >/dev/null
    ;;
  cpdma-l2)
    # Same copy plus ACQUIRE_MEM (GL2_INV|GL2_WB) before the chain: the plugin reads the flag once when it opens, so
    # WindowServer has to be restarted with the variable in its environment.
    sudo -n launchctl setenv NVMTL_CPDMA_BARRIER 1
    sudo -n launchctl kickstart -k system/com.apple.WindowServer
    sleep 6
    sudo -n sysctl -w debug.phxfb_carveout=1 >/dev/null
    sleep 1
    sudo -n sysctl -w debug.phxfb_gpucopy=1 >/dev/null
    ;;
  dirty)
    # CPU copy, but only the rows that changed since the previous frame: a pointer move pushes a few dozen rows through
    # the BAR instead of the whole 20 MB frame. The scan-out still comes from the carve-out, so its switch is on.
    sudo -n sysctl -w debug.phxfb_carveout=1 >/dev/null
    sleep 1
    sudo -n sysctl -w debug.nvaccel_dirty=1 >/dev/null
    ;;
  vsync)
    # GPU copy with the flip aligned to the VBL tick: the swap lands on a frame boundary instead of mid-scan.
    sudo -n launchctl setenv NVMTL_CPDMA_VSYNC 1
    sudo -n launchctl kickstart -k system/com.apple.WindowServer
    sleep 6
    sudo -n sysctl -w debug.phxfb_carveout=1 >/dev/null
    sleep 1
    sudo -n sysctl -w debug.phxfb_gpucopy=1 >/dev/null
    ;;
  cursor)
    # Hardware cursor: the kext takes over HUBP0's cursor plane instead of letting WindowServer bake the pointer into
    # the frame. WindowServer loads the image at startup, so a restart is needed for the switch to take effect.
    sudo -n sysctl -w debug.phxfb_cursor=1 >/dev/null
    sudo -n launchctl kickstart -k system/com.apple.WindowServer
    sleep 6
    ;;
  radv)
    # Expected to fail: the Vulkan back end imports the carve-out through VK_EXT_external_memory_host, which only takes
    # a host pointer — and that pointer is the BAR window, not the RAM DCN scans (FACTS 18). Kept only to confirm the
    # hypothesis; the working GPU path is cpdma.
    echo "NOTE: radv back end cannot reach the carve-out (host-pointer import only) — expect a frozen picture" >&2
    # WindowServer is a system-domain job; a plain `launchctl setenv` from the user session would not reach it.
    sudo -n launchctl setenv NVMTL_SCANOUT_PATH radv
    sudo -n launchctl kickstart -k system/com.apple.WindowServer
    sleep 6
    sudo -n sysctl -w debug.phxfb_carveout=1 >/dev/null
    sleep 1
    sudo -n sysctl -w debug.phxfb_gpucopy=1 >/dev/null
    ;;
  off)
    sudo -n sysctl -w debug.phxfb_gpucopy=0 >/dev/null
    sudo -n sysctl -w debug.phxfb_carveout=0 >/dev/null
    sudo -n sysctl -w debug.phxfb_cache=0 >/dev/null
    sudo -n sysctl -w debug.phxfb_cursor=0 >/dev/null
    sudo -n sysctl -w debug.nvaccel_dirty=0 >/dev/null
    sudo -n launchctl unsetenv NVMTL_SCANOUT_PATH 2>/dev/null
    sudo -n launchctl unsetenv NVMTL_CPDMA_BARRIER 2>/dev/null
    sudo -n launchctl unsetenv NVMTL_CPDMA_VSYNC 2>/dev/null
    echo "CPU path restored"
    exit 0
    ;;
  *)
    echo "usage: $0 cpu|cpdma|cpdma-l2|radv|cursor|off [seconds]" >&2
    exit 2
    ;;
esac

sleep 2
echo "== $mode =="
sysctl -n debug.phxfb_gpucopy debug.phxfb_carveout | paste -sd'/' - | sed 's/^/gpucopy\/carveout: /'
# A missing phxfb_cache means the new PhxAccel did not load (aux KC not rebuilt or kext not approved yet), and a
# missing phxfb_carveout means PhxAMDFB did not come up at all.
if ! sysctl -n debug.phxfb_cache >/dev/null 2>&1; then
  echo "WARNING: debug.phxfb_cache is missing — PhxAccel from this build is not loaded" >&2
fi
"$here/bench_scanout.sh" "$secs" "$mode"
# Copy cost as the kext measured it, before `off` clears the switches.
echo "iop copy: $(sysctl -n debug.nvaccel_iop_copy_us 2>/dev/null || echo -) us" \
     "wb: $(sysctl -n debug.nvaccel_iop_wb_copy_us 2>/dev/null || echo -) us" \
     "dirty rows: $(sysctl -n debug.nvaccel_dirty_rows 2>/dev/null || echo -)"
echo "-- /tmp/nvmtl.cpdma --";  head -4 /tmp/nvmtl.cpdma 2>/dev/null
echo "-- /tmp/nvmtl.scanout --"; head -3 /tmp/nvmtl.scanout 2>/dev/null

# For the two GPU back ends a frozen picture is the expected failure mode, so make it explicit: the plugins count their
# landed copies, and the numbers not moving means the frame never reached the carve-out (see FACTS 9–12).
case "$mode" in
  cpdma|cpdma-l2|radv)
    stat_file=/tmp/nvmtl.cpdma
    [ "$mode" = radv ] && stat_file=/tmp/nvmtl.scanout
    c0=$(awk '/^copies /{print $2}' "$stat_file" 2>/dev/null || echo 0)
    sleep 2
    c1=$(awk '/^copies /{print $2}' "$stat_file" 2>/dev/null || echo 0)
    if [ "${c1:-0}" = "${c0:-0}" ]; then
      echo "WARNING: $mode did not land a single copy in 2 s — GPU destination is not reachable (FACTS 9-12)" >&2
    fi
    ;;
esac

# Never leave an experimental path in front of the panel: if the copy does not land, the display stays frozen until
# the next successful copy, and `off` puts HUBP back on the plain framebuffer where the kext copies by CPU.
"$here/scanout_test.sh" off >/dev/null
echo "restored CPU path"
