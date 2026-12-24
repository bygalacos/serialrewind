#!/system/bin/sh
# KernelSU "Action" button: run one rewind pass, print the report, update the card.
MODDIR="${0%/*}"
cd "$MODDIR" 2>/dev/null || exit 1
echo "serialrewind $(sed -n 's/^version=//p' module.prop)"

# the watcher exits when the module is disabled or marked for removal; bring it
# back if that was undone
if [ ! -e remove ] && [ ! -e disable ] && \
   ! pgrep -f "$MODDIR/bin/serialrewind --watch" >/dev/null 2>&1; then
    "$MODDIR/bin/serialrewind" --watch >/dev/null 2>&1 &
    sleep 1
    echo "⚠️ Service was not running, restarted"
fi
echo ""
"$MODDIR/bin/serialrewind" --card
