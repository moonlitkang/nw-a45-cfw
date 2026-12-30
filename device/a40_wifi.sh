#!/bin/sh
# NW-A40 Native 2.4GHz Wi-Fi Manager (MT8590 CONSYS + MT6625L)
# Default OFF at boot; on-demand load/unload with zero standby power draw when OFF.

BB=/xbin/busybox
[ -x "$BB" ] || BB=""

WIFI_BIN_DIR="/system/etc/cfw_wifi/wifi"
WIFI_DATA_DIR="/data/a40_wifi"
WIFI_RUN_DIR="/tmp/a40_wifi"
WPA_CONF="$WIFI_DATA_DIR/wpa_supplicant.conf"
WPA_CTRL="/tmp/wpa_ctrl"
WPA_PID="$WIFI_RUN_DIR/wpa.pid"
DHCP_PID="$WIFI_RUN_DIR/udhcpc.pid"
WATCH_PID="$WIFI_RUN_DIR/watch.pid"
DHCP_SCRIPT="$WIFI_RUN_DIR/udhcpc.sh"
LOG_FILE="$WIFI_RUN_DIR/wifi.log"
LOCK_DIR="/tmp/a40_wifi.lock"

SCAN_BIN="$WIFI_BIN_DIR/a40_wifi_scan"
WPA_BIN="$WIFI_BIN_DIR/wpa_supplicant"
WPA_CLI="$WIFI_BIN_DIR/wpa_cli"

$BB mkdir -p "$WIFI_DATA_DIR" "$WIFI_RUN_DIR" "$WPA_CTRL" 2>/dev/null

json_escape() {
    $BB awk '
    BEGIN { ORS="" }
    {
        gsub(/\\/, "\\\\")
        gsub(/"/, "\\\"")
        gsub(/\t/, "\\t")
        gsub(/\r/, "")
        if (NR > 1) printf "\\n"
        printf "%s", $0
    }'
}

pid_alive() {
    _pf="$1"
    [ -f "$_pf" ] || return 1
    _p=`$BB cat "$_pf" 2>/dev/null`
    [ -n "$_p" ] && [ -d "/proc/$_p" ]
}

acquire_lock() {
    _i=0
    while ! $BB mkdir "$LOCK_DIR" 2>/dev/null; do
        if [ -f "$LOCK_DIR/pid" ]; then
            _lp=`$BB cat "$LOCK_DIR/pid" 2>/dev/null`
            if [ -n "$_lp" ] && [ ! -d "/proc/$_lp" ]; then
                $BB rm -rf "$LOCK_DIR" 2>/dev/null
                continue
            fi
        fi
        _i=$((_i + 1))
        [ "$_i" -ge 80 ] && return 1
        $BB usleep 100000 2>/dev/null || $BB sleep 1
    done
    echo "$$" > "$LOCK_DIR/pid"
    return 0
}

release_lock() {
    $BB rm -rf "$LOCK_DIR" 2>/dev/null
}

ensure_wpa_conf() {
    if [ ! -s "$WPA_CONF" ]; then
        cat << 'EOF' > "$WPA_CONF"
ctrl_interface=/tmp/wpa_ctrl
update_config=1
ap_scan=1
country=CN
EOF
        $BB chmod 600 "$WPA_CONF" 2>/dev/null
    fi
}

