#!/xbin/busybox sh
# a40_lan.sh - LAN music streaming module for NW-A45 web console
# Plays raw PCM streamed from a45_bridge.py (PC) via wget | aplay -> ALSA hw:0,1

BB=/xbin/busybox
BBW=/system/etc/cfw_web/bin/busybox
AMIXER=/system/bin/amixer
APLAY=/system/bin/aplay
D=/data/a40_lan
T=/tmp/a40_lan
mkdir -p "$D" "$T" 2>/dev/null

ACTION="$1"
POST_BODY=""
if [ "${REQUEST_METHOD:-GET}" = "POST" ] && [ -n "${CONTENT_LENGTH:-}" ] && [ "$CONTENT_LENGTH" -gt 0 ] 2>/dev/null; then
    POST_BODY=`$BB head -c "$CONTENT_LENGTH"`
fi
log() { echo "[`$BB date '+%m-%d %H:%M:%S'`] $*" >> "$D/lan.log"; }
jsonh() { printf "Content-Type: application/json; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"; }
json_esc() {
    $BB awk 'BEGIN{ORS=""}{gsub(/\\/,"\\\\");gsub(/"/,"\\\"");gsub(/\t/,"\\t");gsub(/\r/,"");if(NR>1)printf "\\n";printf "%s",$0}'
}
url_decode() {
    $BB awk 'BEGIN{for(i=0;i<256;i++){h[sprintf("%02X",i)]=sprintf("%c",i);h[sprintf("%02x",i)]=sprintf("%c",i)}}{gsub(/\+/," ");out="";n=length($0);i=1;while(i<=n){c=substr($0,i,1);if(c=="%"&&i+2<=n){x=substr($0,i+1,2);if(x in h){out=out h[x];i+=3;continue}}out=out c;i++}print out}'
}
get_param() {
    key="$1"
    _v=`printf '%s' "$QUERY_STRING" | $BB tr '&' '\n' | $BB awk -v k="$key" '{p=index($0,"=");if(p>1&&substr($0,1,p-1)==k){print substr($0,p+1);exit}}' | url_decode`
    if [ -z "$_v" ] && [ -n "$POST_BODY" ]; then
        _v=`printf '%s' "$POST_BODY" | $BB tr '&' '\n' | $BB awk -v k="$key" '{p=index($0,"=");if(p>1&&substr($0,1,p-1)==k){print substr($0,p+1);exit}}' | url_decode`
    fi
    printf '%s' "$_v"
}
readf() { [ -r "$1" ] && { IFS= read -r _v < "$1"; printf '%s' "$_v"; } || printf '%s' "$2"; }
is_int() { case "$1" in ''|*[!0-9]*) return 1 ;; *) return 0 ;; esac; }
pid_alive() { [ -n "$1" ] && [ -d "/proc/$1" ]; }

mix_get() {
    "$AMIXER" -c 0 cget "numid=$1" 2>/dev/null | $BB sed -n 's/.*: values=\([^ ]*\).*/\1/p' | $BB head -n 1 | $BB tr -d '\r\n '
}
mix_set() { "$AMIXER" -c 0 cset "numid=$1" "$2" >/dev/null 2>&1; }

save_mixer() {
    [ -f "$D/mixer.saved" ] && return 0
    : > "$D/mixer.saved"
    for n in 43 16 17 14 25 27 10 42; do
        echo "$n=$(mix_get $n)" >> "$D/mixer.saved"
    done
    log "mixer saved"
}
apply_mixer() {
    v=`readf "$D/vol" 14`
    is_int "$v" || v=14
    [ "$v" -ge 1 ] || v=1
    [ "$v" -le 120 ] || v=120
    mix_set 43 1
    mix_set 16 0
    mix_set 17 0
    mix_set 14 0
    mix_set 25 1
    mix_set 27 1
    mix_set 42 100
    mix_set 10 "$v"
}
restore_mixer() {
    if [ -f "$D/mixer.saved" ]; then
        while IFS='=' read -r n v; do
            [ -n "$n" ] && [ -n "$v" ] && mix_set "$n" "$v"
        done < "$D/mixer.saved"
        rm -f "$D/mixer.saved"
        log "mixer restored"
    fi
}

stop_stream() {
    ap=`readf "$T/aplay.pid" ""`
    for f in aplay.pid wget.pid; do
        if [ -f "$T/$f" ]; then
            p=`readf "$T/$f" ""`
            [ -n "$p" ] && kill "$p" 2>/dev/null
            rm -f "$T/$f"
        fi
    done
    $BB pkill -f 'aplay -D hw:0,1' 2>/dev/null
    $BB pkill -f 'api/pcm' 2>/dev/null
    # wait until ALSA device is released before next open
    i=0
    while [ -n "$ap" ] && pid_alive "$ap" && [ "$i" -lt 15 ]; do
        $BB usleep 100000
        i=$((i + 1))
    done
    $BB usleep 250000
    rm -f "$T/stream.fifo" 2>/dev/null
}

