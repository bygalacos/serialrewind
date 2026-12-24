#!/system/bin/sh
# KernelSU hot install: runs once the new files are live, without a reboot.
# service.sh stops the old watcher and starts the new one, which runs the first
# check and updates the card.
MODDIR="${0%/*}"
sh "$MODDIR/service.sh"
sleep 1

if pgrep -f "$MODDIR/bin/serialrewind --watch" >/dev/null 2>&1; then
    echo "✅ Service started"
else
    echo "❌ Service failed to start"
fi
exit 0
