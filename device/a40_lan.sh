#!/xbin/busybox sh
# a40_lan.sh - LAN music streaming module for NW-A45 web console
# Plays raw PCM streamed from a45_bridge.py (PC) via wget | aplay -> ALSA hw:0,1
#
# Optimized 2026-12-31 (v2, target < 200ms end-to-end):
#  - zero-fork state reads (rd(): IFS read into a global, no `readf` command-substitution subshell)
#  - single-pass query-string parser: awk emits "key<TAB>value" lines, read+eval assigns (no quoting bugs)
#  - single-process mixer helper /system/etc/cfw_web/bin/a40_mix (writes only changed controls)
#  - stop_stream: no fixed sleep; waits on /proc/<pid> only; no pkill forks
#  - busy flag is a 1-byte file ([ -s ]), cleared with `: >` instead of rm
#  - status_json: one date call shared with the action (NOW), shell-builtin JSON escaping
#  - playback holds wake_lock a40_lan_play; released on pause/stop/end
#  - pause keeps mixer applied (resume is instant); stop/end restore stock mixer (in background)

BB=/xbin/busybox
BBW=/system/etc/cfw_web/bin/busybox
AMIXER=/system/bin/amixer
MIX=/system/etc/cfw_web/bin/a40_mix
APLAY=/system/bin/aplay
D=/data/a40_lan
T=/tmp/a40_lan
[ -d "$D" ] || $BB mkdir -p "$D" 2>/dev/null
[ -d "$T" ] || $BB mkdir -p "$T" 2>/dev/null

ACTION="$1"
POST_BODY=""
if [ "${REQUEST_METHOD:-GET}" = "POST" ] && [ -n "${CONTENT_LENGTH:-}" ] && [ "$CONTENT_LENGTH" -gt 0 ] 2>/dev/null; then
    POST_BODY=`$BB head -c "$CONTENT_LENGTH"`
fi
# fork-free log: timestamp = uptime seconds
log() { read -r _up _ < /proc/uptime 2>/dev/null; echo "[up ${_up%%.*}] $*" >> "$D/lan.log" 2>/dev/null; }
jsonh() { printf "Content-Type: application/json; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"; }
# shell-only JSON string escape -> result in $_j (no forks)
jesc() {
    _j="$1"
    _j="${_j//\\/\\\\}"
    _j="${_j//\"/\\\"}"
    _j="${_j//	/\\t}"
}
# rd <file> [default] -> sets _rdv (no subshell, no fork)
rd() { IFS= read -r _rdv < "$1" 2>/dev/null || _rdv="$2"; [ -n "$_rdv" ] || _rdv="$2"; }
is_int() { case "$1" in ''|*[!0-9]*) return 1 ;; *) return 0 ;; esac; }
pid_alive() { [ -n "$1" ] && [ -d "/proc/$1" ]; }

# Parse QUERY_STRING (+ POST body) once into Q_<key> shell variables.
# awk URL-decodes and prints "Q_key<TAB>value" lines; the shell reads them with a
# builtin `read` and assigns via indirect eval (assignment context: no word splitting,
# no globbing, no re-expansion of the value -> quotes/spaces/$ are all safe).
load_params() {
    _src="$QUERY_STRING"
    [ -n "$POST_BODY" ] && _src="$_src&$POST_BODY"
    [ -n "$_src" ] || return 0
    _code=`printf '%s' "$_src" | $BB awk '
    BEGIN { for (i = 0; i < 256; i++) { h[sprintf("%02X", i)] = sprintf("%c", i); h[sprintf("%02x", i)] = sprintf("%c", i) } }
    {
        n = split($0, p, "&")
        for (i = 1; i <= n; i++) {
            e = index(p[i], "=")
            if (e < 2) continue
            k = substr(p[i], 1, e - 1)
            if (k !~ /^[A-Za-z_][A-Za-z0-9_]*$/) continue
            v = substr(p[i], e + 1)
            gsub(/\+/, " ", v)
            o = ""; L = length(v); j = 1
            while (j <= L) {
                c = substr(v, j, 1)
                if (c == "%" && j + 2 <= L) {
                    x = substr(v, j + 1, 2)
                    if (x in h) { o = o h[x]; j += 3; continue }
                }
                o = o c; j++
            }
            printf "Q_%s\t%s\n", k, o
        }
    }'`
    while IFS='	' read -r _k _v; do
        [ -n "$_k" ] && eval "$_k=\$_v"
    done <<EOF
$_code
EOF
}
gp() { eval "$1=\${Q_$2:-}"; }

