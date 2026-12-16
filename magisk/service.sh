#!/system/bin/sh
# service.sh - Magisk late_start service: autostart VirtualTouchBridge after boot

MODDIR=${0%/*}
LOG="$MODDIR/vtouch_boot.log"

[ -f "$MODDIR/disable" ] && exit 0

i=0
while [ "$(getprop sys.boot_completed)" != "1" ] && [ "$i" -lt 180 ]; do
    sleep 1
    i=$((i + 1))
done

sleep 6
[ -f "$MODDIR/disable" ] && exit 0

{
    echo "$(date) Boot autostart triggered (boot_completed=$(getprop sys.boot_completed), wait=${i}s)"
    sh "$MODDIR/action.sh" start
} > "$LOG" 2>&1
