#!/bin/sh
# a40_keyd_guard.sh - keep a40_keyd holding /dev/input/event4 (icx_key: HOLD/PREV/NEXT/VOL/PLAY)
#
# Why: buildinfo.sh launches a40_keyd at ~uptime 22s. On a cold boot icx_key (event4) may not
# be registered yet (or the fd is dropped), so keyd ends up with only event0 (mtk-kpd: power key).
# The side keys then never reach keyd -> HOLD + PREV + NEXT combo cannot open the panel
# ("进不去界面").  This guard restarts keyd when event4 is missing, and keeps a single instance.
BB=/xbin/busybox
LOG=/data/a40_wifi/boot.log
KEYD=/system/etc/.a40_feat/bin/a40_keyd
KEYD_PIDF=/tmp/a40_keyd.pid

say() { echo "$(cat /proc/uptime 2>/dev/null | awk '{print $1}') keyd-guard: $1" >> "$LOG" 2>/dev/null; }

keyd_pids() { ps | $BB grep 'a40_feat/bin/a40_keyd' | $BB grep -v grep | $BB awk '{print $2}'; }
has_ev4() { $BB ls -l "/proc/$1/fd" 2>/dev/null | $BB grep -q 'event4'; }
uptime_s() { $BB awk '{print int($1)}' /proc/uptime 2>/dev/null; }

start_keyd() {
    $BB setsid "$KEYD" --daemon </dev/null >/dev/null 2>&1 &
    $BB sleep 2
    NEW=$(keyd_pids | $BB head -n 1)
    if [ -n "$NEW" ] && has_ev4 "$NEW"; then
        say "started keyd pid=$NEW event0+event4 ok"
    else
        say "started keyd pid=$NEW but event4 MISSING"
    fi
}

restart_keyd() {
    for p in $(keyd_pids); do kill "$p" 2>/dev/null; done
    $BB sleep 1
    for p in $(keyd_pids); do kill -9 "$p" 2>/dev/null; done
    start_keyd
}

# single instance of the guard itself (busybox ps does not show script args, use a pidfile)
GPIDF=/tmp/a40_keyd_guard.pid
if [ -f "$GPIDF" ]; then
    OLDG=$(cat "$GPIDF" 2>/dev/null)
    if [ -n "$OLDG" ] && [ -d "/proc/$OLDG" ] && $BB tr '\0' ' ' < "/proc/$OLDG/cmdline" 2>/dev/null | $BB grep -q 'a40_keyd_guard'; then
        exit 0
    fi
fi
echo "$$" > "$GPIDF"

say "guard started pid=$$"
# start panel UI supervisor (replaces stock UI when /data/a40_feat/ui_mode=panel)
if [ -f /system/etc/cfw_web/a40_ui_guard.sh ] && [ ! -e /data/a40_feat/DISABLE_PANEL_UI ]; then
    $BB setsid /xbin/busybox sh /system/etc/cfw_web/a40_ui_guard.sh </dev/null >/dev/null 2>&1 &
fi
$BB sleep 5

while true; do
    # keep the web console (busybox httpd :8080) alive too: if it died, "设备在局域网却显示未连接"
    if [ ! -e /data/a40_feat/DISABLE_WEB ] && [ "$(uptime_s)" -gt 30 ]; then
        if ! $BB ps w | $BB grep -v grep | $BB grep -q 'busybox httpd'; then
            say "httpd not running -> restarting via start_web.sh"
            [ -x /system/etc/cfw_web/start_web.sh ] && $BB sh /system/etc/cfw_web/start_web.sh >/dev/null 2>&1
        fi
    fi
    if [ -e /data/a40_feat/DISABLE_KEYD ]; then
        $BB sleep 60
        continue
    fi
    if [ -e /dev/input/event4 ]; then
        PIDS=$(keyd_pids)
        if [ -n "$PIDS" ]; then
            ok=0
            for p in $PIDS; do has_ev4 "$p" && ok=1; done
            if [ "$ok" = "0" ]; then
                say "event4 not held by keyd (pids: $PIDS) -> restarting"
                restart_keyd
            fi
        else
            # buildinfo.sh starts keyd at ~22s; only start one ourselves after that window
            if [ "$(uptime_s)" -gt 60 ]; then
                say "no keyd running (uptime > 60s) -> starting"
                start_keyd
            fi
        fi
    fi
    $BB sleep 20
done
