#!/system/bin/sh
# customize.sh - Magisk module installer hook

ui_print "- Installing VirtualTouchBridge v1.5.4 (Busybox-safe autostart + hardened dumpsys guard + dynamic vt_real)"

set_perm "$MODPATH/vtouch_daemon" 0 0 0755
set_perm "$MODPATH/vtouch_cursor.dex" 0 0 0644
set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/action.sh" 0 0 0755
set_perm "$MODPATH/uninstall.sh" 0 0 0755

ORIG_DUMPSYS=""
for cand in /system/bin/dumpsys.vt_real /data/adb/modules/vtouch_bridge/system/bin/dumpsys.vt_real /system/bin/dumpsys; do
    if [ -f "$cand" ] && [ -x "$cand" ]; then
        MAGIC=$(head -c 2 "$cand" 2>/dev/null)
        SIZE=$(wc -c < "$cand" 2>/dev/null)
        if [ "$MAGIC" != "#!" ] && [ -n "$SIZE" ] && [ "$SIZE" -gt 4096 ]; then
            ORIG_DUMPSYS="$cand"
            break
        fi
    fi
done

if [ -n "$ORIG_DUMPSYS" ]; then
    ui_print "- Preserving target binary as dumpsys.vt_real from: $ORIG_DUMPSYS"
    cp -f "$ORIG_DUMPSYS" "$MODPATH/system/bin/dumpsys.vt_real"
    set_perm "$MODPATH/system/bin/dumpsys" 0 0 0755
    set_perm "$MODPATH/system/bin/dumpsys.vt_real" 0 0 0755
else
    ui_print "! Warning: real /system/bin/dumpsys binary not found; skipping dumpsys guard overlay"
    rm -rf "$MODPATH/system"
fi

CONF="/data/adb/vtouch_bridge.conf"
if [ ! -f "$CONF" ]; then
    ui_print "- Creating default config: $CONF"
    cat << 'EOF' > "$CONF"
# VirtualTouchBridge configuration
WIDTH=1080
HEIGHT=2640
BUS="i2c"
PORT=39393
NAME="generic-touchscreen"
MOUSE="auto"
SENSITIVITY="1.5"
VIEWPORT="0,360,1080,2280"
AUTO_ROT=1
CURSOR="overlay"
CURSOR_PORT=39394
CURSOR_SIZE=36
IDLE_HIDE_SEC=5
START_MODE="touch"
TOUCH_COORDS="auto"
UNBIND_I2C_DRV="synaptics_ts_i2c"
UNBIND_I2C_DEV="59-0020"
REBIND_ON_STOP=1
EOF
    chmod 0644 "$CONF"
else
    ui_print "- Preserving existing config: $CONF"
fi

ui_print "- Note: Autostarts on boot via service.sh; tap 'Action' in Magisk to toggle; press Middle Mouse Button to switch Touch/Passthrough mode."
