#!/system/bin/sh
# serialrewind installer. KernelSU prints the module name and author itself.

PROP="$MODPATH/module.prop"
OLDPROP="/data/adb/modules/serialrewind/module.prop"
NEW="$(grep_prop version "$PROP") ($(grep_prop versionCode "$PROP"))"

[ "$KSU" = "true" ] || abort "❌ KernelSU required"
[ "$ARCH" = "arm64" ] || abort "❌ Unsupported architecture: ${ARCH:-unknown}"
[ "${API:-0}" -ge 26 ] || abort "❌ Android 8.0 or later required"
[ -s "$MODPATH/bin/serialrewind" ] || abort "❌ Invalid package: binary missing"

if [ -f "$OLDPROP" ]; then
    ui_print "- Previous version: $(grep_prop version "$OLDPROP") ($(grep_prop versionCode "$OLDPROP"))"
fi
ui_print "- Version: $NEW"
ui_print "- KernelSU: ${KSU_VER:-unknown} (${KSU_VER_CODE:-unknown})"
ui_print "- Android: $(getprop ro.build.version.release) (API $API)"

set_perm_recursive "$MODPATH/bin" 0 0 0755 0755

# start right away where KernelSU supports it
if [ "$KSU_HAS_HOT_INSTALL" = "true" ]; then
    export MODULE_HOT_INSTALL_REQUEST=true
    export MODULE_HOT_RUN_SCRIPT=hotinstall.sh
else
    ui_print "⚠️ Reboot required"
fi
