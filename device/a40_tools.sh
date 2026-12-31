#!/xbin/busybox sh
# a40_tools.sh - remote keys, file manager, storage stats, LAN cache for NW-A45 web console

BB=/xbin/busybox
BBW=/system/etc/cfw_web/bin/busybox
D=/data/a40_lan
PDIR=/var/a40_photos
mkdir -p "$D" 2>/dev/null
ACTION="$1"

jsonh() { printf "Content-Type: application/json; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"; }
json_esc() {
    $BB awk 'BEGIN{ORS=""}{gsub(/\\/,"\\\\");gsub(/"/,"\\\"");gsub(/\t/,"\\t");gsub(/\r/,"");if(NR>1)printf "\\n";printf "%s",$0}'
}
url_decode() {
    $BB awk 'BEGIN{for(i=0;i<256;i++){h[sprintf("%02X",i)]=sprintf("%c",i);h[sprintf("%02x",i)]=sprintf("%c",i)}}{gsub(/\+/," ");out="";n=length($0);i=1;while(i<=n){c=substr($0,i,1);if(c=="%"&&i+2<=n){x=substr($0,i+1,2);if(x in h){out=out h[x];i+=3;continue}}out=out c;i++}print out}'
}
get_param() {
    key="$1"
    printf '%s' "$QUERY_STRING" | $BB tr '&' '\n' | $BB awk -v k="$key" '{p=index($0,"=");if(p>1&&substr($0,1,p-1)==k){print substr($0,p+1);exit}}' | url_decode
}
valid_name() { case "$1" in ''|*/*|*..*|*[!A-Za-z0-9._-]*) return 1 ;; *) return 0 ;; esac; }
allowed_read_path() {
    case "$1" in
        /contents|/contents/*|/contents_ext|/contents_ext/*|/var/a40_photos|/var/a40_photos/*|/var/a40_screenshots|/var/a40_screenshots/*|/var/a40_lan|/var/a40_lan/*|/data/a40_lan|/data/a40_lan/*|/tmp|/tmp/*) ;;
        *) return 1 ;;
    esac
    case "$1" in *..*) return 1 ;; esac
    return 0
}
contents_mounted() { $BB grep -q ' /contents ' /proc/mounts 2>/dev/null; }
file_meta() { $BB stat -c '%s|%Y' "$1" 2>/dev/null || echo "0|0"; }

case "$ACTION" in
    key_send)
        jsonh
        CODE=`get_param code`
        case "$CODE" in
            28|35|49|64|102|103|105|106|108|114|115|139|143|158|185|186|237) ;;
            *) echo '{"ok":false,"error":"key not allowed"}'; exit 0 ;;
        esac
        SE=/system/bin/sendevent
        DEV=/dev/input/event4
        "$SE" "$DEV" 1 "$CODE" 1
        "$SE" "$DEV" 0 0 0
        $BB usleep 70000
        "$SE" "$DEV" 1 "$CODE" 0
        "$SE" "$DEV" 0 0 0
        printf '{"ok":true,"code":%s}\n' "$CODE"
        ;;
    fs_list)
        jsonh
        P=`get_param path`
        [ -n "$P" ] || P="/contents"
        P="${P%/}"
        [ -n "$P" ] || P="/"
        if ! allowed_read_path "$P"; then echo '{"ok":false,"error":"path not allowed"}'; exit 0; fi
        if [ ! -d "$P" ]; then
            printf '{"ok":true,"exists":false,"path":"%s","entries":[]}\n' "$(printf '%s' "$P" | json_esc)"
            exit 0
        fi
        printf '{"ok":true,"exists":true,"path":"%s","entries":[' "$(printf '%s' "$P" | json_esc)"
        first=1
        for f in "$P"/*; do
            [ -e "$f" ] || continue
            [ -d "$f" ] || continue
            bn=`$BB basename "$f"`
            m=`file_meta "$f"`; mt="${m##*|}"
            [ "$first" = "1" ] && first=0 || printf ','
            printf '{"name":"%s","type":"dir","size":0,"mtime":%s}' "$(printf '%s' "$bn" | json_esc)" "$mt"
        done
        for f in "$P"/*; do
            [ -f "$f" ] || continue
            bn=`$BB basename "$f"`
            m=`file_meta "$f"`; sz="${m%%|*}"; mt="${m##*|}"
            [ "$first" = "1" ] && first=0 || printf ','
            printf '{"name":"%s","type":"file","size":%s,"mtime":%s}' "$(printf '%s' "$bn" | json_esc)" "$sz" "$mt"
        done
        printf ']}\n'
        ;;
    fs_download)
        P=`get_param path`
        if ! allowed_read_path "$P" || [ ! -f "$P" ]; then
            printf "Status: 404 Not Found\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\nnot found\n"; exit 0
        fi
        bn=`$BB basename "$P"`
        printf "Content-Type: application/octet-stream\r\nContent-Disposition: attachment; filename=\"%s\"\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n" "$bn"
        $BB cat "$P"
        ;;
    fs_upload)
        jsonh
        DIR=`get_param dir`; NAME=`get_param name`
        DIR="${DIR%/}"
        case "$DIR" in /contents/MUSIC|/contents/MUSIC/*|/var/a40_photos|/tmp|/tmp/*) ;; *) echo '{"ok":false,"error":"dir not allowed"}'; exit 0 ;; esac
        case "$DIR" in *..*) echo '{"ok":false,"error":"bad dir"}'; exit 0 ;; esac
        valid_name "$NAME" || { echo '{"ok":false,"error":"bad name (a-z0-9._-) allowed"}'; exit 0; }
        LEN="${CONTENT_LENGTH:-0}"
        case "$LEN" in ''|*[!0-9]*) LEN=0 ;; esac
        if [ "$LEN" -le 0 ] || [ "$LEN" -gt 209715200 ]; then echo '{"ok":false,"error":"size 1B..200MB"}'; exit 0; fi
        mkdir -p "$DIR" 2>/dev/null
        [ -d "$DIR" ] || { echo '{"ok":false,"error":"dir missing (USB storage mode? unplug USB)"}'; exit 0; }
        TMP="$DIR/.up.$$"
        $BB head -c "$LEN" > "$TMP"
        ACT=`$BB stat -c '%s' "$TMP" 2>/dev/null || echo 0`
        if [ "$ACT" != "$LEN" ]; then rm -f "$TMP"; echo '{"ok":false,"error":"short upload"}'; exit 0; fi
        $BB mv -f "$TMP" "$DIR/$NAME"
        $BB sync 2>/dev/null
        printf '{"ok":true,"path":"%s","size":%s}\n' "$(printf '%s' "$DIR/$NAME" | json_esc)" "$LEN"
        ;;
    fs_delete)
        jsonh
        P=`get_param path`
        case "$P" in
            /var/a40_photos/*|/var/a40_screenshots/*|/contents/MUSIC/*|/tmp/*|/data/a40_lan/*) ;;
            *) echo '{"ok":false,"error":"delete not allowed here"}'; exit 0 ;;
        esac
        case "$P" in *..*) echo '{"ok":false,"error":"bad path"}'; exit 0 ;; esac
        if [ -f "$P" ]; then rm -f "$P"; echo '{"ok":true,"deleted":true}'; else echo '{"ok":false,"error":"not found"}'; fi
        ;;
    storage_stats)
        jsonh
        CM=false; contents_mounted && CM=true
        dfval() { _d=`$BB df -k "$1" 2>/dev/null | $BB awk 'NR==2{printf "{\"total\":%d,\"used\":%d,\"free\":%d}", $2*1024, $3*1024, $4*1024}'`; [ -n "$_d" ] && printf '%s' "$_d" || printf '{"total":0,"used":0,"free":0}'; }
        printf '{"ok":true,"contents_mounted":%s,"fs":{"var":%s,"tmp":%s,"data":%s,"contents":%s},' "$CM" "$(dfval /var)" "$(dfval /tmp)" "$(dfval /data)" "$(dfval /contents)"
        # local music library stats (only readable when /contents is mounted)
        CNT=0; SZ=0
        if [ "$CM" = "true" ] && [ -d /contents/MUSIC ]; then
            $BB find /contents/MUSIC -type f 2>/dev/null > /tmp/a40_music.list
            CNT=`$BB grep -i -E '\.(mp3|flac|wav|m4a|ogg|aac|ape|wma|dsf|dsu|aiff?)$' /tmp/a40_music.list | $BB wc -l | $BB tr -d ' '`
            SZ=`$BB du -sk /contents/MUSIC 2>/dev/null | $BB awk '{print $1*1024}'`
            rm -f /tmp/a40_music.list
        fi
        printf '"local_music":{"count":%s,"bytes":%s}}\n' "${CNT:-0}" "${SZ:-0}"
        ;;
    lan_cache)
        jsonh
        SRV=`get_param srv`; ID=`get_param id`; TITLE=`get_param title`; ARTIST=`get_param artist`; EXT=`get_param ext`
        SRV="${SRV%/}"
        case "$SRV" in http://*|https://*) ;; *) echo '{"ok":false,"error":"bad srv"}'; exit 0 ;; esac
        case "$ID" in ''|*[!a-f0-9]*) echo '{"ok":false,"error":"bad id"}'; exit 0 ;; esac
        case "$EXT" in mp3|flac|wav|m4a|ogg|aac|ape|wma|opus) ;; *) EXT="mp3" ;; esac
        if ! contents_mounted; then echo '{"ok":false,"error":"设备存储正被 USB 大型储存占用，请拔掉 USB 后再缓存"}'; exit 0; fi
        mkdir -p /contents/MUSIC/LAN 2>/dev/null
        [ -d /contents/MUSIC/LAN ] || { echo '{"ok":false,"error":"/contents/MUSIC/LAN not creatable"}'; exit 0; }
        SAFE=`printf '%s - %s' "$ARTIST" "$TITLE" | $BB tr -d "/\\:*?\"<>|'" | $BB tr -s ' ' | $BB cut -c1-80`
        [ -n "$SAFE" ] || SAFE="LAN_$ID"
        [ "$SAFE" = " - " ] && SAFE="LAN_$ID"
        FNAME="${SAFE}.${EXT}"
        echo "downloading" > "$D/cache.status"
        echo "$FNAME" > "$D/cache.file"
        $BB setsid sh -c "\"$BBW\" wget -q -T 30 -O '/contents/MUSIC/LAN/.tmp_$ID' '$SRV/api/stream?id=$ID' && $BB mv -f '/contents/MUSIC/LAN/.tmp_$ID' '/contents/MUSIC/LAN/$FNAME' && echo done > '$D/cache.status' || echo failed > '$D/cache.status'" </dev/null >/dev/null 2>&1 &
        echo $! > "$D/cache.pid"
        printf '{"ok":true,"started":true,"file":"%s"}\n' "$(printf '%s' "$FNAME" | json_esc)"
        ;;
    lan_cache_status)
        jsonh
        ST=`[ -f "$D/cache.status" ] && $BB cat "$D/cache.status" || echo idle`
        FN=`[ -f "$D/cache.file" ] && $BB cat "$D/cache.file" || true`
        printf '{"ok":true,"status":"%s","file":"%s"}\n' "$(printf '%s' "$ST" | $BB tr -d '\r\n' | json_esc)" "$(printf '%s' "$FN" | $BB tr -d '\r\n' | json_esc)"
        ;;
    keepawake_status)
        jsonh
        KW=false
        $BB grep -q 'a40_web_keepawake' /sys/power/wake_lock 2>/dev/null && KW=true
        EN=false
        [ -f /data/a40_web/keepawake ] && EN=true
        printf '{"ok":true,"enabled":%s,"active":%s}\n' "$EN" "$KW"
        ;;
    keepawake_set)
        jsonh
        ON=`get_param on`
        mkdir -p /data/a40_web 2>/dev/null
        if [ "$ON" = "1" ]; then
            echo a40_web_keepawake > /sys/power/wake_lock 2>/dev/null
            touch /data/a40_web/keepawake
        else
            echo a40_web_keepawake > /sys/power/wake_unlock 2>/dev/null
            rm -f /data/a40_web/keepawake
        fi
        KW=false
        $BB grep -q 'a40_web_keepawake' /sys/power/wake_lock 2>/dev/null && KW=true
        EN=false
        [ -f /data/a40_web/keepawake ] && EN=true
        printf '{"ok":true,"enabled":%s,"active":%s}\n' "$EN" "$KW"
        ;;
    *)
        jsonh
        echo '{"ok":false,"error":"unknown tools action"}'
        ;;
esac
