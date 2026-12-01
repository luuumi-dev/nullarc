#!/bin/bash
# phxwake-stabilized.sh — post-wake GPU bring-up + compositor surface refresh.
# Based on MECHREVO tools/phxwake/phxwake.sh. Adds, after the wake gate + resume:
#   nvaccel_vm_sticky=1  (keep surface VRAM across dealloc/alloc)
#   nvaccelfb=3          (re-register heads + RE-DELIVER mode change so WindowServer re-imports
#                         composite/capture IOSurfaces against the post-hibernation GPU page tables;
#                         nvaccelfb=9 alone only closes open mode changes + re-enables, leaving stale
#                         surface mappings that abort MetalIOSurfaceBacking::PrepareForUse in capture passes)
#   phxfb_dbuf=1 / phxfb_timing=1  (re-arm vsync + detailed timing, reset at every boot/wake)
# Ordered so the refresh completes before WindowServer's timer-driven capture passes run.
export HOME=/Users/Shared; G=/Users/Shared/gpu; P=$G/phxctl/phxctl
exec >>/var/log/phxwake.log 2>&1
echo "== $(date '+%F %T') wake (stabilized)"
[ -e $G/phxboot-off ] && { echo "GPU off (kill switch): nothing to do"; exit 0; }
ioreg -rc NMXAccel -d0 | grep -q NMXAccel || { echo "no accelerator: nothing to do"; exit 0; }
v=$($P regs 0x2004 | awk '{print $2}')
if [ "$v" != "0x00000000" ]; then echo "GPU still up (GRBM_STATUS $v): nothing to do"; exit 0; fi
t0=$(date +%s)
MC=1 CS=1 ADOPT=1 GFX=1 AG=1 bash $G/full.sh kiqsched | grep -E "^compute:|^gfx:|adopt"
killall shutdown 2>/dev/null          # full.sh arms a reboot in case the bring-up hangs the bus
sysctl -w debug.phxbos_flush=0 >/dev/null 2>&1
sysctl -w debug.nvaccel_vm_sticky=1 >/dev/null 2>&1
sysctl -w debug.phxfb_wake=1 >/dev/null 2>&1      # open the IOFramebuffer paging gate
sysctl -w debug.nvaccelfb=9 >/dev/null 2>&1       # close open mode changes + enable accelerator
sysctl -w debug.nvaccelfb=3 >/dev/null 2>&1       # re-register + re-deliver mode change (refresh surfaces)
sysctl -w debug.phxfb_dbuf=1 >/dev/null 2>&1      # vsync back on
sysctl -w debug.phxfb_timing=1 >/dev/null 2>&1
# what the boot does after the bring-up (gpuclk.sh): clock cap and clock gating
$P smu 0x1b 800 | tail -1
if [ -x /usr/local/libexec/gpucg.sh ] && [ ! -e $G/gpucg-off ]; then /usr/local/libexec/gpucg.sh all; fi
echo "done in $(( $(date +%s) - t0 )) s: GRBM_STATUS $($P regs 0x2004 | awk '{print $2}'), frames $(sysctl -n debug.nvaccel_iop_ok)"