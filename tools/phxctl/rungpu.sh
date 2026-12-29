#!/bin/bash
# Retry the one-shot framebuffer claim. Only a healthy boot renews it.
set -eu
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
G=/Users/Shared/gpu
if [ -e /var/db/phxboot.pending ]; then
    echo "GPU boot check still pending. Wait for /var/log/phxboot.log to finish." >&2
    exit 1
fi
if [ "$(sysctl -n debug.phxfb_gpucopy 2>/dev/null || true)" = 1 ] &&
   [ ! -e "$G/phxboot-off" ] && nvram phxfb-boot 2>/dev/null | grep -Eq '[[:space:]]1$'; then
    echo "GPU is active and armed for the next boot."
    exit 0
fi
echo "GPU retry requires a reboot. Save your work. Press Return to reboot or Ctrl-C to cancel."
read -r answer
sudo -v
sudo test ! -e /var/db/phxboot.pending
sudo touch "$G/phxboot-m2"
sudo nvram phxfb-boot=1
sudo nvram IONVRAM-FORCESYNCNOW-PROPERTY=phxfb
sudo nvram phxfb-boot | grep -Eq '[[:space:]]1$'
sudo rm -f "$G/phxboot-off"
sync
sudo shutdown -r now
