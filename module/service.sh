#!/system/bin/sh
# Launch the serialrewind watcher. KernelSU runs this on every boot and again
# during every soft reboot.
# KernelSU exports KSU_MODULE to module scripts; the watcher inherits it, and
# `ksud module config` uses it to find this module when updating the card.
MODDIR="${0%/*}"
cd "$MODDIR" 2>/dev/null || exit 0

# avoid duplicate watchers
pkill -f "$MODDIR/bin/serialrewind --watch" 2>/dev/null

# start the event-driven watcher (rewinds each time sys.boot_completed is set
# to 1, and right away if it already is)
"$MODDIR/bin/serialrewind" --watch >/dev/null 2>&1 &