ensure_dhcp_script() {
    cat << 'EOF' > "$DHCP_SCRIPT"
#!/bin/sh
BB=/xbin/busybox
RUN=/tmp/a40_wifi
$BB mkdir -p "$RUN" 2>/dev/null
case "$1" in
    deconfig)
        $BB ifconfig "$interface" 0.0.0.0 2>/dev/null
        $BB rm -f "$RUN/lease.env" 2>/dev/null
        ;;
    renew|bound)
        [ -n "$subnet" ] && NETMASK="netmask $subnet" || NETMASK=""
        [ -n "$broadcast" ] && BCAST="broadcast $broadcast" || BCAST=""
        $BB ifconfig "$interface" "$ip" $NETMASK $BCAST up 2>/dev/null
        if [ -n "$router" ]; then
            while $BB route del default gw 0.0.0.0 dev "$interface" 2>/dev/null; do :; done
            for r in $router; do
                $BB route add default gw "$r" dev "$interface" 2>/dev/null && break
            done
        fi
        {
            echo "IP=$ip"
            echo "SUBNET=$subnet"
            echo "ROUTER=$router"
            echo "DNS=$dns"
        } > "$RUN/lease.env"
        if [ -n "$dns" ]; then
            : > "$RUN/resolv.conf"
            for d in $dns; do echo "nameserver $d" >> "$RUN/resolv.conf"; done
            $BB cp "$RUN/resolv.conf" /tmp/resolv.conf 2>/dev/null || true
        fi
        # Auto-sync system clock via NTP if Walkman RTC is stuck in 2017 (needed for HTTPS/TLS)
        _yr=`$BB date -u +%Y 2>/dev/null`
        if [ -z "$_yr" ] || [ "$_yr" -lt 2024 ] 2>/dev/null; then
            $BB setsid $BB sh -c '/xbin/busybox ntpd -n -q -p 203.107.6.88 >/dev/null 2>&1 || /xbin/busybox ntpd -n -q -p ntp.aliyun.com >/dev/null 2>&1 || /xbin/busybox ntpd -n -q -p time.cloudflare.com >/dev/null 2>&1' </dev/null >/dev/null 2>&1 &
        fi
        ;;
esac
exit 0
EOF
    $BB chmod 755 "$DHCP_SCRIPT" 2>/dev/null
}

get_wlan_ip() {
    $BB ifconfig wlan0 2>/dev/null | $BB awk '/inet addr:/{sub(/.*inet addr:/,""); sub(/ .*/,""); print; exit}'
}

get_wlan_mac() {
    if [ -r /sys/class/net/wlan0/address ]; then
        $BB cat /sys/class/net/wlan0/address 2>/dev/null
    fi
}

