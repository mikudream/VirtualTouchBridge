#!/system/bin/sh
# uninstall.sh - cleanup when VirtualTouchBridge Magisk module is removed

MODDIR=${0%/*}
CONF="/data/adb/vtouch_bridge.conf"
RUNDIR="$MODDIR/run"
UNBIND_I2C_DRV="synaptics_ts_i2c"
UNBIND_I2C_DEV="59-0020"
[ -f "$CONF" ] && . "$CONF"

rm -f "$RUNDIR/running.flag"
rm -f "$RUNDIR/rotation" "$RUNDIR/rotation.tmp"
rm -f "/data/local/tmp/vtouch_dumpsys_display.active" "/data/local/tmp/vtouch_dumpsys_display.cache" "/data/local/tmp/vtouch_dumpsys_display.cache.tmp."* 2>/dev/null
rm -rf "/data/local/tmp/vtouch_dumpsys_display.cache.lock" 2>/dev/null
for pf in "$RUNDIR/daemon_wd.pid" "$RUNDIR/cursor_wd.pid"; do
    if [ -f "$pf" ]; then
        wdpid=$(cat "$pf" 2>/dev/null)
        [ -n "$wdpid" ] && kill -TERM "$wdpid" 2>/dev/null
        rm -f "$pf"
    fi
done

kill_bridge_procs() {
    sig="$1"
    for p in $(pidof vtouch_daemon 2>/dev/null); do
        kill -"$sig" "$p" 2>/dev/null
    done
    if [ -x /system/bin/pkill ]; then
        /system/bin/pkill -"$sig" -x vtouch_daemon 2>/dev/null
        /system/bin/pkill -"$sig" -f '[V]TouchCursor' 2>/dev/null
    else
        pkill -"$sig" -f '[V]TouchCursor' 2>/dev/null
    fi
}

kill_bridge_procs TERM
sleep 1
kill_bridge_procs KILL

if [ -n "$UNBIND_I2C_DRV" ] && [ -n "$UNBIND_I2C_DEV" ]; then
    BIND_PATH="/sys/bus/i2c/drivers/$UNBIND_I2C_DRV/bind"
    DEV_LINK="/sys/bus/i2c/drivers/$UNBIND_I2C_DRV/$UNBIND_I2C_DEV"
    if [ ! -e "$DEV_LINK" ] && [ -w "$BIND_PATH" ]; then
        echo "$UNBIND_I2C_DEV" > "$BIND_PATH" 2>/dev/null
    fi
fi
