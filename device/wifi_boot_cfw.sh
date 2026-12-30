#!/bin/sh
# Persistent WiFi + Web boot orchestrator for NW-A45 official V1.10
BB=/xbin/busybox
LOG=/data/a40_wifi/boot.log
A40W=/system/etc/cfw_wifi/a40_wifi.sh
WEBS=/system/etc/cfw_web/start_web.sh

$BB mkdir -p /data/a40_wifi /data/a40_web
export PATH=/xbin:/bin:/sbin:/usr/bin:/usr/sbin:/system/bin:/system/usr/bin:/system/vendor/sony/bin
export LD_LIBRARY_PATH=/system/lib:/system/vendor/sony/lib

say() { echo "$(cat /proc/uptime 2>/dev/null | awk '{print $1}') $1" >> "$LOG"; }

# keyd input guard (2026-12-31): at cold boot keyd (buildinfo.sh ~22s) can start before icx_key
# registers /dev/input/event4 -> it only holds event0 (power key) and the side-key combo
# (HOLD + PREV + NEXT) never opens the panel. Guard keeps keyd attached to event0+event4.
GUARD=/system/etc/cfw_web/a40_keyd_guard.sh
if [ -x "$GUARD" ] && [ ! -e /data/a40_feat/DISABLE_KEYD ]; then
    $BB setsid /bin/sh "$GUARD" </dev/null >/dev/null 2>&1 &
    say "keyd guard started"
fi

if [ -e /data/a40_wifi/DISABLE_WIFI ]; then
    say "WiFi boot skipped: DISABLE_WIFI flag exists"
    exit 0
fi

# Wait a bit for system services and WMT/BT init to settle
$BB sleep 18
say "=== wifi_boot_cfw start ==="
# start the web console early so 8080 is already listening even while WiFi is still coming up
if [ -f "$WEBS" ] && [ ! -e /data/a40_web/DISABLE_WEB ]; then
    /bin/sh "$WEBS" >> "$LOG" 2>&1
    say "start_web.sh invoked (early)"
fi

ok=0
for n in 1 2 3 4 5 6; do
    say "attempt $n: calling a40_wifi.sh on"
    /bin/sh "$A40W" on >> "$LOG" 2>&1
    # wait up to 16s for CONNECTED + IP
    i=0
    while [ "$i" -lt 8 ]; do
        i=$((i + 1))
        $BB sleep 2
        st=$(/bin/sh "$A40W" status 2>/dev/null)
        echo "$st" | $BB grep -q '"state":"CONNECTED"' || continue
        echo "$st" | $BB grep -q '"ip":"[0-9]' || continue
        say "WiFi CONNECTED on attempt $n: $st"
        ok=1
        break
    done
    [ "$ok" = "1" ] && break
    say "attempt $n not connected yet (status: $(/bin/sh "$A40W" status 2>/dev/null)), resetting and retrying..."
    /bin/sh "$A40W" off >> "$LOG" 2>&1
    $BB sleep 4
done

if [ "$ok" != "1" ]; then
    say "WiFi failed to connect after 6 attempts; last wifi.log lines below"
    tail -20 /tmp/a40_wifi/wifi.log >> "$LOG" 2>/dev/null
fi

# Start Web console once network setup settled (start_web.sh itself is idempotent)
if [ -f "$WEBS" ] && [ ! -e /data/a40_web/DISABLE_WEB ]; then
    /bin/sh "$WEBS" >> "$LOG" 2>&1
    say "start_web.sh invoked"
fi
exit 0
