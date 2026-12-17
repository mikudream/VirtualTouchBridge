#!/system/bin/sh
# action.sh - Start, stop, or toggle VirtualTouchBridge (used by Magisk Action button and service.sh)

MODDIR=${0%/*}
DAEMON="$MODDIR/vtouch_daemon"
DEX="$MODDIR/vtouch_cursor.dex"
CONF="/data/adb/vtouch_bridge.conf"
RUNDIR="$MODDIR/run"
FLAG="$RUNDIR/running.flag"
CURSOR_WD_PID="$RUNDIR/cursor_wd.pid"
DAEMON_WD_PID="$RUNDIR/daemon_wd.pid"
LOG="$MODDIR/vtouch_bridge.log"
CLOG="$MODDIR/vtouch_cursor.log"
ROT_FILE="$RUNDIR/rotation"
DUMP_CACHE="/data/local/tmp/vtouch_dumpsys_display.cache"
DUMP_ACTIVE="/data/local/tmp/vtouch_dumpsys_display.active"
DUMP_REAL="/system/bin/dumpsys.vt_real"
[ -x "$DUMP_REAL" ] || DUMP_REAL="$MODDIR/system/bin/dumpsys.vt_real"

# Defaults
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

[ -f "$CONF" ] && . "$CONF"

find_daemon_pid() {
    set -- $(pidof vtouch_daemon 2>/dev/null)
    if [ -n "$1" ]; then
        echo "$1"
        return 0
    fi
    if [ -x /system/bin/pgrep ]; then
        /system/bin/pgrep -x vtouch_daemon 2>/dev/null | head -n 1
    fi
}

find_cursor_pid() {
    if [ -x /system/bin/pgrep ]; then
        /system/bin/pgrep -f '[V]TouchCursor' 2>/dev/null | head -n 1
    else
        pgrep -f '[V]TouchCursor' 2>/dev/null | head -n 1
    fi
}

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

stop_bridge() {
    echo "[VirtualTouchBridge] Stopping..."
    rm -f "$FLAG"

    for pf in "$DAEMON_WD_PID" "$CURSOR_WD_PID"; do
        if [ -f "$pf" ]; then
            wdpid=$(cat "$pf" 2>/dev/null)
            [ -n "$wdpid" ] && kill -TERM "$wdpid" 2>/dev/null
            rm -f "$pf"
        fi
    done

    kill_bridge_procs TERM
    sleep 1
    kill_bridge_procs KILL
    rm -f "$ROT_FILE" "$DUMP_ACTIVE" "$DUMP_CACHE" "$DUMP_CACHE".tmp.* 2>/dev/null
    rm -rf "$DUMP_CACHE.lock" 2>/dev/null

    if [ "$REBIND_ON_STOP" = "1" ] && [ -n "$UNBIND_I2C_DRV" ] && [ -n "$UNBIND_I2C_DEV" ]; then
        BIND_PATH="/sys/bus/i2c/drivers/$UNBIND_I2C_DRV/bind"
        DEV_LINK="/sys/bus/i2c/drivers/$UNBIND_I2C_DRV/$UNBIND_I2C_DEV"
        if [ ! -e "$DEV_LINK" ] && [ -w "$BIND_PATH" ]; then
            echo "$UNBIND_I2C_DEV" > "$BIND_PATH" 2>/dev/null
            echo "  Re-bound physical touch: $UNBIND_I2C_DRV/$UNBIND_I2C_DEV"
        fi
    fi

    echo "$(date) stopped via action.sh" >> "$LOG"
    echo "[VirtualTouchBridge] 已停用 (Stopped)"
}

start_bridge() {
    if [ ! -f "$DAEMON" ]; then
        echo "[VirtualTouchBridge] Missing binary: $DAEMON"
        exit 1
    fi

    chmod 755 "$DAEMON" 2>/dev/null
    [ -f "$DEX" ] && chmod 644 "$DEX" 2>/dev/null
    mkdir -p "$RUNDIR"

    echo "[VirtualTouchBridge] Starting..."

    # Unbind dead/competing physical touchscreen if configured
    if [ -n "$UNBIND_I2C_DRV" ] && [ -n "$UNBIND_I2C_DEV" ]; then
        UNBIND_PATH="/sys/bus/i2c/drivers/$UNBIND_I2C_DRV/unbind"
        DEV_LINK="/sys/bus/i2c/drivers/$UNBIND_I2C_DRV/$UNBIND_I2C_DEV"
        if [ -e "$DEV_LINK" ] && [ -w "$UNBIND_PATH" ]; then
            echo "$UNBIND_I2C_DEV" > "$UNBIND_PATH" 2>>"$LOG"
            echo "  Unbound physical touch: $UNBIND_I2C_DRV/$UNBIND_I2C_DEV"
        fi
    fi

    rm -f "$FLAG"
    for pf in "$DAEMON_WD_PID" "$CURSOR_WD_PID"; do
        if [ -f "$pf" ]; then
            wdpid=$(cat "$pf" 2>/dev/null)
            [ -n "$wdpid" ] && kill -TERM "$wdpid" 2>/dev/null
            rm -f "$pf"
        fi
    done

    kill_bridge_procs TERM
    sleep 1
    kill_bridge_procs KILL
    rm -f "$LOG" "$CLOG" "$ROT_FILE" "$DUMP_ACTIVE" "$DUMP_CACHE" "$DUMP_CACHE".tmp.*
    rm -rf "$DUMP_CACHE.lock"
    touch "$FLAG"

    # Launch detached VTouchCursor watchdog
    if [ "$CURSOR" = "overlay" ] || [ "$CURSOR" = "both" ]; then
        if [ -f "$DEX" ]; then
            setsid sh -c '
                MODDIR="$1"; DEX="$2"; CPORT="$3"; CSIZE="$4"; CLOG="$5"; FLAG="$6"; PIDF="$7"; ROTFILE="$8"
                echo "$$" > "$PIDF"
                while [ -f "$FLAG" ] && [ ! -f "$MODDIR/disable" ]; do
                    CLASSPATH="$DEX" app_process / VTouchCursor --port "$CPORT" --size "$CSIZE" --rotation-file "$ROTFILE" >> "$CLOG" 2>&1
                    [ -f "$FLAG" ] || break
                    echo "$(date) VTouchCursor exited ($?), restarting in 2s" >> "$CLOG"
                    sleep 2
                done
                rm -f "$PIDF"
            ' _ "$MODDIR" "$DEX" "$CURSOR_PORT" "$CURSOR_SIZE" "$CLOG" "$FLAG" "$CURSOR_WD_PID" "$ROT_FILE" </dev/null >/dev/null 2>&1 &
            sleep 1
        fi
    fi

    # Enable dumpsys-display guard and pre-warm cache once with a bounded call.
    # VTouchCursor deletes this cache whenever display topology changes.
    : > "$DUMP_ACTIVE"
    chmod 644 "$DUMP_ACTIVE" 2>/dev/null
    if [ -x "$DUMP_REAL" ] && [ ! -s "$DUMP_CACHE" ]; then
        TMP_CACHE="$DUMP_CACHE.tmp.$$"
        timeout 5 "$DUMP_REAL" display > "$TMP_CACHE" 2>/dev/null
        if [ "$?" -eq 0 ] && [ -s "$TMP_CACHE" ]; then
            chmod 644 "$TMP_CACHE" 2>/dev/null
            mv "$TMP_CACHE" "$DUMP_CACHE"
        else
            rm -f "$TMP_CACHE"
        fi
    fi

    EXTRA_ARGS="--mouse $MOUSE --sensitivity $SENSITIVITY --cursor $CURSOR --cursor-port $CURSOR_PORT --idle-hide $IDLE_HIDE_SEC --start-mode $START_MODE --coords $TOUCH_COORDS --rotation-file $ROT_FILE"
    [ -n "$VIEWPORT" ] && EXTRA_ARGS="$EXTRA_ARGS --viewport $VIEWPORT"
    [ "$AUTO_ROT" = "1" ] && EXTRA_ARGS="$EXTRA_ARGS --auto-rot"

    # Launch detached vtouch_daemon watchdog
    setsid sh -c '
        MODDIR="$1"; DAEMON="$2"; NAME="$3"; WIDTH="$4"; HEIGHT="$5"; BUS="$6"; PORT="$7"; EXTRA="$8"; LOG="$9"; FLAG="${10}"; PIDF="${11}"
        echo "$$" > "$PIDF"
        while [ -f "$FLAG" ] && [ ! -f "$MODDIR/disable" ]; do
            "$DAEMON" --name "$NAME" --width "$WIDTH" --height "$HEIGHT" --bus "$BUS" --port "$PORT" $EXTRA >> "$LOG" 2>&1
            [ -f "$FLAG" ] || break
            echo "$(date) vtouch_daemon exited ($?), restarting in 2s" >> "$LOG"
            sleep 2
        done
        rm -f "$PIDF"
    ' _ "$MODDIR" "$DAEMON" "$NAME" "$WIDTH" "$HEIGHT" "$BUS" "$PORT" "$EXTRA_ARGS" "$LOG" "$FLAG" "$DAEMON_WD_PID" </dev/null >/dev/null 2>&1 &

    w=0
    DPID=""
    while [ "$w" -lt 25 ]; do
        DPID=$(find_daemon_pid)
        [ -n "$DPID" ] && break
        sleep 0.2
        w=$((w + 1))
    done
    CPID=$(find_cursor_pid)
    if [ -n "$DPID" ]; then
        echo "[VirtualTouchBridge] 已启用 (Started)"
        echo "  daemon_pid=$DPID cursor_pid=${CPID:-none} idle_hide=${IDLE_HIDE_SEC}s"
        tail -n 3 "$LOG" 2>/dev/null
    else
        echo "[VirtualTouchBridge] 启动失败，请查看日志: $LOG"
        tail -n 10 "$LOG" 2>/dev/null
        rm -f "$FLAG" "$DUMP_ACTIVE"
        exit 1
    fi
}

case "${1:-toggle}" in
    start)
        start_bridge
        ;;
    stop)
        stop_bridge
        ;;
    toggle|*)
        if [ -f "$FLAG" ] || [ -n "$(find_daemon_pid)" ]; then
            stop_bridge
        else
            start_bridge
        fi
        ;;
esac