list_saved_ssids_json() {
    ensure_wpa_conf
    $BB awk '
    BEGIN { first=1; printf "[" }
    /^[ \t]*ssid="/ {
        line=$0
        sub(/^[ \t]*ssid="/, "", line)
        sub(/"[ \t]*$/, "", line)
        if (line != "" && !(line in seen)) {
            seen[line] = 1
            gsub(/\\/, "\\\\", line)
            gsub(/"/, "\\\"", line)
            if (!first) printf ","
            printf "\"%s\"", line
            first=0
        }
    }
    END { printf "]" }
    ' "$WPA_CONF" 2>/dev/null
}

write_status_cache() {
    _wc_en="$1"; _wc_st="$2"; _wc_ss="$3"; _wc_ip="$4"; _wc_rs="$5"
    {
        echo "ENABLED=$_wc_en"
        echo "STATE=$_wc_st"
        echo "SSID=$_wc_ss"
        echo "IP=$_wc_ip"
        echo "RSSI=$_wc_rs"
    } > "$WIFI_RUN_DIR/status.cache" 2>/dev/null
}

stop_daemons() {
    if pid_alive "$WATCH_PID"; then
        kill `$BB cat "$WATCH_PID"` 2>/dev/null
        $BB rm -f "$WATCH_PID" 2>/dev/null
    fi
    if pid_alive "$DHCP_PID"; then
        kill `$BB cat "$DHCP_PID"` 2>/dev/null
        $BB rm -f "$DHCP_PID" 2>/dev/null
    fi
    if pid_alive "$WPA_PID"; then
        "$WPA_CLI" -p "$WPA_CTRL" -i wlan0 terminate >/dev/null 2>&1 || true
        $BB usleep 200000 2>/dev/null || true
        if pid_alive "$WPA_PID"; then
            kill `$BB cat "$WPA_PID"` 2>/dev/null
        fi
        $BB rm -f "$WPA_PID" 2>/dev/null
    fi
    $BB rm -f "$WPA_CTRL/wlan0" "$WIFI_RUN_DIR/lease.env" 2>/dev/null
}

start_dhcp_watcher() {
    if pid_alive "$WATCH_PID"; then
        kill `$BB cat "$WATCH_PID"` 2>/dev/null
        $BB rm -f "$WATCH_PID" 2>/dev/null
    fi
    ensure_dhcp_script
    cat << EOF > "$WIFI_RUN_DIR/watch.sh"
#!/bin/sh
BB=/xbin/busybox
echo "\$\$" > "$WATCH_PID"
_last_st=""
_has_ip=0
while [ -d /sys/class/net/wlan0 ]; do
    # Fast zero-fork check when already connected with a valid IP
    if [ "\$_last_st" = "COMPLETED" ] && [ "\$_has_ip" = "1" ]; then
        _op=""
        IFS= read -r _op < /sys/class/net/wlan0/operstate 2>/dev/null
        if [ "\$_op" = "up" ]; then
            \$BB sleep 10
            continue
        fi
    fi
    _ws=\`"$WPA_CLI" -p "$WPA_CTRL" -i wlan0 status 2>/dev/null | \$BB awk -F= '\$1=="wpa_state"{print \$2; exit}'\`
    if [ "\$_ws" = "COMPLETED" ]; then
        _ip=\`\$BB ifconfig wlan0 2>/dev/null | \$BB awk '/inet addr:/{sub(/.*inet addr:/,""); sub(/ .*/,""); print; exit}'\`
        if [ -z "\$_ip" ]; then
            _has_ip=0
            _dp=""
            [ -f "$DHCP_PID" ] && _dp=\`\$BB cat "$DHCP_PID" 2>/dev/null\`
            if [ -z "\$_dp" ] || [ ! -d "/proc/\$_dp" ]; then
                \$BB udhcpc -i wlan0 -b -p "$DHCP_PID" -s "$DHCP_SCRIPT" -t 5 -T 2 </dev/null >/dev/null 2>&1
            fi
        else
            if [ "\$_has_ip" != "1" ] && [ -x "$SCAN_BIN" ]; then
                "$SCAN_BIN" --ps on wlan0 >/dev/null 2>&1 || true
            fi
            _has_ip=1
        fi
    elif [ "\$_last_st" = "COMPLETED" ] && [ "\$_ws" != "COMPLETED" ]; then
        _has_ip=0
        if [ -f "$DHCP_PID" ]; then
            _dp=\`\$BB cat "$DHCP_PID" 2>/dev/null\`
            [ -n "\$_dp" ] && kill "\$_dp" 2>/dev/null
            \$BB rm -f "$DHCP_PID" 2>/dev/null
        fi
        \$BB ifconfig wlan0 0.0.0.0 2>/dev/null
        \$BB rm -f "$WIFI_RUN_DIR/lease.env" 2>/dev/null
    else
        _has_ip=0
    fi
    _last_st="\$_ws"
    if [ "\$_ws" = "COMPLETED" ] && [ "\$_has_ip" = "1" ]; then
        \$BB sleep 10
    else
        \$BB sleep 2
    fi
done
\$BB rm -f "$WATCH_PID" 2>/dev/null
EOF
    $BB chmod 755 "$WIFI_RUN_DIR/watch.sh" 2>/dev/null
    $BB setsid /bin/sh "$WIFI_RUN_DIR/watch.sh" </dev/null >/dev/null 2>&1 3>&- 4>&- 5>&- 6>&- 7>&- 8>&- 9>&- &
}

cmd_status() {
    _en=false
    _st="OFF"
    _ssid=""
    _bssid=""
    _ip=""
    _mac=""
    _rssi=0
    _freq=0
    _url=""

    if [ -d /sys/class/net/wlan0 ]; then
        _en=true
        _mac=`get_wlan_mac`
        _ip=`get_wlan_ip`
        _ws_raw=`"$WPA_CLI" -p "$WPA_CTRL" -i wlan0 status 2>/dev/null`
        _wpa_st=`printf '%s\n' "$_ws_raw" | $BB awk -F= '$1=="wpa_state"{print $2; exit}'`
        _ssid=`printf '%s\n' "$_ws_raw" | $BB awk -F= '$1=="ssid"{sub(/^ssid=/,""); print; exit}'`
        _bssid=`printf '%s\n' "$_ws_raw" | $BB awk -F= '$1=="bssid"{print $2; exit}'`
        _freq=`printf '%s\n' "$_ws_raw" | $BB awk -F= '$1=="freq"{print $2; exit}'`
        [ -n "$_freq" ] || _freq=0

        case "$_wpa_st" in
            COMPLETED)
                if [ -n "$_ip" ]; then
                    _st="CONNECTED"
                    _url="http://${_ip}:8080"
                else
                    _st="DHCP"
                fi
                _sig_raw=`"$WPA_CLI" -p "$WPA_CTRL" -i wlan0 signal_poll 2>/dev/null`
                _rssi=`printf '%s\n' "$_sig_raw" | $BB awk -F= '$1=="RSSI"{print $2; exit}'`
                [ -n "$_rssi" ] || _rssi=0
                ;;
            SCANNING)
                _st="SCANNING"
                ;;
            AUTHENTICATING|ASSOCIATING|ASSOCIATED|4WAY_HANDSHAKE|GROUP_HANDSHAKE)
                _st="CONNECTING"
                ;;
            *)
                _st="DISCONNECTED"
                ;;
        esac
        write_status_cache 1 "$_st" "$_ssid" "$_ip" "$_rssi"
    else
        write_status_cache 0 "OFF" "" "" "0"
    fi

    _saved=`list_saved_ssids_json`
    [ -n "$_saved" ] || _saved="[]"
    printf '{"ok":true,"enabled":%s,"state":"%s","ssid":"%s","bssid":"%s","ip":"%s","url":"%s","mac":"%s","rssi":%s,"freq":%s,"saved":%s}\n' \
        "$_en" "$_st" \
        "$(printf '%s' "$_ssid" | json_escape)" \
        "$(printf '%s' "$_bssid" | json_escape)" \
        "$(printf '%s' "$_ip" | json_escape)" \
        "$(printf '%s' "$_url" | json_escape)" \
        "$(printf '%s' "$_mac" | json_escape)" \
        "$_rssi" "$_freq" "$_saved"
}

wifi_on_internal() {
    ensure_wpa_conf
    ensure_dhcp_script

    # 1. Load kernel modules if needed
    # wlan_mt8590.ko 依赖 mtk_stp_wmt_soc 的 mtk_wcn_wmt_wlan_reg/unreg 符号；后者由 WMT 服务
    # 在开机 ~22-26s 才 insmod，早于它加载会报 Unknown symbol（开机 WiFi 偶发失败的根因）。
    # 这里先等依赖模块出现（最多 ~30s），再带重试地 insmod wlan。
    _w=0
    while ! $BB grep -q '^mtk_stp_wmt_soc ' /proc/modules 2>/dev/null && [ "$_w" -lt 30 ]; do
        $BB sleep 1
        _w=$((_w + 1))
    done
    $BB grep -q '^cfg80211 ' /proc/modules 2>/dev/null || { $BB insmod "$WIFI_BIN_DIR/cfg80211.ko" >>"$LOG_FILE" 2>&1 || $BB grep -q '^cfg80211 ' /proc/modules 2>/dev/null; } || return 1
    $BB grep -q '^mtk_wmt_wifi_soc ' /proc/modules 2>/dev/null || { $BB insmod "$WIFI_BIN_DIR/mtk_wmt_wifi_soc.ko" >>"$LOG_FILE" 2>&1 || $BB grep -q '^mtk_wmt_wifi_soc ' /proc/modules 2>/dev/null; } || return 2
    if ! $BB grep -q '^wlan_mt8590 ' /proc/modules 2>/dev/null; then
        _t=0
        while [ "$_t" -lt 8 ]; do
            $BB insmod "$WIFI_BIN_DIR/wlan_mt8590.ko" >>"$LOG_FILE" 2>&1
            $BB grep -q '^wlan_mt8590 ' /proc/modules 2>/dev/null && break
            _t=$((_t + 1))
            $BB sleep 3
        done
        $BB grep -q '^wlan_mt8590 ' /proc/modules 2>/dev/null || return 3
    fi

    # 2. Power on Wi-Fi via /dev/wmtWifi if wlan0 not yet created
    [ -c /dev/wmtWifi ] || mknod /dev/wmtWifi c 153 0 2>/dev/null
    if [ ! -d /sys/class/net/wlan0 ]; then
        echo 1 > /dev/wmtWifi 2>>"$LOG_FILE"
        _w=0
        while [ ! -d /sys/class/net/wlan0 ] && [ "$_w" -lt 100 ]; do
            $BB usleep 200000 2>/dev/null || $BB sleep 1
            _w=$((_w + 1))
        done
    fi
    [ -d /sys/class/net/wlan0 ] || return 4

    $BB ifconfig wlan0 up 2>>"$LOG_FILE"

    # 3. Start wpa_supplicant if not running
    if ! pid_alive "$WPA_PID"; then
        $BB rm -f "$WPA_CTRL/wlan0" 2>/dev/null
        "$WPA_BIN" -B -Dnl80211 -iwlan0 -c"$WPA_CONF" -P"$WPA_PID" -f"$LOG_FILE" </dev/null >/dev/null 2>&1 3>&- 4>&- 5>&- 6>&- 7>&- 8>&- 9>&-
        _w=0
        while [ ! -S "$WPA_CTRL/wlan0" ] && [ "$_w" -lt 25 ]; do
            $BB usleep 100000 2>/dev/null || $BB sleep 1
            _w=$((_w + 1))
        done
    fi

    # 4. Start DHCP auto-watcher for saved networks
    start_dhcp_watcher
    return 0
}

cmd_on() {
    acquire_lock || { printf '{"ok":false,"error":"busy"}\n'; return 1; }
    wifi_on_internal
    _rc=$?
    release_lock
    if [ "$_rc" != "0" ]; then
        printf '{"ok":false,"error":"wifi_on failed (rc=%s)"}\n' "$_rc"
        return 1
    fi
    cmd_status
}

cmd_off() {
    acquire_lock || { printf '{"ok":false,"error":"busy"}\n'; return 1; }
    stop_daemons
    if [ -d /sys/class/net/wlan0 ]; then
        $BB ifconfig wlan0 0.0.0.0 down 2>/dev/null
    fi
    [ -c /dev/wmtWifi ] || mknod /dev/wmtWifi c 153 0 2>/dev/null
    if [ -c /dev/wmtWifi ]; then
        echo 0 > /dev/wmtWifi 2>>"$LOG_FILE"
        $BB usleep 300000 2>/dev/null || $BB sleep 1
    fi
    $BB grep -q '^wlan_mt8590 ' /proc/modules 2>/dev/null && rmmod wlan_mt8590 2>>"$LOG_FILE" || true
    $BB grep -q '^mtk_wmt_wifi_soc ' /proc/modules 2>/dev/null && rmmod mtk_wmt_wifi_soc 2>>"$LOG_FILE" || true
    $BB grep -q '^cfg80211 ' /proc/modules 2>/dev/null && rmmod cfg80211 2>>"$LOG_FILE" || true
    write_status_cache 0 "OFF" "" "" "0"
    release_lock
    cmd_status
}

cmd_scan() {
    if [ ! -d /sys/class/net/wlan0 ]; then
        printf '{"ok":false,"error":"Wi-Fi 未开启，请先打开 Wi-Fi","aps":[]}\n'
        return 1
    fi
    _aps=`"$SCAN_BIN" wlan0 --json 2>/dev/null`
    [ -n "$_aps" ] || _aps="[]"
    _saved=`list_saved_ssids_json`
    [ -n "$_saved" ] || _saved="[]"
    printf '{"ok":true,"aps":%s,"saved":%s}\n' "$_aps" "$_saved"
}

wpa_escape() {
    $BB awk '
    BEGIN { ORS="" }
    {
        gsub(/\\/, "\\\\")
        gsub(/"/, "\\\"")
        gsub(/\r/, "")
        if (NR > 1) printf " "
        printf "%s", $0
    }'
}

upsert_network_conf() {
    _t_ssid="$1"
    _t_psk="$2"
    ensure_wpa_conf
    # Remove any existing network block with exact matching ssid="..." OR broken empty ssid=""
    $BB awk -v target="$_t_ssid" '
    BEGIN { in_blk=0; blk=""; skip=0 }
    /^[ \t]*network=\{/ { in_blk=1; blk=$0 "\n"; skip=0; next }
    in_blk {
        blk = blk $0 "\n"
        if ($0 ~ /^[ \t]*ssid="/) {
            line=$0
            sub(/^[ \t]*ssid="/, "", line)
            sub(/"[ \t]*$/, "", line)
            if (line == target || line == "") skip=1
        }
        if ($0 ~ /^[ \t]*\}/) {
            if (!skip) printf "%s", blk
            in_blk=0; blk=""; skip=0
        }
        next
    }
    { print }
    ' "$WPA_CONF" > "$WPA_CONF.tmp" 2>/dev/null && $BB mv "$WPA_CONF.tmp" "$WPA_CONF"

    # Append new network block cleanly escaped via awk (never backtick sed!)
    _esc_ssid=$(printf '%s' "$_t_ssid" | wpa_escape)
    if [ -n "$_t_psk" ]; then
        _esc_psk=$(printf '%s' "$_t_psk" | wpa_escape)
        cat << EOF >> "$WPA_CONF"

network={
	ssid="$_esc_ssid"
	psk="$_esc_psk"
	key_mgmt=WPA-PSK
	scan_ssid=1
	priority=10
}
EOF
    else
        cat << EOF >> "$WPA_CONF"

network={
	ssid="$_esc_ssid"
	key_mgmt=NONE
	scan_ssid=1
	priority=10
}
EOF
    fi
    $BB chmod 600 "$WPA_CONF" 2>/dev/null
}

remove_network_conf() {
    _t_ssid="$1"
    ensure_wpa_conf
    $BB awk -v target="$_t_ssid" '
    BEGIN { in_blk=0; blk=""; skip=0 }
    /^[ \t]*network=\{/ { in_blk=1; blk=$0 "\n"; skip=0; next }
    in_blk {
        blk = blk $0 "\n"
        if ($0 ~ /^[ \t]*ssid="/) {
            line=$0
            sub(/^[ \t]*ssid="/, "", line)
            sub(/"[ \t]*$/, "", line)
            if (line == target) skip=1
        }
        if ($0 ~ /^[ \t]*\}/) {
            if (!skip) printf "%s", blk
            in_blk=0; blk=""; skip=0
        }
        next
    }
    { print }
    ' "$WPA_CONF" > "$WPA_CONF.tmp" 2>/dev/null && $BB mv "$WPA_CONF.tmp" "$WPA_CONF"
    $BB chmod 600 "$WPA_CONF" 2>/dev/null
}

cmd_connect() {
    _ssid="$1"
    _psk="$2"
    _use_saved="$3"
    if [ -z "$_ssid" ]; then
        printf '{"ok":false,"error":"SSID 不能为空"}\n'
        return 1
    fi
    if [ "$_use_saved" != "1" ] && [ -n "$_psk" ]; then
        _plen=${#_psk}
        if [ "$_plen" -lt 8 ] || [ "$_plen" -gt 63 ]; then
            printf '{"ok":false,"error":"WPA2 密码长度需为 8~63 位（当前 %s 位）"}\n' "$_plen"
            return 1
        fi
    fi

    acquire_lock || { printf '{"ok":false,"error":"busy"}\n'; return 1; }
    wifi_on_internal
    _rc=$?
    if [ "$_rc" != "0" ]; then
        release_lock
        printf '{"ok":false,"error":"开启 Wi-Fi 失败 (rc=%s)"}\n' "$_rc"
        return 1
    fi

    # Update conf unless connecting purely via already-saved credentials
    if [ "$_use_saved" != "1" ]; then
        upsert_network_conf "$_ssid" "$_psk"
    fi

    # Flush old IP before switching network
    if pid_alive "$DHCP_PID"; then
        kill `$BB cat "$DHCP_PID"` 2>/dev/null
        $BB rm -f "$DHCP_PID" 2>/dev/null
    fi
    $BB ifconfig wlan0 0.0.0.0 2>/dev/null

    "$WPA_CLI" -p "$WPA_CTRL" -i wlan0 reconfigure >/dev/null 2>&1
    # Find network id matching target SSID
    _nid=`"$WPA_CLI" -p "$WPA_CTRL" -i wlan0 list_networks 2>/dev/null | $BB awk -F '\t' -v t="$_ssid" 'NR>1 && $2==t {print $1; exit}'`
    if [ -n "$_nid" ]; then
        "$WPA_CLI" -p "$WPA_CTRL" -i wlan0 select_network "$_nid" >/dev/null 2>&1
        "$WPA_CLI" -p "$WPA_CTRL" -i wlan0 enable_network "$_nid" >/dev/null 2>&1
    else
        "$WPA_CLI" -p "$WPA_CTRL" -i wlan0 reconnect >/dev/null 2>&1
    fi

    # Wait up to 10s for WPA association + 4-way handshake
    _w=0
    _conn=0
    while [ "$_w" -lt 20 ]; do
        _ws=`"$WPA_CLI" -p "$WPA_CTRL" -i wlan0 status 2>/dev/null | $BB awk -F= '$1=="wpa_state"{print $2; exit}'`
        if [ "$_ws" = "COMPLETED" ]; then
            _conn=1
            break
        fi
        $BB usleep 500000 2>/dev/null || $BB sleep 1
        _w=$((_w + 1))
    done

    if [ "$_conn" = "1" ]; then
        ensure_dhcp_script
        $BB udhcpc -i wlan0 -n -q -t 5 -T 2 -s "$DHCP_SCRIPT" >>"$LOG_FILE" 2>&1 || true
    fi

    release_lock
    cmd_status
}

cmd_disconnect() {
    acquire_lock || { printf '{"ok":false,"error":"busy"}\n'; return 1; }
    if [ -d /sys/class/net/wlan0 ]; then
        "$WPA_CLI" -p "$WPA_CTRL" -i wlan0 disconnect >/dev/null 2>&1 || true
        if pid_alive "$DHCP_PID"; then
            kill `$BB cat "$DHCP_PID"` 2>/dev/null
            $BB rm -f "$DHCP_PID" 2>/dev/null
        fi
        $BB ifconfig wlan0 0.0.0.0 2>/dev/null
        $BB rm -f "$WIFI_RUN_DIR/lease.env" 2>/dev/null
    fi
    release_lock
    cmd_status
}

cmd_forget() {
    _ssid="$1"
    [ -n "$_ssid" ] || { printf '{"ok":false,"error":"SSID 不能为空"}\n'; return 1; }
    acquire_lock || { printf '{"ok":false,"error":"busy"}\n'; return 1; }
    remove_network_conf "$_ssid"
    if [ -d /sys/class/net/wlan0 ] && [ -S "$WPA_CTRL/wlan0" ]; then
        "$WPA_CLI" -p "$WPA_CTRL" -i wlan0 reconfigure >/dev/null 2>&1 || true
    fi
    release_lock
    cmd_status
}

case "$1" in
    status)     cmd_status ;;
    on)         cmd_on ;;
    off)        cmd_off ;;
    scan)       cmd_scan ;;
    connect)    cmd_connect "$2" "$3" "0" ;;
    connect_saved) cmd_connect "$2" "" "1" ;;
    disconnect) cmd_disconnect ;;
    forget)     cmd_forget "$2" ;;
    *)
        printf '{"ok":false,"error":"usage: a40_wifi.sh {status|on|off|scan|connect|connect_saved|disconnect|forget}"}\n'
        exit 1
        ;;
esac
