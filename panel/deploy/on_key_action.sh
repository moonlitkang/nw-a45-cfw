#!/bin/sh

BB=/xbin/busybox
AMIXER=/system/bin/amixer
KEYD=/system/etc/.a40_feat/bin/a40_keyd
MENU=/system/etc/.a40_feat/bin/a40_panel
PANEL_PID=/tmp/a40_panel.pid
REC=/system/etc/.a40_feat/bin/a40_rec
LOG=/tmp/a40_keyd.log
SETT_DATA=/data/a40_feat/feat_settings.txt
SETT_CFW=/contents/CFW/feat_settings.txt

ACT="$1"
NOW=`$BB date '+%Y-%m-%d %H:%M:%S' 2>/dev/null`

log() {
    echo "[$NOW] $1" >> "$LOG"
}

get_amixer_val() {
    "$AMIXER" cget "numid=$1" 2>/dev/null | $BB awk -F '=' '/: values=/{print $2; exit}' | $BB tr -d ' \r\n'
}

read_cfg_val() {
    f="$SETT_DATA"
    [ -f "$SETT_CFW" ] && f="$SETT_CFW"
    [ -f "$f" ] || return
    $BB tr -d '\r' < "$f" | $BB awk -F '=' -v k="$1" '$1 == k {print $2; exit}' | $BB tr -d ' \t'
}

