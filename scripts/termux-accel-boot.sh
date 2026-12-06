#!/data/data/com.termux/files/usr/bin/sh
# termux-accel-boot - start acceld automatically at device boot.
#
# Install (requires the Termux:Boot app, and it must be launched once by hand
# after installation so Android grants it the boot broadcast):
#
#   mkdir -p ~/.termux/boot
#   cp scripts/termux-accel-boot.sh ~/.termux/boot/
#   chmod +x ~/.termux/boot/termux-accel-boot.sh
#
# Then also start the watchdog from here, so supervision survives a reboot.
#
# Why the sleep: at boot, $TMPDIR and the shared-tmp bind may not exist yet,
# and starting early produces a failure that looks like a daemon bug.  Waiting
# a moment costs nothing and removes a whole class of phantom reports.

set -u

# Post-boot settling time.  The boot broadcast can arrive before the Termux
# environment is fully up.
sleep 20

# Prefer the installed script; fall back to the checkout.
if command -v termux-accel-start >/dev/null 2>&1; then
    START=termux-accel-start
else
    START="$(cd "$(dirname "$0")/.." && pwd)/scripts/termux-accel-start.sh"
fi

"$START"

# Optional: supervision.  Uncomment to have the watchdog guard the daemon
# from boot as well.  It is left off by default because a watchdog that
# restarts things unattended is a decision the operator should make.
#
# if command -v termux-accel-watchdog >/dev/null 2>&1; then
#     nohup termux-accel-watchdog >/dev/null 2>&1 &
# fi