start_stream() { # srv id offset
    stop_stream
    mkfifo "$T/stream.fifo" 2>/dev/null
    URL="$1/api/pcm?id=$2&start=$3"
    : > "$T/aplay.err"; : > "$T/wget.err"
    $BB setsid "$BBW" wget -q -T 20 -O "$T/stream.fifo" "$URL" </dev/null >/dev/null 2>>"$T/wget.err" &
    echo $! > "$T/wget.pid"
    $BB setsid "$APLAY" -D hw:0,1 -t raw -f S16_LE -c 2 -r 44100 -q "$T/stream.fifo" </dev/null >/dev/null 2>>"$T/aplay.err" &
    echo $! > "$T/aplay.pid"
    echo "$(date +%s)" > "$D/cur_start"
    echo "$3" > "$D/cur_offset"
    echo playing > "$D/state"
    log "start srv=$1 id=$2 offset=$3"
}

calc_pos() {
    st=`readf "$D/state" stopped`
    off=`readf "$D/cur_offset" 0`
    dur=`readf "$D/cur_dur" 0`
    case "$off" in ''|*[!0-9]*) off=0 ;; esac
    if [ "$st" = "playing" ]; then
        ts=`readf "$D/cur_start" 0`
        now=`date +%s`
        case "$ts" in ''|*[!0-9]*) ts=$now ;; esac
        pos=$((off + now - ts))
    else
        pos=$off
    fi
    if is_int "$dur" && [ "$dur" -gt 0 ] && [ "$pos" -gt "$dur" ]; then pos=$dur; fi
    [ "$pos" -lt 0 ] && pos=0
    echo "$pos"
}

refresh_state() {
    [ -f "$T/busy" ] && return 0
    st=`readf "$D/state" stopped`
    if [ "$st" = "playing" ]; then
        ap=`readf "$T/aplay.pid" ""`
        if ! pid_alive "$ap"; then
            pos=`calc_pos`
            echo "$pos" > "$D/cur_offset"
            echo ended > "$D/state"
            rm -f "$T/aplay.pid" "$T/wget.pid"
            restore_mixer
            err=`$BB tail -c 160 "$T/aplay.err" 2>/dev/null | $BB tr '\n' ' '`
            log "track ended at $pos err=[$err]"
        fi
    fi
}

status_json() {
    refresh_state
    st=`readf "$D/state" stopped`
    srv=`readf "$D/cur_srv" ""`
    id=`readf "$D/cur_id" ""`
    title=`readf "$D/cur_title" ""`
    artist=`readf "$D/cur_artist" ""`
    dur=`readf "$D/cur_dur" 0`
    vol=`readf "$D/vol" 14`
    pos=`calc_pos`
    sleep_left=0
    sp=`readf "$D/sleep.pid" ""`
    if pid_alive "$sp"; then
        until=`readf "$D/sleep_until" 0`
        now=`date +%s`
        [ "$until" -gt "$now" ] && sleep_left=$((until - now))
    fi
    playing=false
    [ "$st" = "playing" ] && playing=true
    printf '{"ok":true,"state":"%s","playing":%s,"srv":"%s","id":"%s","title":"%s","artist":"%s","dur":%s,"pos":%s,"vol":%s,"sleep_left":%s}\n' \
        "$st" "$playing" "$(printf '%s' "$srv" | json_esc)" "$id" "$(printf '%s' "$title" | json_esc)" \
        "$(printf '%s' "$artist" | json_esc)" "${dur:-0}" "$pos" "${vol:-14}" "$sleep_left"
}