mix_get() {
    if [ -x "$MIX" ]; then "$MIX" get "$1" 2>/dev/null
    else "$AMIXER" -c 0 cget "numid=$1" 2>/dev/null | $BB sed -n 's/.*: values=\([^ ]*\).*/\1/p' | $BB head -n 1 | $BB tr -d '\r\n '; fi
}
mix_set() {
    if [ -x "$MIX" ]; then "$MIX" set "$1" "$2" >/dev/null 2>&1
    else "$AMIXER" -c 0 cset "numid=$1" "$2" >/dev/null 2>&1; fi
}

save_mixer() {
    [ -f "$D/mixer.saved" ] && return 0
    if [ -x "$MIX" ]; then
        "$MIX" save "$D/mixer.saved" >/dev/null 2>&1
    else
        : > "$D/mixer.saved"
        for n in 43 16 17 14 25 27 10 42; do
            echo "$n=$(mix_get $n)" >> "$D/mixer.saved"
        done
    fi
    log "mixer saved"
}
apply_mixer() {
    rd "$D/vol" 14; v="$_rdv"
    is_int "$v" || v=14
    [ "$v" -ge 1 ] || v=1
    [ "$v" -le 120 ] || v=120
    if [ -x "$MIX" ]; then
        "$MIX" apply "$v" >/dev/null 2>&1
    else
        mix_set 43 1
        mix_set 16 0
        mix_set 17 0
        mix_set 14 0
        mix_set 25 1
        mix_set 27 1
        mix_set 42 100
        mix_set 10 "$v"
    fi
}
restore_mixer() {
    [ -f "$D/mixer.saved" ] || return 0
    if [ -x "$MIX" ]; then
        "$MIX" restore "$D/mixer.saved" >/dev/null 2>&1
    else
        while IFS='=' read -r n v; do
            [ -n "$n" ] && [ -n "$v" ] && mix_set "$n" "$v"
        done < "$D/mixer.saved"
    fi
    log "mixer restored"
}

wake_on() { echo a40_lan_play > /sys/power/wake_lock 2>/dev/null; }
wake_off() { echo a40_lan_play > /sys/power/wake_unlock 2>/dev/null; }

kill_if() { # pid expected_comm
    p="$1"; pat="$2"
    [ -n "$p" ] && [ -d "/proc/$p" ] || return 0
    read -r _c < "/proc/$p/comm" 2>/dev/null || return 0
    case "$_c" in *"$pat"*) kill "$p" 2>/dev/null ;; esac
}

stop_stream() {
    rd "$T/aplay.pid" ""; ap="$_rdv"
    rd "$T/wget.pid" ""; wp="$_rdv"
    kill_if "$wp" wget
    : > "$T/aplay.pid"
    : > "$T/wget.pid"
    # SIGTERM makes aplay take ~250ms to wind down; SIGKILL frees the PCM device in ~10ms
    if [ -n "$ap" ] && [ -d "/proc/$ap" ]; then
        read -r _c < "/proc/$ap/comm" 2>/dev/null
        case "$_c" in *aplay*) kill -9 "$ap" 2>/dev/null ;; esac
        i=0
        while [ -d "/proc/$ap" ] && [ "$i" -lt 20 ]; do
            $BB usleep 5000
            i=$((i + 1))
        done
    fi
    if [ -n "$wp" ] && [ -d "/proc/$wp" ]; then kill -9 "$wp" 2>/dev/null; fi
}

