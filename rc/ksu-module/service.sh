#!/system/bin/sh
MODDIR=${0%/*}
BIN="$MODDIR/bin/xreal_rc_phone"
CONF="$MODDIR/rc.conf"
LOG="/dev/xreal_rc_bridge.log"

MATCH="Xiaomi RC"
TARGET_IP="169.254.1.1"
TARGET_PORT="8769"
[ -f "$CONF" ] && . "$CONF"

# Wait for boot completion
while [ "$(getprop sys.boot_completed)" != "1" ]; do
    sleep 2
done

chmod 755 "$BIN" 2>/dev/null || true
killall xreal_rc_phone 2>/dev/null || true
nohup "$BIN" --match "$MATCH" --ip "$TARGET_IP" --port "$TARGET_PORT" >"$LOG" 2>&1 </dev/null &