write_servers_json() {
    printf '{"ok":true,"servers":['
    first=1
    if [ -f "$D/servers.txt" ]; then
        while IFS='	' read -r u n; do
            [ -n "$u" ] || continue
            [ "$first" = "1" ] && first=0 || printf ','
            printf '{"url":"%s","name":"%s"}' "$(printf '%s' "$u" | json_esc)" "$(printf '%s' "$n" | json_esc)"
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
        SRV=`get_param srv`; ID=`get_param id`; TITLE=`get_param title`; ARTIST=`get_param artist`; DUR=`get_param dur`
        SRV="${SRV%/}"
        case "$SRV" in http://*|https://*) ;; *) echo '{"ok":false,"error":"bad server url"}'; exit 0 ;; esac
        case "$ID" in ''|*[!a-f0-9]*) echo '{"ok":false,"error":"bad song id"}'; exit 0 ;; esac
        DUR="${DUR%%.*}"
        is_int "$DUR" || DUR=0
        touch "$T/busy"
        save_mixer
        apply_mixer
        printf '%s\n' "$SRV" > "$D/cur_srv"
        printf '%s\n' "$ID" > "$D/cur_id"
        printf '%s\n' "$TITLE" > "$D/cur_title"
        printf '%s\n' "$ARTIST" > "$D/cur_artist"
        printf '%s\n' "$DUR" > "$D/cur_dur"
        start_stream "$SRV" "$ID" 0
        rm -f "$T/busy"
        status_json
        ;;
    lan_pause)
        refresh_state
        touch "$T/busy"
        st=`readf "$D/state" stopped`
        if [ "$st" = "playing" ]; then
            pos=`calc_pos`
            stop_stream
            echo "$pos" > "$D/cur_offset"
            echo paused > "$D/state"
            restore_mixer
            log "paused at $pos"
        fi
        rm -f "$T/busy"
        status_json
        ;;
    lan_resume)
        touch "$T/busy"
        st=`readf "$D/state" stopped`
        if [ "$st" = "paused" ] || [ "$st" = "ended" ]; then
            srv=`readf "$D/cur_srv" ""`; id=`readf "$D/cur_id" ""`
            off=`readf "$D/cur_offset" 0`
            if [ "$st" = "ended" ]; then off=0; fi
            if [ -n "$srv" ] && [ -n "$id" ]; then
                save_mixer
                apply_mixer
                start_stream "$srv" "$id" "$off"
            fi
        fi
        rm -f "$T/busy"
        status_json
        ;;
    lan_stop)
        touch "$T/busy"
        stop_stream
        echo stopped > "$D/state"
        echo 0 > "$D/cur_offset"
        restore_mixer
        log "stopped"
        rm -f "$T/busy"
        status_json
        ;;
    lan_seek)
        POS=`get_param pos`
        is_int "$POS" || POS=0
        [ "$POS" -lt 0 ] && POS=0
        refresh_state
        touch "$T/busy"
        st=`readf "$D/state" stopped`
        if [ "$st" = "playing" ]; then
            srv=`readf "$D/cur_srv" ""`; id=`readf "$D/cur_id" ""`
            echo "$POS" > "$D/cur_offset"
            save_mixer
            apply_mixer
            start_stream "$srv" "$id" "$POS"
        elif [ "$st" = "paused" ] || [ "$st" = "ended" ]; then
            echo "$POS" > "$D/cur_offset"
            [ "$st" = "ended" ] && echo paused > "$D/state"
        fi
        rm -f "$T/busy"
        status_json
        ;;
    lan_status)
        status_json
        ;;
    lan_volume)
        VAL=`get_param val`
        is_int "$VAL" || VAL=14
        [ "$VAL" -lt 1 ] && VAL=1
        [ "$VAL" -gt 120 ] && VAL=120
        echo "$VAL" > "$D/vol"
        st=`readf "$D/state" stopped`
        if [ "$st" = "playing" ]; then apply_mixer; fi
        status_json
        ;;
    lan_sleep)
        MIN=`get_param min`
        is_int "$MIN" || MIN=0
        if [ -f "$D/sleep.pid" ]; then
            kill "`readf "$D/sleep.pid" 0`" 2>/dev/null
            rm -f "$D/sleep.pid" "$D/sleep_until"
        fi
        if [ "$MIN" -gt 0 ]; then
            SECS=$((MIN * 60))
            echo $(( $(date +%s) + SECS )) > "$D/sleep_until"
            $BB setsid sh -c "sleep $SECS; /system/etc/cfw_web/a40_lan.sh lan_stop >/dev/null 2>&1" </dev/null >/dev/null 2>&1 &
            echo $! > "$D/sleep.pid"
            log "sleep timer set ${MIN}min"
        fi
        status_json
        ;;
    lan_servers)
        write_servers_json
        ;;
    lan_add_server)
        URL=`get_param url`; NAME=`get_param name`
        if add_server "$URL" "$NAME"; then write_servers_json; else echo '{"ok":false,"error":"bad url"}'; fi
        ;;
    lan_remove_server)
        URL=`get_param url`; URL="${URL%/}"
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
        rm -f "$T/scan.out"; : > "$T/scan.out"
        i=100
        while [ "$i" -le 230 ]; do
            ( "$BBW" nc -z -w 1 "192.168.101.$i" 8765 2>/dev/null && echo "$i" >> "$T/scan.out" ) &
            i=$((i + 1))
        done
        wait
        for last in `$BB sort -n "$T/scan.out"`; do
            u="http://192.168.101.$last:8765"
            ping=`"$BBW" wget -q -T 2 -O - "$u/api/ping" 2>/dev/null`
            case "$ping" in *a45-bridge*) n=`printf '%s' "$ping" | $BB sed -n 's/.*"name": *"\([^"]*\)".*/\1/p'`; add_server "$u" "${n:-PC}" ;; esac
        done
        write_servers_json
        ;;
    lan_log)
        printf "Content-Type: text/plain; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"
        tail -n 60 "$D/lan.log" 2>/dev/null
        ;;
    lan_debug)
        echo "state=`readf "$D/state" none` aplay_pid=`readf "$T/aplay.pid" -` wget_pid=`readf "$T/wget.pid" -`"
        ps | $BB grep -E 'aplay|wget' | $BB grep -v grep
        ;;
    *)
        echo '{"ok":false,"error":"unknown lan action"}'
        ;;
esac