start_stream() { # srv id offset
    stop_stream
    [ -p "$T/stream.fifo" ] || mkfifo "$T/stream.fifo" 2>/dev/null
    URL="$1/api/pcm?id=$2&start=$3"
    : > "$T/aplay.err"; : > "$T/wget.err"
    $BB setsid "$BBW" wget -q -T 20 -O "$T/stream.fifo" "$URL" </dev/null >/dev/null 2>>"$T/wget.err" &
    echo $! > "$T/wget.pid"
    $BB setsid "$APLAY" -D hw:0,1 -t raw -f S16_LE -c 2 -r 44100 -q -B 200000 -F 40000 -R 40000 "$T/stream.fifo" </dev/null >/dev/null 2>>"$T/aplay.err" &
    echo $! > "$T/aplay.pid"
    NOW=`date +%s`
    echo "$NOW" > "$D/cur_start"
    echo "$3" > "$D/cur_offset"
    echo playing > "$D/state"
    wake_on
    log "start srv=$1 id=$2 offset=$3"
}

calc_pos_now() { # $1=now -> sets POS (no subshell)
    _now="$1"
    rd "$D/state" stopped; st="$_rdv"
    rd "$D/cur_offset" 0; off="$_rdv"
    rd "$D/cur_dur" 0; dur="$_rdv"
    case "$off" in ''|*[!0-9]*) off=0 ;; esac
    if [ "$st" = "playing" ]; then
        rd "$D/cur_start" 0; ts="$_rdv"
        case "$ts" in ''|*[!0-9]*) ts=$_now ;; esac
        POS=$((off + _now - ts))
    else
        POS=$off
    fi
    if is_int "$dur" && [ "$dur" -gt 0 ] && [ "$POS" -gt "$dur" ]; then POS=$dur; fi
    [ "$POS" -lt 0 ] && POS=0
}

refresh_state() {
    [ -s "$T/busy" ] && return 0
    rd "$D/state" stopped; st="$_rdv"
    if [ "$st" = "playing" ]; then
        rd "$T/aplay.pid" ""; ap="$_rdv"
        if ! pid_alive "$ap"; then
            now=`date +%s`
            calc_pos_now "$now"; pos=$POS
            echo "$pos" > "$D/cur_offset"
            echo ended > "$D/state"
            : > "$T/aplay.pid"; : > "$T/wget.pid"
            wake_off
            ( restore_mixer ) >/dev/null 2>&1 &
            log "track ended at $pos"
        fi
    fi
}

status_json() {
    refresh_state
    rd "$D/state" stopped; st="$_rdv"
    rd "$D/cur_srv" ""; srv="$_rdv"
    rd "$D/cur_id" ""; id="$_rdv"
    rd "$D/cur_title" ""; title="$_rdv"
    rd "$D/cur_artist" ""; artist="$_rdv"
    rd "$D/cur_dur" 0; dur="$_rdv"
    rd "$D/vol" 14; vol="$_rdv"
    is_int "$vol" || vol=14
    if [ -n "$NOW" ]; then now="$NOW"; NOW=""; else now=`date +%s`; fi
    calc_pos_now "$now"; pos=$POS
    sleep_left=0
    rd "$T/sleep.pid" ""; sp="$_rdv"
    if pid_alive "$sp"; then
        rd "$D/sleep_until" 0; until="$_rdv"
        is_int "$until" || until=0
        [ "$until" -gt "$now" ] && sleep_left=$((until - now))
    fi
    playing=false
    [ "$st" = "playing" ] && playing=true
    jesc "$srv"; js="$_j"
    jesc "$title"; jt="$_j"
    jesc "$artist"; ja="$_j"
    printf '{"ok":true,"state":"%s","playing":%s,"srv":"%s","id":"%s","title":"%s","artist":"%s","dur":%s,"pos":%s,"vol":%s,"sleep_left":%s}\n' \
        "$st" "$playing" "$js" "$id" "$jt" "$ja" "${dur:-0}" "$pos" "${vol:-14}" "$sleep_left"
}

write_servers_json() {
    printf '{"ok":true,"servers":['
    first=1
    if [ -f "$D/servers.txt" ]; then
        while IFS='	' read -r u n; do
            [ -n "$u" ] || continue
            [ "$first" = "1" ] && first=0 || printf ','
            jesc "$u"; _u="$_j"; jesc "$n"; _n="$_j"
            printf '{"url":"%s","name":"%s"}' "$_u" "$_n"
        done < "$D/servers.txt"
    fi
    printf ']}\n'
}