case "$ACT" in
    cycle_nc)
        CUR=`get_amixer_val 1`
        case "$CUR" in
            1|2|3|4)
                "$AMIXER" cset numid=1 5 >/dev/null 2>&1
                "$AMIXER" cset numid=2 2 >/dev/null 2>&1
                log "cycle_nc: $CUR -> 5 (ambient1)"
                ;;
            5|6|7)
                "$AMIXER" cset numid=1 0 >/dev/null 2>&1
                "$AMIXER" cset numid=2 0 >/dev/null 2>&1
                log "cycle_nc: $CUR -> 0 (off)"
                ;;
            *)
                "$AMIXER" cset numid=1 4 >/dev/null 2>&1
                "$AMIXER" cset numid=2 1 >/dev/null 2>&1
                log "cycle_nc: $CUR -> 4 (ainc)"
                ;;
        esac
        ;;
    screenshot)
        if $BB grep -q ' /contents ' /proc/mounts 2>/dev/null; then
            SDIR=/contents/CFW/screenshots
        else
            SDIR=/var/a40_screenshots
        fi
        $BB mkdir -p "$SDIR"
        STAMP=`$BB date '+%Y%m%d_%H%M%S' 2>/dev/null`
        OUT="$SDIR/shot_${STAMP}.bmp"
        if [ -x "$KEYD" ]; then
            "$KEYD" --screenshot "$OUT" >> "$LOG" 2>&1
            log "screenshot: saved $OUT (rc=$?)"
        else
            log "screenshot: ERROR missing $KEYD"
        fi
        ;;
    toggle_gain)
        CUR=`get_amixer_val 29`
        if [ "$CUR" = "1" ]; then
            "$AMIXER" cset numid=28 0 >/dev/null 2>&1
            "$AMIXER" cset numid=29 0 >/dev/null 2>&1
            log "toggle_gain: high(1) -> normal(0)"
        else
            "$AMIXER" cset numid=28 1 >/dev/null 2>&1
            "$AMIXER" cset numid=29 1 >/dev/null 2>&1
            log "toggle_gain: normal($CUR) -> high(1)"
        fi
        ;;
    toggle_lowlat)
        CUR=`get_amixer_val 40`
        if [ "$CUR" = "1" ]; then
            "$AMIXER" cset numid=40 0 >/dev/null 2>&1
            log "toggle_lowlat: low(1) -> normal(0)"
        else
            "$AMIXER" cset numid=40 1 >/dev/null 2>&1
            log "toggle_lowlat: normal($CUR) -> low(1)"
        fi
        ;;
    chg_toggle)
        DIAG=/sys/bus/i2c/devices/2-006b/diag_draw
        FW_NODE=/sys/bus/i2c/devices/2-006b/fully_weakly
        STOP_CMD=`read_cfg_val CHG_STOP_CMD`
        if [ -f /tmp/a40_chg_force_pause ]; then
            $BB rm -f /tmp/a40_chg_force_pause
            [ -w "$DIAG" ] && echo Q > "$DIAG" 2>/dev/null
            log "chg_toggle: resumed normal charging"
        else
            $BB touch /tmp/a40_chg_force_pause
            [ -w "$FW_NODE" ] && echo weakly > "$FW_NODE" 2>/dev/null
            if [ -n "$STOP_CMD" ] && [ "$STOP_CMD" != "WEAKLY_ONLY" ] && [ -w "$DIAG" ]; then
                echo "$STOP_CMD" > "$DIAG" 2>/dev/null
            fi
            log "chg_toggle: requested charging pause (cmd=${STOP_CMD:-WEAKLY_ONLY})"
        fi
        ;;
    toggle_rec)
        if [ -f /tmp/a40_rec.pid ]; then
            RPID=`$BB cat /tmp/a40_rec.pid 2>/dev/null | $BB tr -d ' \r\n'`
            if [ -n "$RPID" ] && [ -d "/proc/$RPID" ]; then
                kill "$RPID" 2>/dev/null
                log "toggle_rec: stopped binaural recorder pid=$RPID"
                exit 0
            fi
        fi
        if [ -x "$REC" ]; then
            $BB setsid "$REC" </dev/null >/dev/null 2>&1 &
            log "toggle_rec: started binaural stealth recorder"
        else
            log "toggle_rec: ERROR missing $REC"
        fi
        ;;
    spotify_playpause)
        /system/etc/.a40_feat/a40_spotify.sh key playpause
        log "spotify_playpause"
        ;;
    spotify_next)
        /system/etc/.a40_feat/a40_spotify.sh key next
        log "spotify_next"
        ;;
    spotify_prev)
        /system/etc/.a40_feat/a40_spotify.sh key prev
        log "spotify_prev"
        ;;
    ytm_playpause)
        /system/etc/.a40_feat/a40_ytm.sh key playpause
        log "ytm_playpause"
        ;;
    ytm_next)
        /system/etc/.a40_feat/a40_ytm.sh key next
        log "ytm_next"
        ;;
    ytm_prev)
        /system/etc/.a40_feat/a40_ytm.sh key prev
        log "ytm_prev"
        ;;
    open_menu|open_panel)
        # 用户主动组合键开/关面板 -> 同步 ui_mode，避免 ui_guard 与用户意图打架
        if [ -f "$PANEL_PID" ]; then
            PPID2=`$BB cat "$PANEL_PID" 2>/dev/null | $BB tr -d ' \r\n'`
            if [ -n "$PPID2" ] && [ -d "/proc/$PPID2" ]; then
                # 只有「真的活着的 a40_panel」才当成已打开去关它；僵尸(Z)/死(X)/pid 被复用
                # 会让面板再也打不开（旧逻辑 kill 僵尸无效还直接 exit），这里判掉
                PST=`$BB cat "/proc/$PPID2/stat" 2>/dev/null | $BB sed 's/.*) //' | $BB cut -c1`
                PCMD=`$BB tr '\0' ' ' < "/proc/$PPID2/cmdline" 2>/dev/null`
                case "$PCMD" in
                    *a40_panel*) ;;
                    *) PST="dead" ;;
                esac
                case "$PST" in
                    Z|X|T|dead|"") ;;
                    *)
                        # 先 SIGTERM 让面板走完整清理（停流 + 还原 mixer + 放开 wake_lock），
                        # 最多等 4s；只有还赖着不走才 SIGKILL（以前 400ms 就 -9，退出清理被打断）
                        kill "$PPID2" 2>/dev/null
                        WI=0
                        PST2="$PST"
                        while [ "$WI" -lt 40 ]; do
                            $BB usleep 100000 2>/dev/null
                            PST2=`$BB cat "/proc/$PPID2/stat" 2>/dev/null | $BB sed 's/.*) //' | $BB cut -c1`
                            case "$PST2" in Z|X|"") break ;; esac
                            WI=$((WI + 1))
                        done
                        case "$PST2" in
                            Z|X|"") ;;
                            *) kill -9 "$PPID2" 2>/dev/null; WI=$((WI + 100)) ;;
                        esac
                        echo native > /data/a40_feat/ui_mode 2>/dev/null
                        log "open_panel: closed running panel pid=$PPID2 waited=${WI}00ms state=$PST2"
                        exit 0
                        ;;
                esac
                log "open_panel: stale pid=$PPID2 state=$PST ignored"
            fi
        fi
        if [ -x "$MENU" ]; then
            echo panel > /data/a40_feat/ui_mode 2>/dev/null
            $BB setsid "$MENU" </dev/null >/dev/null 2>&1 &
            log "open_panel: launched walkman panel"
        else
            log "open_panel: binary not found at $MENU"
        fi
        ;;
    none|"")
        ;;
    *)
        log "unknown action: $ACT"
        ;;
esac
