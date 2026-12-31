#!/bin/sh
# a40_ui_guard.sh - keep a40_panel running as the player main UI when ui_mode=panel.
# ui_mode file: /data/a40_feat/ui_mode ("panel" | "native").
# Panel writes "native" itself on any clean exit (button/power long-press/combo), so an intentional
# exit is never fought; a crash (no clean exit) is restarted within ~3s.
BB=/xbin/busybox
MODE_F=/data/a40_feat/ui_mode
PIDF=/tmp/a40_ui_guard.pid
LOG=/data/a40_wifi/boot.log
PANEL_PIDF=/tmp/a40_panel.pid
PANEL_BIN=/system/etc/.a40_feat/bin/a40_panel

uptime_s() { $BB awk '{print int($1)}' /proc/uptime 2>/dev/null; }
say() { echo "$(uptime_s) ui-guard: $1" >> "$LOG" 2>/dev/null; }

if [ -f "$PIDF" ]; then
    OP=$($BB cat "$PIDF" 2>/dev/null | $BB tr -dc 0-9)
    if [ -n "$OP" ] && [ -d "/proc/$OP" ] && $BB tr '\0' ' ' < "/proc/$OP/cmdline" 2>/dev/null | $BB grep -q 'a40_ui_guard'; then
        exit 0
    fi
fi
echo "$$" > "$PIDF"

panel_running() {
    [ -f "$PANEL_PIDF" ] || return 1
    P=$($BB cat "$PANEL_PIDF" 2>/dev/null | $BB tr -dc 0-9)
    [ -n "$P" ] || return 1
    [ -d "/proc/$P" ] || return 1
    CMD=$($BB tr '\0' ' ' < "/proc/$P/cmdline" 2>/dev/null)
    case "$CMD" in *a40_panel*) return 0 ;; esac
    return 1
}

say "ui-guard started pid=$$"

# wait for fb + stock UI to be up (bounded)
W=0
while [ "$W" -lt 120 ]; do
    [ -e /dev/graphics/fb0 ] && break
    $BB sleep 2
    W=$((W + 2))
done

while true; do
    # keep web console alive (busybox httpd :8080)
    if [ ! -e /data/a40_feat/DISABLE_WEB ]; then
        if ! $BB ps w | $BB grep -v grep | $BB grep -q 'busybox httpd'; then
            say "httpd not running -> restarting"
            [ -x /system/etc/cfw_web/start_web.sh ] && $BB sh /system/etc/cfw_web/start_web.sh >/dev/null 2>&1
        fi
    fi
    if [ -e /data/a40_feat/DISABLE_PANEL_UI ]; then
        $BB sleep 20
        continue
    fi
    MODE=$($BB cat "$MODE_F" 2>/dev/null)
    if [ "$MODE" = "panel" ]; then
        if panel_running; then
            $BB sleep 3
        else
            # double-check after 2.5s so a restart (fw_put kill -> start) is never raced
            $BB sleep 2
            if [ "$($BB cat "$MODE_F" 2>/dev/null)" = "panel" ] && ! panel_running; then
                $BB sleep 1
                if ! panel_running; then
                    say "mode=panel and panel not running (confirmed) -> starting binary directly"
                    $BB setsid "$PANEL_BIN" </dev/null >/dev/null 2>&1 &
                    $BB sleep 5
                fi
            fi
        fi
    else
        $BB sleep 10
    fi
done