add_server() { # url name
    u="$1"; n="$2"
    case "$u" in http://*|https://*) ;; *) return 1 ;; esac
    u="${u%/}"
    [ -n "$n" ] || n="$u"
    if [ -f "$D/servers.txt" ]; then
        cur=`$BB awk -F '	' -v u="$u" '$1==u{print $2; exit}' "$D/servers.txt"`
        [ "$cur" = "$n" ] && return 0
    fi
    tmp="$D/servers.txt.tmp.$$"
    : > "$tmp"
    if [ -f "$D/servers.txt" ]; then
        while IFS='	' read -r ou on; do
            [ -n "$ou" ] || continue
            [ "$ou" = "$u" ] && continue
            printf '%s\t%s\n' "$ou" "$on" >> "$tmp"
        done < "$D/servers.txt"
    fi
    printf '%s\t%s\n' "$u" "$n" >> "$tmp"
    $BB mv -f "$tmp" "$D/servers.txt"
}

jsonh
case "$ACTION" in
    lan_play)
        load_params
        gp SRV srv; gp ID id; gp TITLE title; gp ARTIST artist; gp DUR dur
        SRV="${SRV%/}"
        case "$SRV" in http://*|https://*) ;; *) echo '{"ok":false,"error":"bad server url"}'; exit 0 ;; esac
        case "$ID" in ''|*[!a-f0-9]*) echo '{"ok":false,"error":"bad song id"}'; exit 0 ;; esac
        DUR="${DUR%%.*}"
        is_int "$DUR" || DUR=0
        echo x > "$T/busy"
        save_mixer
        apply_mixer
        printf '%s\n' "$SRV" > "$D/cur_srv"
        printf '%s\n' "$ID" > "$D/cur_id"
        printf '%s\n' "$TITLE" > "$D/cur_title"
        printf '%s\n' "$ARTIST" > "$D/cur_artist"
        printf '%s\n' "$DUR" > "$D/cur_dur"
        start_stream "$SRV" "$ID" 0
        : > "$T/busy"
        status_json
        ;;
    lan_pause)
        refresh_state
        echo x > "$T/busy"
        rd "$D/state" stopped; st="$_rdv"
        if [ "$st" = "playing" ]; then
            now=`date +%s`; NOW="$now"
            calc_pos_now "$now"; pos=$POS
            stop_stream
            echo "$pos" > "$D/cur_offset"
            echo paused > "$D/state"
            wake_off
            log "paused at $pos"
        fi
        : > "$T/busy"
        status_json
        ;;
    lan_resume)
        refresh_state
        echo x > "$T/busy"
        rd "$D/state" stopped; st="$_rdv"
        if [ "$st" = "paused" ] || [ "$st" = "ended" ]; then
            rd "$D/cur_srv" ""; srv="$_rdv"; rd "$D/cur_id" ""; id="$_rdv"
            rd "$D/cur_offset" 0; off="$_rdv"
            if [ "$st" = "ended" ]; then off=0; fi
            if [ -n "$srv" ] && [ -n "$id" ]; then
                save_mixer
                apply_mixer
                start_stream "$srv" "$id" "$off"
            fi
        fi
        : > "$T/busy"
        status_json
        ;;
    lan_stop)
        echo x > "$T/busy"
        stop_stream
        echo stopped > "$D/state"
        echo 0 > "$D/cur_offset"
        wake_off
        ( restore_mixer ) >/dev/null 2>&1 &
        log "stopped"
        : > "$T/busy"
        status_json
        ;;
    lan_seek)
        load_params
        gp POS pos
        is_int "$POS" || POS=0
        [ "$POS" -lt 0 ] && POS=0
        refresh_state
        echo x > "$T/busy"
        rd "$D/state" stopped; st="$_rdv"
        if [ "$st" = "playing" ]; then
            rd "$D/cur_srv" ""; srv="$_rdv"; rd "$D/cur_id" ""; id="$_rdv"
            echo "$POS" > "$D/cur_offset"
            start_stream "$srv" "$id" "$POS"
        elif [ "$st" = "paused" ] || [ "$st" = "ended" ]; then
            echo "$POS" > "$D/cur_offset"
            [ "$st" = "ended" ] && echo paused > "$D/state"
        fi
        : > "$T/busy"
        status_json
        ;;
    lan_status)
        status_json
        ;;
    lan_volume)
        load_params
        gp VAL val
        is_int "$VAL" || VAL=14
        [ "$VAL" -lt 1 ] && VAL=1
        [ "$VAL" -gt 120 ] && VAL=120
        echo "$VAL" > "$D/vol"
        rd "$D/state" stopped; st="$_rdv"
        # paused 时混音器仍保持应用（见 lan_pause），所以音量也要立即生效
        if [ "$st" = "playing" ] || [ "$st" = "paused" ]; then
            if [ -x "$MIX" ]; then "$MIX" set 10 "$VAL" >/dev/null 2>&1; else mix_set 10 "$VAL"; fi
        fi
        status_json
        ;;
    lan_sleep)
        load_params
        gp MIN min
        is_int "$MIN" || MIN=0
        if [ -f "$T/sleep.pid" ]; then
            rd "$T/sleep.pid" 0; kill "$_rdv" 2>/dev/null
            : > "$T/sleep.pid"
        fi
        if [ "$MIN" -gt 0 ]; then
            SECS=$((MIN * 60))
            echo $(( $(date +%s) + SECS )) > "$D/sleep_until"
            $BB setsid sh -c "sleep $SECS; /system/etc/cfw_web/a40_lan.sh lan_stop >/dev/null 2>&1" </dev/null >/dev/null 2>&1 &
            echo $! > "$T/sleep.pid"
            log "sleep timer set ${MIN}min"
        fi
        status_json
        ;;
    lan_servers)
        write_servers_json
        ;;
    lan_add_server)
        load_params
        gp URL url; gp NAME name
        if add_server "$URL" "$NAME"; then write_servers_json; else echo '{"ok":false,"error":"bad url"}'; fi
        ;;
    lan_remove_server)
        load_params
        gp URL url
        URL="${URL%/}"
        if [ -f "$D/servers.txt" ]; then
            tmp="$D/servers.txt.tmp.$$"; : > "$tmp"
            while IFS='	' read -r ou on; do
                [ -n "$ou" ] || continue
                [ "$ou" = "$URL" ] && continue
                printf '%s\t%s\n' "$ou" "$on" >> "$tmp"
            done < "$D/servers.txt"
            $BB mv -f "$tmp" "$D/servers.txt"
        fi
        write_servers_json
        ;;
    lan_discover)
        $BB rm -f "$T/scan.out"; : > "$T/scan.out"
        ip=`$BB ifconfig wlan0 2>/dev/null | $BB awk '/inet addr:/{sub(/.*inet addr:/,""); sub(/ .*/,""); print; exit}'`
        prefix="${ip%.*}"
        case "$prefix" in ''|*[!0-9.]*) prefix="192.168.101" ;; esac
        b=1
        while [ "$b" -le 254 ]; do
            e=$((b + 63)); [ "$e" -gt 254 ] && e=254
            i=$b
            while [ "$i" -le "$e" ]; do
                ( "$BBW" nc -z -w 1 "$prefix.$i" 8765 2>/dev/null && echo "$i" >> "$T/scan.out" ) &
                i=$((i + 1))
            done
            wait
            b=$((e + 1))
        done
        for last in `$BB sort -n "$T/scan.out"`; do
            u="http://$prefix.$last:8765"
            ping=`"$BBW" wget -q -T 2 -O - "$u/api/ping" 2>/dev/null`
            case "$ping" in *a45-bridge*) n=`printf '%s' "$ping" | $BB sed -n 's/.*"name": *"\([^"]*\)".*/\1/p'`; add_server "$u" "${n:-PC}" ;; esac
        done
        write_servers_json
        ;;
    lan_log)
        printf "Content-Type: text/plain; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"
        $BB tail -n 60 "$D/lan.log" 2>/dev/null
        ;;
    lan_debug)
        rd "$D/state" none; _st="$_rdv"
        rd "$T/aplay.pid" -; _ap="$_rdv"
        rd "$T/wget.pid" -; _wp="$_rdv"
        echo "state=$_st aplay_pid=$_ap wget_pid=$_wp"
        ps | $BB grep -E 'aplay|wget' | $BB grep -v grep
        ;;
    *)
        echo '{"ok":false,"error":"unknown lan action"}'
        ;;
esac
