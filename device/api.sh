#!/bin/sh

# Fast path for LAN streaming control: exec a40_lan.sh before parsing this whole
# script (saves the multi-fork query parse + mkdir on the latency-critical path).
# Only the exact streaming actions are matched (lan_cache & co. stay on the slow path).
case "${QUERY_STRING%%&*}" in
    cmd=lan_play|cmd=lan_pause|cmd=lan_resume|cmd=lan_stop|cmd=lan_seek|cmd=lan_volume|cmd=lan_status)
        _la="${QUERY_STRING#cmd=}"; _la="${_la%%&*}"
        _lsh="${A40_SCRIPT_DIR:-/system/etc/cfw_web}/a40_lan.sh"
        [ -x "$_lsh" ] && exec "$_lsh" "$_la"
        ;;
esac

BB=/xbin/busybox
[ -x "$BB" ] || BB=""

SYS_BASE="${A40_SYS_BASE:-}"
DATA_DIR="${A40_DATA_DIR:-/data/a40_feat}"
CFW_DIR="${A40_CFW_DIR:-/contents/CFW}"
TMP_DIR="${A40_TMP_DIR:-/tmp}"
VAR_SHOT_DIR="${A40_VAR_SHOT_DIR:-/var/a40_screenshots}"
VAR_REC_DIR="${A40_VAR_REC_DIR:-/var/a40_recordings}"
BIN_KEYD="${A40_KEYD_BIN:-/system/etc/cfw_web/bin/a40_keyd}"
BIN_MENU="${A40_MENU_BIN:-/system/etc/cfw_web/bin/a40_menu}"
BIN_BTHID="${A40_BTHID_BIN:-/system/etc/cfw_web/bin/a40_bthid}"
BIN_STC="${A40_STC_BIN:-/system/etc/cfw_web/bin/a40_stc}"
BIN_ACLAB="${A40_ACLAB_BIN:-/system/etc/cfw_web/bin/a40_aclab}"
BIN_REC="${A40_REC_BIN:-/system/etc/cfw_web/bin/a40_rec}"
BIN_DNC_TUNE="${A40_DNC_TUNE_BIN:-/system/etc/cfw_web/bin/a40_dnc_tune}"
SCRIPT_DIR="${A40_SCRIPT_DIR:-/system/etc/cfw_web}"
AMIXER="${A40_AMIXER:-/system/bin/amixer}"

$BB mkdir -p "$DATA_DIR" "$VAR_SHOT_DIR" 2>/dev/null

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

read_line_raw() {
    _r=""
    if [ -r "$1" ]; then
        IFS= read -r _r < "$1" 2>/dev/null
    fi
    printf '%s' "$_r"
}

read_num_or_zero() {
    _v=""
    if [ -r "$1" ]; then
        IFS= read -r _v < "$1" 2>/dev/null
    fi
    _v="${_v%% *}"
    case "$_v" in
        ''|*[!0-9-]*) echo "0" ;;
        *) echo "$_v" ;;
    esac
}

estimate_soc() {
    _mv="$1"
    _st="$2"
    [ "$_mv" -le 0 ] 2>/dev/null && { echo "0"; return; }
    if [ "$_st" = "Charging" ]; then
        _rest=$((_mv - 35))
    else
        _rest="$_mv"
    fi
    if [ "$_rest" -le 3350 ]; then
        echo "0"
    elif [ "$_rest" -lt 3680 ]; then
        echo $(( (_rest - 3350) * 10 / 330 ))
    elif [ "$_rest" -lt 3750 ]; then
        echo $(( 10 + (_rest - 3680) * 15 / 70 ))
    elif [ "$_rest" -lt 3840 ]; then
        echo $(( 25 + (_rest - 3750) * 25 / 90 ))
    elif [ "$_rest" -lt 3960 ]; then
        echo $(( 50 + (_rest - 3840) * 25 / 120 ))
    elif [ "$_rest" -lt 4060 ]; then
        echo $(( 75 + (_rest - 3960) * 15 / 100 ))
    elif [ "$_rest" -lt 4180 ]; then
        echo $(( 90 + (_rest - 4060) * 10 / 120 ))
    else
        echo "100"
    fi
}

url_decode() {
    $BB awk '
    BEGIN {
        for (i = 0; i < 256; i++) hex[sprintf("%02X", i)] = sprintf("%c", i)
        for (i = 0; i < 256; i++) hex[sprintf("%02x", i)] = sprintf("%c", i)
    }
    {
        gsub(/\+/, " ")
        out = ""
        n = length($0)
        i = 1
        while (i <= n) {
            c = substr($0, i, 1)
            if (c == "%" && i + 2 <= n) {
                h = substr($0, i + 1, 2)
                if (h in hex) {
                    out = out hex[h]
                    i += 3
                    continue
                }
            }
            out = out c
            i++
        }
        print out
    }'
}

get_qs_param() {
    key="$1"
    printf '%s' "$QUERY_STRING" | $BB tr '&' '\n' | $BB awk -F '=' -v k="$key" '$1 == k {print $2; exit}' | url_decode
}

read_post_body() {
    if [ -n "$CONTENT_LENGTH" ] && [ "$CONTENT_LENGTH" -gt 0 ] 2>/dev/null; then
        $BB head -c "$CONTENT_LENGTH"
    elif [ "$REQUEST_METHOD" = "POST" ]; then
        $BB cat
    fi
}

is_contents_mounted() {
    $BB grep -q ' /contents ' "${SYS_BASE}/proc/mounts" 2>/dev/null
}

active_settings_file() {
    if is_contents_mounted && [ -f "$CFW_DIR/feat_settings.txt" ]; then
        echo "$CFW_DIR/feat_settings.txt"
    elif [ -f "$DATA_DIR/pending_settings.txt" ]; then
        echo "$DATA_DIR/pending_settings.txt"
    elif [ -f "$DATA_DIR/feat_settings.txt" ]; then
        echo "$DATA_DIR/feat_settings.txt"
    else
        echo ""
    fi
}

acquire_settings_lock() {
    _lk="$TMP_DIR/.a40_settings.lock"
    _i=0
    while ! $BB mkdir "$_lk" 2>/dev/null; do
        _i=$((_i + 1))
        if [ "$_i" -ge 40 ]; then
            $BB rmdir "$_lk" 2>/dev/null || $BB rm -rf "$_lk" 2>/dev/null
            $BB mkdir "$_lk" 2>/dev/null
            break
        fi
        $BB usleep 50000 2>/dev/null || $BB sleep 1
    done
}

release_settings_lock() {
    $BB rmdir "$TMP_DIR/.a40_settings.lock" 2>/dev/null
}

# Atomically update one or more KEY=VAL pairs in feat_settings.txt (locked, PID-unique tmp, sanity-checked)
persist_settings_batch() {
    [ "$#" -gt 0 ] || return 0
    acquire_settings_lock
    CUR_F=`active_settings_file`
    if [ ! -s "$CUR_F" ] || ! $BB grep -q '^FM=' "$CUR_F" 2>/dev/null; then
        if [ -s "$DATA_DIR/feat_settings.bak" ] && $BB grep -q '^FM=' "$DATA_DIR/feat_settings.bak" 2>/dev/null; then
            CUR_F="$DATA_DIR/feat_settings.bak"
        fi
    fi
    TMP_F="$TMP_DIR/.persist_kv.$$.tmp"
    KV_LIST=""
    for _pair in "$@"; do
        KV_LIST="${KV_LIST}${_pair}
"
    done
    if [ -n "$CUR_F" ] && [ -s "$CUR_F" ]; then
        $BB tr -d '\r' < "$CUR_F" | $BB awk -v kv="$KV_LIST" '
            BEGIN {
                n = split(kv, arr, "\n")
                for (i = 1; i <= n; i++) {
                    if (arr[i] == "") continue
                    p = index(arr[i], "=")
                    if (p > 1) {
                        k = substr(arr[i], 1, p - 1)
                        v = substr(arr[i], p + 1)
                        upd[k] = v
                        order[++cnt] = k
                    }
                }
            }
            {
                p = index($0, "=")
                if (p > 1 && substr($0, 1, 1) != "#") {
                    k = substr($0, 1, p - 1)
                    if (k in upd) {
                        if (!(k in done)) {
                            print k "=" upd[k]
                            done[k] = 1
                        }
                        next
                    }
                }
                print
            }
            END {
                for (i = 1; i <= cnt; i++) {
                    k = order[i]
                    if (!(k in done)) {
                        print k "=" upd[k]
                        done[k] = 1
                    }
                }
            }
        ' > "$TMP_F"
    else
        printf '%s' "$KV_LIST" > "$TMP_F"
    fi
    LINES=`$BB wc -l < "$TMP_F" 2>/dev/null | $BB tr -d ' \t\r\n'`
    if [ -s "$TMP_F" ] && [ "${LINES:-0}" -ge 3 ]; then
        $BB cp -f "$TMP_F" "$DATA_DIR/feat_settings.txt.tmp.$$"
        $BB mv -f "$DATA_DIR/feat_settings.txt.tmp.$$" "$DATA_DIR/feat_settings.txt"
        if $BB grep -q '^FM=' "$TMP_F" 2>/dev/null && [ "${LINES:-0}" -ge 10 ]; then
            $BB cp -f "$TMP_F" "$DATA_DIR/feat_settings.bak"
        fi
        if is_contents_mounted; then
            $BB mkdir -p "$CFW_DIR" 2>/dev/null
            $BB cp -f "$TMP_F" "$CFW_DIR/feat_settings.txt.tmp.$$"
            $BB mv -f "$CFW_DIR/feat_settings.txt.tmp.$$" "$CFW_DIR/feat_settings.txt"
            $BB rm -f "$DATA_DIR/pending_settings.txt"
        else
            $BB cp -f "$TMP_F" "$DATA_DIR/pending_settings.txt.tmp.$$"
            $BB mv -f "$DATA_DIR/pending_settings.txt.tmp.$$" "$DATA_DIR/pending_settings.txt"
        fi
        $BB sync 2>/dev/null
    fi
    $BB rm -f "$TMP_F"
    release_settings_lock
}

persist_setting_kv() {
    persist_settings_batch "$1=$2"
}

read_kv_default() {
    file="$1"
    key="$2"
    def="$3"
    if [ -n "$file" ] && [ -f "$file" ]; then
        v=`$BB tr -d '\r' < "$file" | $BB awk -F '=' -v k="$key" '$1 == k {print $2; exit}' | $BB tr -d ' \t'`
        if [ -n "$v" ]; then
            echo "$v"
            return
        fi
    fi
    echo "$def"
}

get_amixer_val() {
    [ -x "$AMIXER" ] || { echo "-1"; return; }
    "$AMIXER" cget "numid=$1" 2>/dev/null | $BB awk -F '=' '/: values=/{print $2; exit}' | $BB tr -d ' \r\n'
}

set_nc_mode() {
    val="$1"
    [ -x "$AMIXER" ] || return 1
    case "$val" in
        0) "$AMIXER" cset numid=1 0 >/dev/null 2>&1; "$AMIXER" cset numid=2 0 >/dev/null 2>&1 ;;
        1|2|3|4) "$AMIXER" cset numid=1 "$val" >/dev/null 2>&1; "$AMIXER" cset numid=2 1 >/dev/null 2>&1 ;;
        5|6|7) "$AMIXER" cset numid=1 "$val" >/dev/null 2>&1; "$AMIXER" cset numid=2 2 >/dev/null 2>&1 ;;
        *) return 1 ;;
    esac
}

proc_running() {
    pat="$1"
    $BB ps 2>/dev/null | $BB grep -v grep | $BB grep -q "$pat"
}

pid_alive() {
    pf="$1"
    [ -f "$pf" ] || return 1
    p=`$BB cat "$pf" 2>/dev/null | $BB tr -d ' \r\n'`
    [ -n "$p" ] && [ -d "${SYS_BASE}/proc/$p" ]
}

json_header() {
    printf "Content-Type: application/json; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"
}

# ---- remote flash (fw_*): whitelisted system files over LAN HTTP ----
# fw_put: POST binary body with ?cmd=fw_put&target=<name>&md5=<hex>[&restart=panel|keyd]
#   receive to /tmp -> size+md5 check -> syntax check (scripts) -> remount rw
#   -> backup to /data/a40_fw/backups -> atomic mv -> remount ro -> optional restart
fw_target_paths() {
    case "$1" in
        panel)     echo "/system/etc/.a40_feat/bin/a40_panel" ;;
        keyd)      echo "/system/etc/.a40_feat/bin/a40_keyd" ;;
        api)       echo "/system/etc/cfw_web/api.sh /system/etc/cfw_web/www/cgi-bin/api.sh" ;;
        lan)       echo "/system/etc/cfw_web/a40_lan.sh" ;;
        tools)     echo "/system/etc/cfw_web/a40_tools.sh" ;;
        photos)    echo "/system/etc/cfw_web/a40_photos.sh" ;;
        start_web) echo "/system/etc/cfw_web/start_web.sh" ;;
        index)     echo "/system/etc/cfw_web/www/index.html" ;;
        on_key)    echo "/system/etc/.a40_feat/on_key_action.sh" ;;
        wifi)      echo "/system/etc/cfw_wifi/a40_wifi.sh" ;;
        wifi_boot) echo "/system/etc/cfw_wifi/wifi_boot_cfw.sh" ;;
        mix)       echo "/system/etc/cfw_web/bin/a40_mix" ;;
        guard)     echo "/system/etc/cfw_web/a40_keyd_guard.sh" ;;
        uiguard)   echo "/system/etc/cfw_web/a40_ui_guard.sh" ;;
        *) return 1 ;;
    esac
}
fw_target_kind() {
    case "$1" in
        panel|keyd|mix) echo "bin 755" ;;
        index)      echo "text 644" ;;
        *)          echo "script 755" ;;
    esac
}
fw_system_rw() {
    $BB mount -o rw,remount /system 2>/dev/null
    case "`$BB awk '$2=="/system"{print $4}' /proc/mounts 2>/dev/null`" in
        rw,*|*,rw,*|*,rw) return 0 ;;
    esac
    /system/bin/mount -o rw,remount /system 2>/dev/null || mount -o rw,remount /system 2>/dev/null
    case "`$BB awk '$2=="/system"{print $4}' /proc/mounts 2>/dev/null`" in
        rw,*|*,rw,*|*,rw) return 0 ;;
    esac
    return 1
}
fw_system_ro() {
    $BB mount -o ro,remount /system 2>/dev/null
    /system/bin/mount -o ro,remount /system 2>/dev/null || mount -o ro,remount /system 2>/dev/null
    $BB awk '$2=="/system"{print $4}' /proc/mounts 2>/dev/null
}
fw_wait_gone() {
    _pid="$1"; _w=0
    while [ -n "$_pid" ] && [ -d "/proc/$_pid" ] && [ "$_w" -lt 80 ]; do
        $BB usleep 100000 2>/dev/null || $BB sleep 1
        _w=$((_w + 1))
    done
    [ -z "$_pid" ] || [ ! -d "/proc/$_pid" ]
}

CMD=`get_qs_param cmd`
[ -n "$CMD" ] || CMD="status"

case "$CMD" in
    status)
        json_header
        CAP=`read_num_or_zero "${SYS_BASE}/sys/class/power_supply/battery/capacity"`
        MV=`read_num_or_zero "${SYS_BASE}/sys/bus/i2c/devices/2-006b/battery_mv"`
        BSTAT=`read_line_raw "${SYS_BASE}/sys/class/power_supply/battery/status"`
        BHEALTH=`read_line_raw "${SYS_BASE}/sys/class/power_supply/battery/health"`
        FW=`read_line_raw "${SYS_BASE}/sys/bus/i2c/devices/2-006b/fully_weakly"`
        DIAG=`read_line_raw "${SYS_BASE}/sys/bus/i2c/devices/2-006b/diag_draw"`
        UON=`read_num_or_zero "${SYS_BASE}/sys/class/power_supply/usb/online"`
        DON=`read_num_or_zero "${SYS_BASE}/sys/class/power_supply/dc/online"`
        UAUD=`read_num_or_zero "${SYS_BASE}/sys/class/switch/usb_audio/state"`
        EST_SOC=`estimate_soc "$MV" "$BSTAT"`

        CURF=`read_num_or_zero "${SYS_BASE}/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq"`
        MINF=`read_num_or_zero "${SYS_BASE}/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq"`
        MAXF=`read_num_or_zero "${SYS_BASE}/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq"`
        GOV=`read_line_raw "${SYS_BASE}/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor"`
        ONLINE=`read_line_raw "${SYS_BASE}/sys/devices/system/cpu/online"`
        T_CPU=`read_num_or_zero "${SYS_BASE}/sys/class/thermal/thermal_zone0/temp"`
        T_PMIC=`read_num_or_zero "${SYS_BASE}/sys/class/thermal/thermal_zone1/temp"`
        T_ABB=`read_num_or_zero "${SYS_BASE}/sys/class/thermal/thermal_zone2/temp"`
        BTEMP_MV=`read_num_or_zero "${SYS_BASE}/sys/bus/i2c/devices/2-006b/battery_temp_mv"`
        CPU1_ON=`read_num_or_zero "${SYS_BASE}/sys/devices/system/cpu/cpu1/online"`
        NCPU=$((1 + CPU1_ON))
        case "${CURF}_${NCPU}" in
            1300000_2) CPU_MW=824 ;;
            1196000_2) CPU_MW=623 ;;
            1300000_1) CPU_MW=549 ;;
            1040000_2) CPU_MW=509 ;;
            747500_2)  CPU_MW=417 ;;
            1196000_1) CPU_MW=397 ;;
            598000_2)  CPU_MW=370 ;;
            1040000_1) CPU_MW=318 ;;
            747500_1)  CPU_MW=266 ;;
            *)         CPU_MW=239 ;;
        esac

        MEM_LINE=`$BB awk '
            /^MemTotal:/{mt=$2}
            /^MemFree:/{mf=$2}
            /^Cached:/{mc=$2}
            /^SwapTotal:/{st=$2}
            /^SwapFree:/{sf=$2}
            END{printf "%d %d %d %d %d\n", mt+0, mf+0, mc+0, st+0, sf+0}
        ' "${SYS_BASE}/proc/meminfo" 2>/dev/null`
        set -- ${MEM_LINE:-0 0 0 0 0}
        MTOT="${1:-0}"; MFREE="${2:-0}"; MCACHED="${3:-0}"; STOTAL="${4:-0}"; SFREE="${5:-0}"
        SUSED=$((STOTAL - SFREE))

        M0SCH=`read_line_raw "${SYS_BASE}/sys/block/mmcblk0/queue/scheduler"`
        M0RA=`read_num_or_zero "${SYS_BASE}/sys/block/mmcblk0/queue/read_ahead_kb"`
        M1SCH=`read_line_raw "${SYS_BASE}/sys/block/mmcblk1/queue/scheduler"`
        M1RA=`read_num_or_zero "${SYS_BASE}/sys/block/mmcblk1/queue/read_ahead_kb"`
        CMNT=false
        is_contents_mounted && CMNT=true

        if [ -x "$AMIXER" ]; then
            MIX_LINE=`"$AMIXER" contents 2>/dev/null | $BB awk '
                BEGIN { v33=-1; v1=-1; v2=-1; v10=-1; v29=-1; v40=-1; v26=-1; v3=-1; v4=-1; v5=-1; v7=-1; v31=-1; nid="" }
                /^numid=/ {
                    nid=$1
                    sub(/^numid=/, "", nid)
                    sub(/,.*$/, "", nid)
                }
                /: values=/ {
                    val=$0
                    sub(/^.*: values=/, "", val)
                    gsub(/[ \r\t]/, "", val)
                    if (nid=="33") v33=val
                    else if (nid=="1") v1=val
                    else if (nid=="2") v2=val
                    else if (nid=="10") v10=val
                    else if (nid=="29") v29=val
                    else if (nid=="40") v40=val
                    else if (nid=="26") v26=val
                    else if (nid=="3") v3=val
                    else if (nid=="4") v4=val
                    else if (nid=="5") v5=val
                    else if (nid=="7") v7=val
                    else if (nid=="31") v31=val
                    nid=""
                }
                END { printf "%s %s %s %s %s %s %s %s %s %s %s %s\n", v33, v1, v2, v10, v29, v40, v26, v3, v4, v5, v7, v31 }
            '`
        else
            MIX_LINE="-1 -1 -1 -1 -1 -1 -1 -1 -1 -1 -1 -1"
        fi
        set -- ${MIX_LINE:--1 -1 -1 -1 -1 -1 -1 -1 -1 -1 -1 -1}
        JACK="${1:--1}"; NCM="${2:--1}"; NCS="${3:--1}"; VOL="${4:--1}"; GAIN="${5:--1}"; LAT="${6:--1}"; ANALOG="${7:--1}"
        NC_UG="${8:--1}"; NC_BL="${9:--1}"; NC_BR="${10:--1}"; NC_AG="${11:--1}"; NC_HP="${12:--1}"

        FSTART=`read_line_raw "${SYS_BASE}/sys/class/android_usb/android0/f_audio_func/f_start"`
        FSTART="${FSTART%% *}"
        FTHRESH=`read_line_raw "${SYS_BASE}/sys/class/android_usb/android0/f_audio_func/f_thresh"`
        FTHRESH="${FTHRESH%% *}"
        USB_FN=`read_line_raw "${SYS_BASE}/sys/class/android_usb/android0/functions"`

        K_RUN=false; pid_alive "$TMP_DIR/a40_keyd.pid" && K_RUN=true
        C_RUN=false; pid_alive "$TMP_DIR/a40_chg_guard.pid" && C_RUN=true
        S_RUN=false; pid_alive "$TMP_DIR/a40_cpu_scene.pid" && S_RUN=true
        R_RUN=false; $BB grep -q 'rndis0:' "${SYS_BASE}/proc/net/dev" 2>/dev/null && R_RUN=true
        STC_RUN=false; pid_alive "$TMP_DIR/a40_stc.pid" && STC_RUN=true
        ACLAB_RUN=false; pid_alive "$TMP_DIR/a40_aclab.pid" && ACLAB_RUN=true
        REC_RUN=false; pid_alive "$TMP_DIR/a40_rec.pid" && REC_RUN=true
        STC_ST=`read_kv_default "$TMP_DIR/a40_stc.state" STATE STOPPED`
        STC_DB=`read_kv_default "$TMP_DIR/a40_stc.state" DBFS -120.0`
        STC_FL=`read_kv_default "$TMP_DIR/a40_stc.state" FLOOR -90.0`
        STC_VR=`read_kv_default "$TMP_DIR/a40_stc.state" VRATIO 0.00`
        STC_PC=`read_kv_default "$TMP_DIR/a40_stc.state" PITCH 0.00`
        STC_CAL=`read_kv_default "$TMP_DIR/a40_stc.state" CAL 0`
        STC_TR=`read_kv_default "$TMP_DIR/a40_stc.state" TRIGGERS 0`
        REC_ST=`read_kv_default "$TMP_DIR/a40_rec.state" STATE STOPPED`
        REC_FILE=`read_kv_default "$TMP_DIR/a40_rec.state" FILE ""`
        REC_SEC=`read_kv_default "$TMP_DIR/a40_rec.state" SEC 0`
        REC_BYTES=`read_kv_default "$TMP_DIR/a40_rec.state" BYTES 0`
        REC_LDB=`read_kv_default "$TMP_DIR/a40_rec.state" L_DB -90.0`
        REC_RDB=`read_kv_default "$TMP_DIR/a40_rec.state" R_DB -90.0`
        UM_KO=false; [ -e /dev/a40_uac_mic ] && UM_KO=true
        UM_RUN=false; pid_alive "$TMP_DIR/a40_usbmic.pid" && UM_RUN=true
        UM_ST=`read_kv_default "$TMP_DIR/a40_usbmic.state" STATE IDLE`
        UM_LDB=`read_kv_default "$TMP_DIR/a40_usbmic.state" L_DB -90.0`
        UM_RDB=`read_kv_default "$TMP_DIR/a40_usbmic.state" R_DB -90.0`
        UM_KI=`$BB cat /dev/a40_uac_mic 2>/dev/null | $BB tr -d '\r\n'`
        UM_AUTO=`read_num_or_zero "${SYS_BASE}/sys/module/a40_uac_mic/parameters/auto_attach"`
        DAC_CLAMP_MS=`read_num_or_zero "${SYS_BASE}/sys/module/a40_uac_mic/parameters/dac_lowlat_ms"`
        DAC_DIR=`read_num_or_zero "${SYS_BASE}/sys/module/a40_uac_mic/parameters/dac_direct"`
        UM_MODE="off"
        if [ "$UM_AUTO" = "1" ]; then
            case "$USB_FN" in
                *audio_func*) UM_MODE="combo" ;;
                *) UM_MODE="mic" ;;
            esac
        else
            case "$USB_FN" in
                *audio_func*uac_mic*|*uac_mic*audio_func*) UM_MODE="combo" ;;
                *uac_mic*) UM_MODE="mic" ;;
            esac
        fi
        CHG_STATE=`read_line_raw "$TMP_DIR/a40_chg_guard.state"`
        UP_RAW=`read_line_raw "${SYS_BASE}/proc/uptime"`
        UP_SEC="${UP_RAW%%.*}"
        UPTIME="${UP_SEC:-0}s"

        printf '{"ok":true,'
        printf '"battery":{"cap":%s,"est_soc":%s,"mv":%s,"status":"%s","health":"%s","fully_weakly":"%s","diag_draw":"%s","usb_online":%s,"dc_online":%s,"usb_audio":%s},' \
            "$CAP" "$EST_SOC" "$MV" "$(printf '%s' "$BSTAT" | json_escape)" "$(printf '%s' "$BHEALTH" | json_escape)" \
            "$(printf '%s' "$FW" | json_escape)" "$(printf '%s' "$DIAG" | json_escape)" "$UON" "$DON" "$UAUD"
        printf '"chg_guard":{"running":%s,"state":"%s"},' "$C_RUN" "$(printf '%s' "$CHG_STATE" | json_escape)"
        printf '"cpu":{"cur_freq":%s,"min_freq":%s,"max_freq":%s,"governor":"%s","online":"%s"},' \
            "$CURF" "$MINF" "$MAXF" "$(printf '%s' "$GOV" | json_escape)" "$(printf '%s' "$ONLINE" | json_escape)"
        printf '"power":{"t_cpu":%s,"t_pmic":%s,"t_abb":%s,"btemp_mv":%s,"ncpu":%s,"cpu_mw":%s},' \
            "$T_CPU" "$T_PMIC" "$T_ABB" "$BTEMP_MV" "$NCPU" "$CPU_MW"
        printf '"mem":{"total_kb":%s,"free_kb":%s,"cached_kb":%s,"zram_total_kb":%s,"zram_used_kb":%s},' \
            "$MTOT" "$MFREE" "$MCACHED" "$STOTAL" "$SUSED"
        printf '"io":{"mmc0_sched":"%s","mmc0_ra":%s,"mmc1_sched":"%s","mmc1_ra":%s,"contents_mounted":%s},' \
            "$(printf '%s' "$M0SCH" | json_escape)" "$M0RA" "$(printf '%s' "$M1SCH" | json_escape)" "$M1RA" "$CMNT"
        printf '"audio":{"jack_se":"%s","nc_mode":"%s","nc_status":"%s","nc_user_gain":"%s","nc_base_l":"%s","nc_base_r":"%s","nc_amb_gain":"%s","nc_hp_type":"%s","master_vol":"%s","smaster_gain":"%s","playback_lat":"%s","analog_in":"%s","f_start":"%s","f_thresh":"%s"},' \
            "$JACK" "$NCM" "$NCS" "$NC_UG" "$NC_BL" "$NC_BR" "$NC_AG" "$NC_HP" "$VOL" "$GAIN" "$LAT" "$ANALOG" \
            "$(printf '%s' "$FSTART" | json_escape)" "$(printf '%s' "$FTHRESH" | json_escape)"
        printf '"daemons":{"keyd":%s,"chg_guard":%s,"cpu_scene":%s,"web":true,"rndis":%s,"stc":%s,"aclab":%s,"rec":%s,"usb_functions":"%s"},' \
            "$K_RUN" "$C_RUN" "$S_RUN" "$R_RUN" "$STC_RUN" "$ACLAB_RUN" "$REC_RUN" "$(printf '%s' "$USB_FN" | json_escape)"
        printf '"stc":{"running":%s,"state":"%s","dbfs":"%s","floor":"%s","vratio":"%s","pitch":"%s","cal":%s,"triggers":%s,"aclab_running":%s},' \
            "$STC_RUN" "$(printf '%s' "$STC_ST" | json_escape)" "$STC_DB" "$STC_FL" "$STC_VR" "$STC_PC" "$STC_CAL" "$STC_TR" "$ACLAB_RUN"
        printf '"rec":{"running":%s,"state":"%s","file":"%s","sec":%s,"bytes":%s,"l_db":"%s","r_db":"%s"},' \
            "$REC_RUN" "$(printf '%s' "$REC_ST" | json_escape)" "$(printf '%s' "$REC_FILE" | json_escape)" "$REC_SEC" "$REC_BYTES" "$REC_LDB" "$REC_RDB"
        WIFI_EN=false; WIFI_ST="OFF"; WIFI_SSID=""; WIFI_IP=""; WIFI_RSSI="0"
        if [ -d /sys/class/net/wlan0 ]; then
            WIFI_EN=true
            WIFI_IP=`$BB ifconfig wlan0 2>/dev/null | $BB awk '/inet addr:/{sub(/.*inet addr:/,""); sub(/ .*/,""); print; exit}'`
            if [ -x "$SCRIPT_DIR/wifi/wpa_cli" ] && [ -S /tmp/wpa_ctrl/wlan0 ]; then
                _ws_r=`"$SCRIPT_DIR/wifi/wpa_cli" -p /tmp/wpa_ctrl -i wlan0 status 2>/dev/null`
                _wst=`printf '%s\n' "$_ws_r" | $BB awk -F= '$1=="wpa_state"{print $2; exit}'`
                WIFI_SSID=`printf '%s\n' "$_ws_r" | $BB awk -F= '$1=="ssid"{sub(/^ssid=/,""); print; exit}'`
                case "$_wst" in
                    COMPLETED) [ -n "$WIFI_IP" ] && WIFI_ST="CONNECTED" || WIFI_ST="DHCP" ;;
                    SCANNING) WIFI_ST="SCANNING" ;;
                    AUTHENTICATING|ASSOCIATING|ASSOCIATED|4WAY_HANDSHAKE|GROUP_HANDSHAKE) WIFI_ST="CONNECTING" ;;
                    *) WIFI_ST="DISCONNECTED" ;;
                esac
                if [ "$_wst" = "COMPLETED" ]; then
                    WIFI_RSSI=`"$SCRIPT_DIR/wifi/wpa_cli" -p /tmp/wpa_ctrl -i wlan0 signal_poll 2>/dev/null | $BB awk -F= '$1=="RSSI"{print $2; exit}'`
                    [ -n "$WIFI_RSSI" ] || WIFI_RSSI="0"
                fi
            else
                WIFI_ST="DISCONNECTED"
            fi
        fi
        printf '"usbmic":{"ko":%s,"running":%s,"enabled":%s,"mode":"%s","state":"%s","l_db":"%s","r_db":"%s","dac_clamp_ms":%s,"dac_direct":%s,"kinfo":"%s"},' \
            "$UM_KO" "$UM_RUN" "$( [ "$UM_AUTO" = "1" ] && echo true || echo false )" "$UM_MODE" "$(printf '%s' "$UM_ST" | json_escape)" "$UM_LDB" "$UM_RDB" "$DAC_CLAMP_MS" "$DAC_DIR" "$(printf '%s' "$UM_KI" | json_escape)"
        printf '"wifi":{"enabled":%s,"state":"%s","ssid":"%s","ip":"%s","rssi":%s},' \
            "$WIFI_EN" "$WIFI_ST" "$(printf '%s' "$WIFI_SSID" | json_escape)" "$(printf '%s' "$WIFI_IP" | json_escape)" "$WIFI_RSSI"
        printf '"device":{"uptime":"%s"}}\n' "$(printf '%s' "$UPTIME" | json_escape)"
        ;;

    get_settings)
        json_header
        SF=`active_settings_file`
        CMNT=false; is_contents_mounted && CMNT=true
        PEND=false; [ -f "$DATA_DIR/pending_settings.txt" ] && PEND=true

        FM=`read_kv_default "$SF" FM 0`
        NC=`read_kv_default "$SF" NC 0`
        CA=`read_kv_default "$SF" CA 0`
        VPT=`read_kv_default "$SF" VPT 0`
        LINEOUT=`read_kv_default "$SF" LINEOUT 0`
        NC_UPDATE_UCOM=`read_kv_default "$SF" NC_UPDATE_UCOM 0`
        NC_IN_DAC=`read_kv_default "$SF" NC_IN_DAC 1`
        PERF_TUNE=`read_kv_default "$SF" PERF_TUNE 1`
        ZRAM_MB=0
        IO_SCHED=`read_kv_default "$SF" IO_SCHED deadline`
        SD_READAHEAD=`read_kv_default "$SF" SD_READAHEAD 1024`
        CPU_SCENE=`read_kv_default "$SF" CPU_SCENE 0`
        CPU_MAX_FREQ=`read_kv_default "$SF" CPU_MAX_FREQ 1300000`
        CPU_SLEEP_MAX=`read_kv_default "$SF" CPU_SLEEP_MAX 1300000`
        DAC_LOWLAT=`read_kv_default "$SF" DAC_LOWLAT 0`
        CHG_GUARD=`read_kv_default "$SF" CHG_GUARD 1`
        CHG_LIMIT=`read_kv_default "$SF" CHG_LIMIT 85`
        CHG_DAC_LIMIT=`read_kv_default "$SF" CHG_DAC_LIMIT 75`
        CHG_HYST=`read_kv_default "$SF" CHG_HYST 5`
        CHG_STOP_CMD=`read_kv_default "$SF" CHG_STOP_CMD WEAKLY_ONLY`
        KEY_COMBO=`read_kv_default "$SF" KEY_COMBO 1`
        KEY_LOG=`read_kv_default "$SF" KEY_LOG 1`
        WEB_UI=`read_kv_default "$SF" WEB_UI 1`
        USB_RNDIS=`read_kv_default "$SF" USB_RNDIS 0`
        STC_EN=`read_kv_default "$SF" STC_EN 0`
        STC_SENS=`read_kv_default "$SF" STC_SENS 2`
        STC_THRESH_DB=`read_kv_default "$SF" STC_THRESH_DB 10`
        STC_TRIG_MS=`read_kv_default "$SF" STC_TRIG_MS 100`
        STC_HOLD=`read_kv_default "$SF" STC_HOLD 8`
        STC_DUCK=`read_kv_default "$SF" STC_DUCK 25`
        STC_AMB_MODE=`read_kv_default "$SF" STC_AMB_MODE 6`
        STC_VOICE_STRICT=`read_kv_default "$SF" STC_VOICE_STRICT 1`
        STC_ALERT=`read_kv_default "$SF" STC_ALERT 0`
        REC_GAIN_DB=`read_kv_default "$SF" REC_GAIN_DB 18`
        REC_LOWCUT=`read_kv_default "$SF" REC_LOWCUT 1`
        REC_DIR=`read_kv_default "$SF" REC_DIR /contents/MUSIC/Recordings`
        USBMIC_GAIN_DB=`read_kv_default "$SF" USBMIC_GAIN_DB 24`
        USBMIC_LOWCUT=`read_kv_default "$SF" USBMIC_LOWCUT 1`
        NC_USER_GAIN=`read_kv_default "$SF" NC_USER_GAIN 30`
        NC_BASE_L=`read_kv_default "$SF" NC_BASE_L 25`
        NC_BASE_R=`read_kv_default "$SF" NC_BASE_R 25`
        NC_AMB_GAIN=`read_kv_default "$SF" NC_AMB_GAIN 30`
        NC_HP_TYPE=`read_kv_default "$SF" NC_HP_TYPE 2`
        ASM_MODE=`read_kv_default "$SF" ASM_MODE 5`
        DNC_PRESET=`read_kv_default "$SF" DNC_PRESET stock`
        DNC_PHV_CUT=`read_kv_default "$SF" DNC_PHV_CUT 0`
        DNC_LPF_HZ=`read_kv_default "$SF" DNC_LPF_HZ 9124`
        DNC_BASS_DB=`read_kv_default "$SF" DNC_BASS_DB 0`
        DNC_BASS_HZ=`read_kv_default "$SF" DNC_BASS_HZ 160`
        DNC_MID_DB=`read_kv_default "$SF" DNC_MID_DB 0`
        DNC_MID_HZ=`read_kv_default "$SF" DNC_MID_HZ 700`
        DNC_NOTCH_HZ=`read_kv_default "$SF" DNC_NOTCH_HZ 8000`
        DNC_NOTCH_DB=`read_kv_default "$SF" DNC_NOTCH_DB -20`
        DNC_LIM_THR=`read_kv_default "$SF" DNC_LIM_THR 159`
        DNC_VOICE3_ENH=`read_kv_default "$SF" DNC_VOICE3_ENH 1`
        NC_USER_GAIN=`read_kv_default "$SF" NC_USER_GAIN 30`
        NC_BASE_L=`read_kv_default "$SF" NC_BASE_L 25`
        NC_BASE_R=`read_kv_default "$SF" NC_BASE_R 25`
        NC_AMB_GAIN=`read_kv_default "$SF" NC_AMB_GAIN 30`
        NC_HP_TYPE=`read_kv_default "$SF" NC_HP_TYPE 2`
        DNC_LPF_HZ=`read_kv_default "$SF" DNC_LPF_HZ 9124`
        DNC_BASS_DB=`read_kv_default "$SF" DNC_BASS_DB 0`
        DNC_BASS_HZ=`read_kv_default "$SF" DNC_BASS_HZ 160`
        DNC_MID_DB=`read_kv_default "$SF" DNC_MID_DB 0`
        DNC_MID_HZ=`read_kv_default "$SF" DNC_MID_HZ 700`
        DNC_NOTCH_HZ=`read_kv_default "$SF" DNC_NOTCH_HZ 8000`
        DNC_NOTCH_DB=`read_kv_default "$SF" DNC_NOTCH_DB -20`
        DNC_LIM_THR=`read_kv_default "$SF" DNC_LIM_THR 159`
        DNC_VOICE3_ENH=`read_kv_default "$SF" DNC_VOICE3_ENH 1`

        KC="$DATA_DIR/key_combos.conf"
        CODE_VOL_UP=`read_kv_default "$KC" CODE_VOL_UP 115`
        CODE_VOL_DOWN=`read_kv_default "$KC" CODE_VOL_DOWN 114`
        CODE_PLAY=`read_kv_default "$KC" CODE_PLAY 28`
        CODE_NEXT=`read_kv_default "$KC" CODE_NEXT 106`
        CODE_PREV=`read_kv_default "$KC" CODE_PREV 105`
        CODE_HOLD=`read_kv_default "$KC" CODE_HOLD 35`
        DBL_CODE=`read_kv_default "$KC" double_key_code 0`
        C_VB=`read_kv_default "$KC" combo_vol_both cycle_nc`
        C_PVU=`read_kv_default "$KC" combo_play_volup screenshot`
        C_PVD=`read_kv_default "$KC" combo_play_voldown toggle_gain`
        C_NP=`read_kv_default "$KC" combo_next_prev open_menu`
        C_DBL=`read_kv_default "$KC" double_key toggle_lowlat`
        MENU_HOLD_MS=`read_kv_default "$KC" menu_hold_ms 0`
        MENU_REQ_HOLD=`read_kv_default "$KC" menu_require_hold 1`

        printf '{"ok":true,"source":"%s","contents_mounted":%s,"pending_sync":%s,' \
            "$(printf '%s' "$SF" | json_escape)" "$CMNT" "$PEND"
        printf '"settings":{"FM":"%s","NC":"%s","CA":"%s","VPT":"%s","LINEOUT":"%s","NC_UPDATE_UCOM":"%s","NC_IN_DAC":"%s",' \
            "$FM" "$NC" "$CA" "$VPT" "$LINEOUT" "$NC_UPDATE_UCOM" "$NC_IN_DAC"
        printf '"PERF_TUNE":"%s","ZRAM_MB":"%s","IO_SCHED":"%s","SD_READAHEAD":"%s","CPU_SCENE":"%s","CPU_MAX_FREQ":"%s","CPU_SLEEP_MAX":"%s","DAC_LOWLAT":"%s",' \
            "$PERF_TUNE" "$ZRAM_MB" "$IO_SCHED" "$SD_READAHEAD" "$CPU_SCENE" "$CPU_MAX_FREQ" "$CPU_SLEEP_MAX" "$DAC_LOWLAT"
        printf '"CHG_GUARD":"%s","CHG_LIMIT":"%s","CHG_DAC_LIMIT":"%s","CHG_HYST":"%s","CHG_STOP_CMD":"%s",' \
            "$CHG_GUARD" "$CHG_LIMIT" "$CHG_DAC_LIMIT" "$CHG_HYST" "$CHG_STOP_CMD"
        printf '"KEY_COMBO":"%s","KEY_LOG":"%s","WEB_UI":"%s","USB_RNDIS":"%s","STC_EN":"%s","STC_SENS":"%s","STC_THRESH_DB":"%s","STC_TRIG_MS":"%s","STC_HOLD":"%s","STC_DUCK":"%s","STC_AMB_MODE":"%s","STC_VOICE_STRICT":"%s","STC_ALERT":"%s","REC_GAIN_DB":"%s","REC_LOWCUT":"%s","REC_DIR":"%s","USBMIC_GAIN_DB":"%s","USBMIC_LOWCUT":"%s","NC_USER_GAIN":"%s","NC_BASE_L":"%s","NC_BASE_R":"%s","NC_AMB_GAIN":"%s","NC_HP_TYPE":"%s","ASM_MODE":"%s","DNC_PRESET":"%s","DNC_PHV_CUT":"%s","DNC_LPF_HZ":"%s","DNC_BASS_DB":"%s","DNC_BASS_HZ":"%s","DNC_MID_DB":"%s","DNC_MID_HZ":"%s","DNC_NOTCH_HZ":"%s","DNC_NOTCH_DB":"%s","DNC_LIM_THR":"%s","DNC_VOICE3_ENH":"%s"},' \
            "$KEY_COMBO" "$KEY_LOG" "$WEB_UI" "$USB_RNDIS" "$STC_EN" "$STC_SENS" "$STC_THRESH_DB" "$STC_TRIG_MS" "$STC_HOLD" "$STC_DUCK" "$STC_AMB_MODE" "$STC_VOICE_STRICT" "$STC_ALERT" "$REC_GAIN_DB" "$REC_LOWCUT" "$(printf '%s' "$REC_DIR" | json_escape)" "$USBMIC_GAIN_DB" "$USBMIC_LOWCUT" "$NC_USER_GAIN" "$NC_BASE_L" "$NC_BASE_R" "$NC_AMB_GAIN" "$NC_HP_TYPE" "$ASM_MODE" "$DNC_PRESET" "$DNC_PHV_CUT" "$DNC_LPF_HZ" "$DNC_BASS_DB" "$DNC_BASS_HZ" "$DNC_MID_DB" "$DNC_MID_HZ" "$DNC_NOTCH_HZ" "$DNC_NOTCH_DB" "$DNC_LIM_THR" "$DNC_VOICE3_ENH"
        printf '"key_combos":{"CODE_VOL_UP":%s,"CODE_VOL_DOWN":%s,"CODE_PLAY":%s,"CODE_NEXT":%s,"CODE_PREV":%s,"CODE_HOLD":%s,"double_key_code":%s,"menu_hold_ms":%s,"menu_require_hold":%s,"combo_vol_both":"%s","combo_play_volup":"%s","combo_play_voldown":"%s","combo_next_prev":"%s","double_key":"%s"}}\n' \
            "$CODE_VOL_UP" "$CODE_VOL_DOWN" "$CODE_PLAY" "$CODE_NEXT" "$CODE_PREV" "$CODE_HOLD" "$DBL_CODE" "$MENU_HOLD_MS" "$MENU_REQ_HOLD" \
            "$C_VB" "$C_PVU" "$C_PVD" "$C_NP" "$C_DBL"
        ;;

    save_settings)
        json_header
        BODY=`read_post_body`
        CUR_FILE=`active_settings_file`

        # Start from current values
        FM=`read_kv_default "$CUR_FILE" FM 0`
        NC=`read_kv_default "$CUR_FILE" NC 0`
        CA=`read_kv_default "$CUR_FILE" CA 0`
        VPT=`read_kv_default "$CUR_FILE" VPT 0`
        LINEOUT=`read_kv_default "$CUR_FILE" LINEOUT 0`
        NC_UPDATE_UCOM=`read_kv_default "$CUR_FILE" NC_UPDATE_UCOM 0`
        NC_IN_DAC=`read_kv_default "$CUR_FILE" NC_IN_DAC 1`
        PERF_TUNE=`read_kv_default "$CUR_FILE" PERF_TUNE 1`
        ZRAM_MB=0
        IO_SCHED=`read_kv_default "$CUR_FILE" IO_SCHED deadline`
        SD_READAHEAD=`read_kv_default "$CUR_FILE" SD_READAHEAD 1024`
        CPU_SCENE=`read_kv_default "$CUR_FILE" CPU_SCENE 0`
        CPU_MAX_FREQ=`read_kv_default "$CUR_FILE" CPU_MAX_FREQ 1300000`
        CPU_SLEEP_MAX=`read_kv_default "$CUR_FILE" CPU_SLEEP_MAX 1300000`
        DAC_LOWLAT=`read_kv_default "$CUR_FILE" DAC_LOWLAT 0`
        CHG_GUARD=`read_kv_default "$CUR_FILE" CHG_GUARD 1`
        CHG_LIMIT=`read_kv_default "$CUR_FILE" CHG_LIMIT 85`
        CHG_DAC_LIMIT=`read_kv_default "$CUR_FILE" CHG_DAC_LIMIT 75`
        CHG_HYST=`read_kv_default "$CUR_FILE" CHG_HYST 5`
        CHG_STOP_CMD=`read_kv_default "$CUR_FILE" CHG_STOP_CMD WEAKLY_ONLY`
        KEY_COMBO=`read_kv_default "$CUR_FILE" KEY_COMBO 1`
        KEY_LOG=`read_kv_default "$CUR_FILE" KEY_LOG 1`
        WEB_UI=`read_kv_default "$CUR_FILE" WEB_UI 1`
        USB_RNDIS=`read_kv_default "$CUR_FILE" USB_RNDIS 0`
        STC_EN=`read_kv_default "$CUR_FILE" STC_EN 0`
        STC_SENS=`read_kv_default "$CUR_FILE" STC_SENS 2`
        STC_THRESH_DB=`read_kv_default "$CUR_FILE" STC_THRESH_DB 10`
        STC_TRIG_MS=`read_kv_default "$CUR_FILE" STC_TRIG_MS 100`
        STC_HOLD=`read_kv_default "$CUR_FILE" STC_HOLD 8`
        STC_DUCK=`read_kv_default "$CUR_FILE" STC_DUCK 25`
        STC_AMB_MODE=`read_kv_default "$CUR_FILE" STC_AMB_MODE 6`
        STC_VOICE_STRICT=`read_kv_default "$CUR_FILE" STC_VOICE_STRICT 1`
        STC_ALERT=`read_kv_default "$CUR_FILE" STC_ALERT 0`
        REC_GAIN_DB=`read_kv_default "$CUR_FILE" REC_GAIN_DB 18`
        REC_LOWCUT=`read_kv_default "$CUR_FILE" REC_LOWCUT 1`
        REC_DIR=`read_kv_default "$CUR_FILE" REC_DIR /contents/MUSIC/Recordings`
        USBMIC_EN=`read_kv_default "$CUR_FILE" USBMIC_EN 0`
        USBMIC_GAIN_DB=`read_kv_default "$CUR_FILE" USBMIC_GAIN_DB 24`
        USBMIC_LOWCUT=`read_kv_default "$CUR_FILE" USBMIC_LOWCUT 1`
        NC_USER_GAIN=`read_kv_default "$CUR_FILE" NC_USER_GAIN 30`
        NC_BASE_L=`read_kv_default "$CUR_FILE" NC_BASE_L 25`
        NC_BASE_R=`read_kv_default "$CUR_FILE" NC_BASE_R 25`
        NC_AMB_GAIN=`read_kv_default "$CUR_FILE" NC_AMB_GAIN 30`
        NC_HP_TYPE=`read_kv_default "$CUR_FILE" NC_HP_TYPE 2`
        ASM_MODE=`read_kv_default "$CUR_FILE" ASM_MODE 5`
        DAC_DIRECT=`read_kv_default "$CUR_FILE" DAC_DIRECT 0`
        DNC_PRESET=`read_kv_default "$CUR_FILE" DNC_PRESET stock`
        DNC_PHV_CUT=`read_kv_default "$CUR_FILE" DNC_PHV_CUT 0`
        DNC_LPF_HZ=`read_kv_default "$CUR_FILE" DNC_LPF_HZ 9124`
        DNC_BASS_DB=`read_kv_default "$CUR_FILE" DNC_BASS_DB 0`
        DNC_BASS_HZ=`read_kv_default "$CUR_FILE" DNC_BASS_HZ 160`
        DNC_MID_DB=`read_kv_default "$CUR_FILE" DNC_MID_DB 0`
        DNC_MID_HZ=`read_kv_default "$CUR_FILE" DNC_MID_HZ 700`
        DNC_NOTCH_HZ=`read_kv_default "$CUR_FILE" DNC_NOTCH_HZ 8000`
        DNC_NOTCH_DB=`read_kv_default "$CUR_FILE" DNC_NOTCH_DB -20`
        DNC_LIM_THR=`read_kv_default "$CUR_FILE" DNC_LIM_THR 159`
        DNC_VOICE3_ENH=`read_kv_default "$CUR_FILE" DNC_VOICE3_ENH 1`

        # Parse & strictly validate key=value lines
        PARSED=`printf '%s\n' "$BODY" | $BB tr '&' '\n'`
        OLD_IFS="$IFS"
        IFS='
'
        for line in $PARSED; do
            k=`printf '%s' "$line" | $BB awk -F '=' '{print $1}' | url_decode | $BB tr -d ' \t\r'`
            v=`printf '%s' "$line" | $BB awk -F '=' '{print $2}' | url_decode | $BB tr -d ' \t\r'`
            case "$k" in
                FM|NC|CA|VPT|LINEOUT|NC_UPDATE_UCOM|NC_IN_DAC|PERF_TUNE|CPU_SCENE|DAC_LOWLAT|CHG_GUARD|KEY_COMBO|KEY_LOG|WEB_UI|USB_RNDIS|STC_EN|STC_ALERT)
                    [ "$v" = "0" ] || [ "$v" = "1" ] && eval "$k=\"$v\""
                    ;;
                STC_SENS)
                    case "$v" in 1|2|3) STC_SENS="$v" ;; esac
                    ;;
                STC_HOLD)
                    case "$v" in ''|*[!0-9]*) ;; *) [ "$v" -ge 3 ] && [ "$v" -le 30 ] && STC_HOLD="$v" ;; esac
                    ;;
                STC_DUCK)
                    case "$v" in ''|*[!0-9]*) ;; *) [ "$v" -ge 0 ] && [ "$v" -le 100 ] && STC_DUCK="$v" ;; esac
                    ;;
                ASM_MODE)
                    case "$v" in 5|6|7) ASM_MODE="$v" ;; esac
                    ;;
                ZRAM_MB)
                    ZRAM_MB="0"
                    ;;
                SD_READAHEAD)
                    case "$v" in ''|*[!0-9]*) ;; *) [ "$v" -ge 128 ] && [ "$v" -le 4096 ] && SD_READAHEAD="$v" ;; esac
                    ;;
                CHG_LIMIT|CHG_DAC_LIMIT)
                    case "$v" in ''|*[!0-9]*) ;; *) [ "$v" -ge 50 ] && [ "$v" -le 100 ] && eval "$k=\"$v\"" ;; esac
                    ;;
                CHG_HYST)
                    case "$v" in ''|*[!0-9]*) ;; *) [ "$v" -ge 1 ] && [ "$v" -le 20 ] && CHG_HYST="$v" ;; esac
                    ;;
                IO_SCHED)
                    case "$v" in noop|deadline|cfq) IO_SCHED="$v" ;; esac
                    ;;
                CPU_MAX_FREQ)
                    case "$v" in 598000|747500|1040000|1196000|1300000) CPU_MAX_FREQ="$v" ;; esac
                    ;;
                CPU_SLEEP_MAX)
                    case "$v" in 598000|747500|1040000|1196000|1300000) CPU_SLEEP_MAX="$v" ;; esac
                    ;;
                CHG_STOP_CMD)
                    case "$v" in WEAKLY_ONLY|CO.F|5.F|9.F|H.F) CHG_STOP_CMD="$v" ;; esac
                    ;;
            esac
        done
        IFS="$OLD_IFS"

        acquire_settings_lock
        TMP_OUT="$TMP_DIR/.feat_settings.$$.tmp"
        cat << EOF > "$TMP_OUT"
# Walkman One (A40) Feature Switcher Settings
# Set 0 = Off, 1 = On. Reboot after editing. Create DISABLE_FEAT.txt in /contents/CFW to force all 0.

FM=$FM
NC=$NC
CA=$CA
VPT=$VPT
LINEOUT=$LINEOUT
NC_UPDATE_UCOM=$NC_UPDATE_UCOM
NC_IN_DAC=$NC_IN_DAC

# --- Performance, Power, Key Combos & Web Console ---
PERF_TUNE=$PERF_TUNE
ZRAM_MB=$ZRAM_MB
IO_SCHED=$IO_SCHED
SD_READAHEAD=$SD_READAHEAD
CPU_SCENE=$CPU_SCENE
CPU_MAX_FREQ=$CPU_MAX_FREQ
CPU_SLEEP_MAX=$CPU_SLEEP_MAX
DAC_LOWLAT=$DAC_LOWLAT

CHG_GUARD=$CHG_GUARD
CHG_LIMIT=$CHG_LIMIT
CHG_DAC_LIMIT=$CHG_DAC_LIMIT
CHG_HYST=$CHG_HYST
CHG_STOP_CMD=$CHG_STOP_CMD

KEY_COMBO=$KEY_COMBO
KEY_LOG=$KEY_LOG
WEB_UI=$WEB_UI
USB_RNDIS=$USB_RNDIS

STC_EN=$STC_EN
STC_SENS=$STC_SENS
STC_THRESH_DB=$STC_THRESH_DB
STC_TRIG_MS=$STC_TRIG_MS
STC_HOLD=$STC_HOLD
STC_DUCK=$STC_DUCK
STC_AMB_MODE=$STC_AMB_MODE
STC_VOICE_STRICT=$STC_VOICE_STRICT
STC_ALERT=$STC_ALERT
REC_GAIN_DB=$REC_GAIN_DB
REC_LOWCUT=$REC_LOWCUT
REC_DIR=$REC_DIR
USBMIC_EN=$USBMIC_EN
USBMIC_GAIN_DB=$USBMIC_GAIN_DB
USBMIC_LOWCUT=$USBMIC_LOWCUT
NC_USER_GAIN=$NC_USER_GAIN
NC_BASE_L=$NC_BASE_L
NC_BASE_R=$NC_BASE_R
NC_AMB_GAIN=$NC_AMB_GAIN
NC_HP_TYPE=$NC_HP_TYPE
ASM_MODE=$ASM_MODE
DAC_DIRECT=$DAC_DIRECT
DNC_PRESET=$DNC_PRESET
DNC_PHV_CUT=$DNC_PHV_CUT
DNC_LPF_HZ=$DNC_LPF_HZ
DNC_BASS_DB=$DNC_BASS_DB
DNC_BASS_HZ=$DNC_BASS_HZ
DNC_MID_DB=$DNC_MID_DB
DNC_MID_HZ=$DNC_MID_HZ
DNC_NOTCH_HZ=$DNC_NOTCH_HZ
DNC_NOTCH_DB=$DNC_NOTCH_DB
DNC_LIM_THR=$DNC_LIM_THR
DNC_VOICE3_ENH=$DNC_VOICE3_ENH
EOF
        $BB cp -f "$TMP_OUT" "$DATA_DIR/feat_settings.txt.tmp.$$"
        $BB mv -f "$DATA_DIR/feat_settings.txt.tmp.$$" "$DATA_DIR/feat_settings.txt"
        $BB cp -f "$TMP_OUT" "$DATA_DIR/feat_settings.bak"
        PEND=false
        if is_contents_mounted; then
            $BB mkdir -p "$CFW_DIR" 2>/dev/null
            $BB cp -f "$TMP_OUT" "$CFW_DIR/feat_settings.txt.tmp.$$"
            $BB mv -f "$CFW_DIR/feat_settings.txt.tmp.$$" "$CFW_DIR/feat_settings.txt"
            $BB rm -f "$DATA_DIR/pending_settings.txt"
        else
            $BB cp -f "$TMP_OUT" "$DATA_DIR/pending_settings.txt.tmp.$$"
            $BB mv -f "$DATA_DIR/pending_settings.txt.tmp.$$" "$DATA_DIR/pending_settings.txt"
            PEND=true
        fi
        $BB rm -f "$TMP_OUT"
        $BB sync 2>/dev/null
        release_settings_lock
        printf '{"ok":true,"pending_sync":%s}\n' "$PEND"
        ;;

    live_control)
        json_header
        BODY=`read_post_body`
        ACT=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="act"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
        [ -n "$ACT" ] || ACT=`get_qs_param act`
        VAL=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="val"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
        [ -n "$VAL" ] || VAL=`get_qs_param val`

        case "$ACT" in
            nc_mode)
                set_nc_mode "$VAL"
                case "$VAL" in 5|6|7) persist_setting_kv ASM_MODE "$VAL" ;; esac
                printf '{"ok":true,"act":"nc_mode","val":"%s"}\n' "$VAL"
                ;;
            asm_mode)
                APPLY=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="apply"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                [ -n "$APPLY" ] || APPLY=`get_qs_param apply`
                case "$VAL" in
                    5|6|7)
                        persist_setting_kv ASM_MODE "$VAL"
                        CUR_ST=`get_amixer_val 2`
                        if [ "$APPLY" = "1" ] || [ "$CUR_ST" = "2" ]; then
                            set_nc_mode "$VAL"
                        fi
                        printf '{"ok":true,"act":"asm_mode","val":"%s"}\n' "$VAL"
                        ;;
                    *)
                        printf '{"ok":false,"error":"invalid asm_mode"}\n'
                        ;;
                esac
                ;;
            gain)
                if [ "$VAL" = "0" ] || [ "$VAL" = "1" ]; then
                    "$AMIXER" cset numid=28 "$VAL" >/dev/null 2>&1
                    "$AMIXER" cset numid=29 "$VAL" >/dev/null 2>&1
                    printf '{"ok":true,"act":"gain","val":"%s"}\n' "$VAL"
                else
                    printf '{"ok":false,"error":"invalid gain"}\n'
                fi
                ;;
            dac_direct)
                if [ "$VAL" = "0" ] || [ "$VAL" = "1" ] || [ "$VAL" = "2" ] || [ "$VAL" = "3" ]; then
                    DAC_DP="${SYS_BASE}/sys/module/a40_uac_mic/parameters/dac_direct"
                    [ -w "$DAC_DP" ] && echo "$VAL" > "$DAC_DP" 2>/dev/null
                    persist_setting_kv DAC_DIRECT "$VAL"
                    printf '{"ok":true,"act":"dac_direct","val":"%s"}\n' "$VAL"
                else
                    printf '{"ok":false,"error":"invalid dac_direct"}\n'
                fi
                ;;
            lowlat)
                if [ "$VAL" = "0" ] || [ "$VAL" = "1" ]; then
                    "$AMIXER" cset numid=40 "$VAL" >/dev/null 2>&1
                    DAC_CLAMP="${SYS_BASE}/sys/module/a40_uac_mic/parameters/dac_lowlat_ms"
                    if [ "$VAL" = "1" ]; then
                        [ -w "$DAC_CLAMP" ] && echo 24 > "$DAC_CLAMP" 2>/dev/null
                    else
                        [ -w "$DAC_CLAMP" ] && echo 0 > "$DAC_CLAMP" 2>/dev/null
                    fi
                    persist_setting_kv DAC_LOWLAT "$VAL"
                    printf '{"ok":true,"act":"lowlat","val":"%s"}\n' "$VAL"
                else
                    printf '{"ok":false,"error":"invalid lowlat"}\n'
                fi
                ;;
            uac_buf)
                FS=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="f_start"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                FT=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="f_thresh"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                FAUDIO="${SYS_BASE}/sys/class/android_usb/android0/f_audio_func"
                case "$FS" in ''|*[!0-9]*) ;; *) [ "$FS" -ge 30 ] && [ "$FS" -le 500 ] && [ -w "$FAUDIO/f_start" ] && echo "$FS" > "$FAUDIO/f_start" ;; esac
                case "$FT" in ''|*[!0-9]*) ;; *) [ "$FT" -ge 10 ] && [ "$FT" -le 200 ] && [ -w "$FAUDIO/f_thresh" ] && echo "$FT" > "$FAUDIO/f_thresh" ;; esac
                printf '{"ok":true,"act":"uac_buf"}\n'
                ;;
            cpu_policy)
                MF=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="max_freq"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                [ -n "$MF" ] || MF=`get_qs_param max_freq`
                SC=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="scene"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                [ -n "$SC" ] || SC=`get_qs_param scene`
                SM=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="sleep_max"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                [ -n "$SM" ] || SM=`get_qs_param sleep_max`
                case "$MF" in
                    598000|747500|1040000|1196000|1300000) ;;
                    *) MF=`read_kv_default "$(active_settings_file)" CPU_MAX_FREQ 1300000` ;;
                esac
                [ "$SC" = "1" ] || SC="0"
                case "$SM" in
                    598000|747500|1040000|1196000|1300000) ;;
                    *) SM="1300000" ;;
                esac
                if [ -x "$SCRIPT_DIR/a40_perf_tune.sh" ]; then
                    PERF_TUNE=0 DAC_LOWLAT=0 CPU_MAX_FREQ="$MF" CPU_SCENE="$SC" CPU_SLEEP_MAX="$SM" \
                    sh "$SCRIPT_DIR/a40_perf_tune.sh" </dev/null >/dev/null 2>&1
                fi
                persist_settings_batch "CPU_MAX_FREQ=$MF" "CPU_SCENE=$SC" "CPU_SLEEP_MAX=$SM"
                printf '{"ok":true,"act":"cpu_policy","max_freq":"%s","scene":"%s","sleep_max":"%s"}\n' "$MF" "$SC" "$SM"
                ;;
            chg_pause)
                DIAG="${SYS_BASE}/sys/bus/i2c/devices/2-006b/diag_draw"
                FWN="${SYS_BASE}/sys/bus/i2c/devices/2-006b/fully_weakly"
                if [ "$VAL" = "1" ]; then
                    $BB touch "$TMP_DIR/a40_chg_force_pause"
                    [ -w "$FWN" ] && echo weakly > "$FWN" 2>/dev/null
                    SC=`read_kv_default "$(active_settings_file)" CHG_STOP_CMD WEAKLY_ONLY`
                    [ "$SC" != "WEAKLY_ONLY" ] && [ -w "$DIAG" ] && echo "$SC" > "$DIAG" 2>/dev/null
                else
                    $BB rm -f "$TMP_DIR/a40_chg_force_pause"
                    [ -w "$DIAG" ] && echo Q > "$DIAG" 2>/dev/null
                    CG=`read_kv_default "$(active_settings_file)" CHG_GUARD 1`
                    if [ "$CG" = "1" ] && [ -x "$SCRIPT_DIR/a40_chg_guard.sh" ]; then
                        $BB setsid $BB sh "$SCRIPT_DIR/a40_chg_guard.sh" </dev/null >/dev/null 2>&1 &
                    fi
                fi
                printf '{"ok":true,"act":"chg_pause","val":"%s"}\n' "$VAL"
                ;;
            chg_probe_step)
                DIAG="${SYS_BASE}/sys/bus/i2c/devices/2-006b/diag_draw"
                case "$VAL" in
                    CO.F|5.F|9.F|H.F|CO.U|Q)
                        [ -w "$DIAG" ] && echo "$VAL" > "$DIAG" 2>/dev/null
                        $BB sleep 1
                        ST=`read_line_raw "${SYS_BASE}/sys/class/power_supply/battery/status"`
                        DR=`read_line_raw "$DIAG"`
                        UON=`read_num_or_zero "${SYS_BASE}/sys/class/power_supply/usb/online"`
                        printf '{"ok":true,"cmd":"%s","status":"%s","diag_draw":"%s","usb_online":%s}\n' \
                            "$VAL" "$(printf '%s' "$ST" | json_escape)" "$(printf '%s' "$DR" | json_escape)" "$UON"
                        ;;
                    *)
                        printf '{"ok":false,"error":"disallowed diag_draw cmd"}\n'
                        ;;
                esac
                ;;
            service)
                NAME=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="name"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                OP=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="op"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                case "$NAME:$OP" in
                    perf:start|perf:restart)
                        $BB setsid "$SCRIPT_DIR/a40_perf_tune.sh" </dev/null >/dev/null 2>&1 &
                        printf '{"ok":true,"service":"perf","op":"%s"}\n' "$OP"
                        ;;
                    chg_guard:start|chg_guard:restart)
                        $BB setsid "$SCRIPT_DIR/a40_chg_guard.sh" </dev/null >/dev/null 2>&1 &
                        printf '{"ok":true,"service":"chg_guard","op":"%s"}\n' "$OP"
                        ;;
                    chg_guard:stop)
                        [ -f "$TMP_DIR/a40_chg_guard.pid" ] && kill `$BB cat "$TMP_DIR/a40_chg_guard.pid"` 2>/dev/null
                        printf '{"ok":true,"service":"chg_guard","op":"stop"}\n'
                        ;;
                    keyd:start|keyd:restart)
                        [ -f "$TMP_DIR/a40_keyd.pid" ] && kill `$BB cat "$TMP_DIR/a40_keyd.pid"` 2>/dev/null
                        $BB setsid "$BIN_KEYD" --daemon </dev/null >/dev/null 2>&1 &
                        printf '{"ok":true,"service":"keyd","op":"%s"}\n' "$OP"
                        ;;
                    keyd:stop)
                        [ -f "$TMP_DIR/a40_keyd.pid" ] && kill `$BB cat "$TMP_DIR/a40_keyd.pid"` 2>/dev/null
                        printf '{"ok":true,"service":"keyd","op":"stop"}\n'
                        ;;
                    rndis:start)
                        $BB setsid "$SCRIPT_DIR/a40_rndis.sh" start </dev/null >/dev/null 2>&1 &
                        printf '{"ok":true,"service":"rndis","op":"start"}\n'
                        ;;
                    rndis:stop)
                        $BB setsid "$SCRIPT_DIR/a40_rndis.sh" stop </dev/null >/dev/null 2>&1 &
                        printf '{"ok":true,"service":"rndis","op":"stop"}\n'
                        ;;
                    *)
                        printf '{"ok":false,"error":"invalid service op"}\n'
                        ;;
                esac
                ;;
            open_menu)
                if pid_alive "$TMP_DIR/a40_menu.pid"; then
                    kill `$BB cat "$TMP_DIR/a40_menu.pid"` 2>/dev/null
                    printf '{"ok":true,"act":"open_menu","state":"closed"}\n'
                elif [ -x "$BIN_MENU" ]; then
                    $BB setsid "$BIN_MENU" </dev/null >/dev/null 2>&1 &
                    printf '{"ok":true,"act":"open_menu","state":"opened"}\n'
                else
                    printf '{"ok":false,"error":"a40_menu binary not executable"}\n'
                fi
                ;;
            open_bthid)
                if pid_alive "$TMP_DIR/a40_bthid.pid"; then
                    kill `$BB cat "$TMP_DIR/a40_bthid.pid"` 2>/dev/null
                    printf '{"ok":true,"act":"open_bthid","state":"closed"}\n'
                elif [ -x "$BIN_BTHID" ]; then
                    if pid_alive "$TMP_DIR/a40_menu.pid"; then
                        kill `$BB cat "$TMP_DIR/a40_menu.pid"` 2>/dev/null
                        $BB sleep 1
                    fi
                    $BB setsid "$BIN_BTHID" </dev/null >/dev/null 2>&1 &
                    printf '{"ok":true,"act":"open_bthid","state":"opened"}\n'
                else
                    printf '{"ok":false,"error":"a40_bthid binary not executable"}\n'
                fi
                ;;
            stc_toggle)
                if [ "$VAL" = "1" ]; then
                    persist_setting_kv STC_EN 1
                    if ! pid_alive "$TMP_DIR/a40_stc.pid" && [ -x "$BIN_STC" ]; then
                        $BB setsid "$BIN_STC" --daemon </dev/null >/dev/null 2>&1 &
                    fi
                    printf '{"ok":true,"act":"stc_toggle","val":"1"}\n'
                else
                    persist_setting_kv STC_EN 0
                    [ -f "$TMP_DIR/a40_stc.pid" ] && kill `$BB cat "$TMP_DIR/a40_stc.pid"` 2>/dev/null
                    printf '{"ok":true,"act":"stc_toggle","val":"0"}\n'
                fi
                ;;
            stc_toggle_flip)
                if pid_alive "$TMP_DIR/a40_stc.pid"; then
                    persist_setting_kv STC_EN 0
                    kill `$BB cat "$TMP_DIR/a40_stc.pid"` 2>/dev/null
                    printf '{"ok":true,"act":"stc_toggle_flip","val":"0"}\n'
                else
                    persist_setting_kv STC_EN 1
                    [ -x "$BIN_STC" ] && $BB setsid "$BIN_STC" --daemon </dev/null >/dev/null 2>&1 &
                    printf '{"ok":true,"act":"stc_toggle_flip","val":"1"}\n'
                fi
                ;;
            stc_calibrate)
                if [ -x "$BIN_STC" ]; then
                    $BB setsid "$BIN_STC" --calibrate </dev/null >/dev/null 2>&1 &
                    printf '{"ok":true,"act":"stc_calibrate","started":true}\n'
                else
                    printf '{"ok":false,"error":"a40_stc missing"}\n'
                fi
                ;;
            gain_flip)
                CURG=`get_amixer_val 29`
                if [ "$CURG" = "1" ]; then NG=0; else NG=1; fi
                "$AMIXER" cset numid=28 "$NG" >/dev/null 2>&1
                "$AMIXER" cset numid=29 "$NG" >/dev/null 2>&1
                printf '{"ok":true,"act":"gain_flip","val":"%s"}\n' "$NG"
                ;;
            cycle_nc)
                CURM=`get_amixer_val 1`
                case "$CURM" in
                    0) NM=4 ;;
                    1|2|3|4) NM=6 ;;
                    *) NM=0 ;;
                esac
                set_nc_mode "$NM"
                printf '{"ok":true,"act":"cycle_nc","val":"%s"}\n' "$NM"
                ;;
            arm_rebuild_db)
                $BB date +%s > "$TMP_DIR/a40_arm_rebuild_db" 2>/dev/null
                printf '{"ok":true,"act":"arm_rebuild_db"}\n'
                ;;
            rebuild_db)
                $BB rm -f /db/MTPDB.dat 2>/dev/null
                $BB sync 2>/dev/null
                (
                    $BB sleep 1
                    $BB sync
                    /system/bin/reboot 2>/dev/null || /bin/reboot 2>/dev/null || $BB reboot -f
                ) </dev/null >/dev/null 2>&1 &
                printf '{"ok":true,"act":"rebuild_db","rebooting":true}\n'
                ;;
            set_kv)
                SK=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="key"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                [ -n "$SK" ] || SK=`get_qs_param key`
                SV="$VAL"
                case "$SK" in
                    FM|NC|CA|VPT|LINEOUT|NC_IN_DAC|PERF_TUNE|CHG_GUARD|KEY_COMBO|WEB_UI|USB_RNDIS|DAC_LOWLAT)
                        if [ "$SV" = "0" ] || [ "$SV" = "1" ]; then
                            persist_setting_kv "$SK" "$SV"
                            printf '{"ok":true,"act":"set_kv","key":"%s","val":"%s"}\n' "$SK" "$SV"
                        else
                            printf '{"ok":false,"error":"invalid bool"}\n'
                        fi
                        ;;
                    DAC_DIRECT)
                        case "$SV" in 0|1|2|3)
                            DAC_DP="${SYS_BASE}/sys/module/a40_uac_mic/parameters/dac_direct"
                            [ -w "$DAC_DP" ] && echo "$SV" > "$DAC_DP" 2>/dev/null
                            persist_setting_kv "$SK" "$SV"
                            printf '{"ok":true,"act":"set_kv","key":"%s","val":"%s"}\n' "$SK" "$SV" ;;
                        *) printf '{"ok":false,"error":"invalid dac_direct"}\n' ;; esac
                        ;;
                    CHG_LIMIT|CHG_DAC_LIMIT)
                        case "$SV" in ''|*[!0-9]*) printf '{"ok":false,"error":"invalid int"}\n' ;; *)
                            if [ "$SV" -ge 50 ] && [ "$SV" -le 100 ]; then
                                persist_setting_kv "$SK" "$SV"
                                if pid_alive "$TMP_DIR/a40_chg_guard.pid" || [ "`read_kv_default "$(active_settings_file)" CHG_GUARD 1`" = "1" ]; then
                                    [ -x "$SCRIPT_DIR/a40_chg_guard.sh" ] && $BB setsid "$SCRIPT_DIR/a40_chg_guard.sh" </dev/null >/dev/null 2>&1 &
                                fi
                                printf '{"ok":true,"act":"set_kv","key":"%s","val":"%s"}\n' "$SK" "$SV"
                            else printf '{"ok":false,"error":"out of range"}\n'; fi ;;
                        esac
                        ;;
                    CHG_STOP_CMD)
                        case "$SV" in WEAKLY_ONLY|CO.F|5.F|9.F|H.F) persist_setting_kv "$SK" "$SV"; printf '{"ok":true,"act":"set_kv","key":"%s","val":"%s"}\n' "$SK" "$SV" ;; *) printf '{"ok":false,"error":"invalid cmd"}\n' ;; esac
                        ;;
                    IO_SCHED)
                        case "$SV" in noop|deadline|cfq) persist_setting_kv "$SK" "$SV"; printf '{"ok":true,"act":"set_kv","key":"%s","val":"%s"}\n' "$SK" "$SV" ;; *) printf '{"ok":false,"error":"invalid sched"}\n' ;; esac
                        ;;
                    SD_READAHEAD)
                        case "$SV" in ''|*[!0-9]*) printf '{"ok":false,"error":"invalid int"}\n' ;; *)
                            if [ "$SV" -ge 128 ] && [ "$SV" -le 4096 ]; then
                                persist_setting_kv "$SK" "$SV"
                                printf '{"ok":true,"act":"set_kv","key":"%s","val":"%s"}\n' "$SK" "$SV"
                            else printf '{"ok":false,"error":"out of range"}\n'; fi ;;
                        esac
                        ;;
                    *)
                        printf '{"ok":false,"error":"disallowed key"}\n'
                        ;;
                esac
                ;;
            stc_config)
                STH=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="thresh_db"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                STM=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="trig_ms"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                SH=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="hold"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                SD=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="duck"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                SAM=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="amb_mode"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                SSR=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="strict"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                SA=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="alert"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                set --
                case "$STH" in ''|*[!0-9]*) ;; *) [ "$STH" -ge 3 ] && [ "$STH" -le 24 ] && set -- "$@" "STC_THRESH_DB=$STH" ;; esac
                case "$STM" in ''|*[!0-9]*) ;; *) [ "$STM" -ge 60 ] && [ "$STM" -le 400 ] && set -- "$@" "STC_TRIG_MS=$STM" ;; esac
                case "$SH" in ''|*[!0-9]*) ;; *) [ "$SH" -ge 2 ] && [ "$SH" -le 30 ] && set -- "$@" "STC_HOLD=$SH" ;; esac
                case "$SD" in ''|*[!0-9]*) ;; *) [ "$SD" -ge 0 ] && [ "$SD" -le 100 ] && set -- "$@" "STC_DUCK=$SD" ;; esac
                case "$SAM" in 5|6|7) set -- "$@" "STC_AMB_MODE=$SAM" ;; esac
                case "$SSR" in 0|1|2) set -- "$@" "STC_VOICE_STRICT=$SSR" ;; esac
                case "$SA" in 0|1) set -- "$@" "STC_ALERT=$SA" ;; esac
                [ "$#" -gt 0 ] && persist_settings_batch "$@"
                if pid_alive "$TMP_DIR/a40_stc.pid"; then
                    kill -HUP `$BB cat "$TMP_DIR/a40_stc.pid"` 2>/dev/null
                fi
                printf '{"ok":true,"act":"stc_config"}\n'
                ;;
            nc_expert)
                NM=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="mode"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                UG=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="user_gain"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                BL=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="base_l"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                BR=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="base_r"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                AG=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="amb_gain"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                HP=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="hp_type"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                SAVE=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="save"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                [ -n "$NM" ] || NM=`get_qs_param mode`
                [ -n "$UG" ] || UG=`get_qs_param user_gain`
                [ -n "$BL" ] || BL=`get_qs_param base_l`
                [ -n "$BR" ] || BR=`get_qs_param base_r`
                [ -n "$AG" ] || AG=`get_qs_param amb_gain`
                [ -n "$HP" ] || HP=`get_qs_param hp_type`
                [ -n "$SAVE" ] || SAVE=`get_qs_param save`
                case "$NM" in 0|1|2|3|4|5|6|7) set_nc_mode "$NM" ;; esac
                set --
                case "$UG" in ''|*[!0-9]*) ;; *) [ "$UG" -ge 0 ] && [ "$UG" -le 30 ] && { "$AMIXER" cset numid=3 "$UG" >/dev/null 2>&1; [ "$SAVE" = "1" ] && set -- "$@" "NC_USER_GAIN=$UG"; } ;; esac
                case "$BL" in ''|*[!0-9]*) ;; *) [ "$BL" -ge 0 ] && [ "$BL" -le 50 ] && { "$AMIXER" cset numid=4 "$BL" >/dev/null 2>&1; [ "$SAVE" = "1" ] && set -- "$@" "NC_BASE_L=$BL"; } ;; esac
                case "$BR" in ''|*[!0-9]*) ;; *) [ "$BR" -ge 0 ] && [ "$BR" -le 50 ] && { "$AMIXER" cset numid=5 "$BR" >/dev/null 2>&1; [ "$SAVE" = "1" ] && set -- "$@" "NC_BASE_R=$BR"; } ;; esac
                case "$AG" in ''|*[!0-9]*) ;; *) [ "$AG" -ge 0 ] && [ "$AG" -le 30 ] && { "$AMIXER" cset numid=7 "$AG" >/dev/null 2>&1; [ "$SAVE" = "1" ] && set -- "$@" "NC_AMB_GAIN=$AG"; } ;; esac
                case "$HP" in 0|1|2) "$AMIXER" cset numid=31 "$HP" >/dev/null 2>&1; [ "$SAVE" = "1" ] && set -- "$@" "NC_HP_TYPE=$HP" ;; esac
                [ "$#" -gt 0 ] && persist_settings_batch "$@"
                printf '{"ok":true,"act":"nc_expert"}\n'
                ;;
            dnc_phv_cut|dnc_preset|dnc_lab)
                SF=`active_settings_file`
                DP=`read_kv_default "$SF" DNC_PRESET stock`
                DPC=`read_kv_default "$SF" DNC_PHV_CUT 0`
                DLF=`read_kv_default "$SF" DNC_LPF_HZ 9124`
                DBD=`read_kv_default "$SF" DNC_BASS_DB 0`
                DBH=`read_kv_default "$SF" DNC_BASS_HZ 160`
                DMD=`read_kv_default "$SF" DNC_MID_DB 0`
                DMH=`read_kv_default "$SF" DNC_MID_HZ 700`
                DNH=`read_kv_default "$SF" DNC_NOTCH_HZ 8000`
                DND=`read_kv_default "$SF" DNC_NOTCH_DB -20`
                DLT=`read_kv_default "$SF" DNC_LIM_THR 159`
                DV3=`read_kv_default "$SF" DNC_VOICE3_ENH 1`
                DSAVE="1"
                DFORCE=""
                E_UG=""; E_BL=""; E_BR=""; E_AG=""; E_HP=""
                KEEP_PHV=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="keep_phv"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`

                if [ "$ACT" = "dnc_phv_cut" ]; then
                    case "$VAL" in 0|6|12|16) DPC="$VAL" ;; esac
                elif [ "$ACT" = "dnc_preset" ]; then
                    case "$VAL" in
                        stock)
                            DP="stock"; [ "$KEEP_PHV" = "1" ] || DPC="0"; DLF="9124"; DBD="0"; DBH="160"; DMD="0"; DMH="700"; DNH="8000"; DND="-20"; DLT="159"; [ "$KEEP_PHV" = "1" ] || DV3="0" ;;
                        quiet)
                            DP="quiet"; [ "$KEEP_PHV" = "1" ] || DPC="12"; DLF="4200"; DBD="0"; DBH="160"; DMD="0"; DMH="700"; DNH="8000"; DND="-20"; DLT="159"; DV3="1" ;;
                        deep)
                            DP="deep"; [ "$KEEP_PHV" = "1" ] || DPC="12"; DLF="4500"; DBD="4.5"; DBH="180"; DMD="1"; DMH="550"; DNH="8000"; DND="-22"; DLT="152"; DV3="1" ;;
                        office)
                            DP="office"; [ "$KEEP_PHV" = "1" ] || DPC="12"; DLF="4800"; DBD="1.5"; DBH="140"; DMD="2.5"; DMH="900"; DNH="8000"; DND="-20"; DLT="159"; DV3="1" ;;
                        ultra_quiet)
                            DP="ultra_quiet"; [ "$KEEP_PHV" = "1" ] || DPC="16"; DLF="3200"; DBD="2"; DBH="160"; DMD="0"; DMH="700"; DNH="8000"; DND="-22"; DLT="159"; DV3="1" ;;
                    esac
                else
                    _v=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="preset"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    [ -n "$_v" ] && DP="$_v" || DP="custom"
                    _v=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="phv_cut"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    case "$_v" in ''|*[!0-9]*) ;; *) [ "$_v" -ge 0 ] && [ "$_v" -le 16 ] && DPC="$_v" ;; esac
                    _v=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="lpf_hz"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    case "$_v" in ''|*[!0-9]*) ;; *) [ "$_v" -ge 2500 ] && [ "$_v" -le 9124 ] && DLF="$_v" ;; esac
                    _v=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="bass_db"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    case "$_v" in ''|*[!0-9.-]*) ;; *) DBD="$_v" ;; esac
                    _v=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="bass_hz"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    case "$_v" in ''|*[!0-9]*) ;; *) [ "$_v" -ge 80 ] && [ "$_v" -le 300 ] && DBH="$_v" ;; esac
                    _v=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="mid_db"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    case "$_v" in ''|*[!0-9.-]*) ;; *) DMD="$_v" ;; esac
                    _v=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="mid_hz"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    case "$_v" in ''|*[!0-9]*) ;; *) [ "$_v" -ge 300 ] && [ "$_v" -le 1800 ] && DMH="$_v" ;; esac
                    _v=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="notch_hz"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    case "$_v" in ''|*[!0-9]*) ;; *) [ "$_v" -ge 6500 ] && [ "$_v" -le 9500 ] && DNH="$_v" ;; esac
                    _v=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="notch_db"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    case "$_v" in ''|*[!0-9.-]*) ;; *) DND="$_v" ;; esac
                    _v=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="lim_thr"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    case "$_v" in ''|*[!0-9]*) ;; *) [ "$_v" -ge 96 ] && [ "$_v" -le 207 ] && DLT="$_v" ;; esac
                    _v=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="voice3_enh"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    case "$_v" in 0|1) DV3="$_v" ;; esac
                    _v=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="save"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    [ "$_v" = "0" ] && DSAVE="0"
                    _v=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="force"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    [ "$_v" = "1" ] && DFORCE="--force"

                    # Optional bundled ALSA NC calibration parameters (single-request atomic apply from native DncSettingPage)
                    E_UG=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="user_gain"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    E_BL=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="base_l"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    E_BR=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="base_r"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    E_AG=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="amb_gain"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    E_HP=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="hp_type"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    case "$E_UG" in ''|*[!0-9]*) E_UG="" ;; *) [ "$E_UG" -ge 0 ] && [ "$E_UG" -le 30 ] && "$AMIXER" cset numid=3 "$E_UG" >/dev/null 2>&1 || E_UG="" ;; esac
                    case "$E_BL" in ''|*[!0-9]*) E_BL="" ;; *) [ "$E_BL" -ge 0 ] && [ "$E_BL" -le 50 ] && "$AMIXER" cset numid=4 "$E_BL" >/dev/null 2>&1 || E_BL="" ;; esac
                    case "$E_BR" in ''|*[!0-9]*) E_BR="" ;; *) [ "$E_BR" -ge 0 ] && [ "$E_BR" -le 50 ] && "$AMIXER" cset numid=5 "$E_BR" >/dev/null 2>&1 || E_BR="" ;; esac
                    case "$E_AG" in ''|*[!0-9]*) E_AG="" ;; *) [ "$E_AG" -ge 0 ] && [ "$E_AG" -le 30 ] && "$AMIXER" cset numid=7 "$E_AG" >/dev/null 2>&1 || E_AG="" ;; esac
                    case "$E_HP" in 0|1|2) "$AMIXER" cset numid=31 "$E_HP" >/dev/null 2>&1 ;; *) E_HP="" ;; esac
                fi

                if [ "$DSAVE" = "1" ]; then
                    set -- \
                        "DNC_PRESET=$DP" "DNC_PHV_CUT=$DPC" "DNC_LPF_HZ=$DLF" \
                        "DNC_BASS_DB=$DBD" "DNC_BASS_HZ=$DBH" \
                        "DNC_MID_DB=$DMD" "DNC_MID_HZ=$DMH" \
                        "DNC_NOTCH_HZ=$DNH" "DNC_NOTCH_DB=$DND" \
                        "DNC_LIM_THR=$DLT" "DNC_VOICE3_ENH=$DV3"
                    [ -n "$E_UG" ] && set -- "$@" "NC_USER_GAIN=$E_UG"
                    [ -n "$E_BL" ] && set -- "$@" "NC_BASE_L=$E_BL"
                    [ -n "$E_BR" ] && set -- "$@" "NC_BASE_R=$E_BR"
                    [ -n "$E_AG" ] && set -- "$@" "NC_AMB_GAIN=$E_AG"
                    [ -n "$E_HP" ] && set -- "$@" "NC_HP_TYPE=$E_HP"
                    persist_settings_batch "$@"
                fi

                if [ -x "$BIN_DNC_TUNE" ]; then
                    [ "$ACT" = "dnc_preset" ] && [ "$DP" = "stock" ] && [ "$KEEP_PHV" != "1" ] && DFORCE="--force"
                    TOUT=`"$BIN_DNC_TUNE" $DFORCE \
                        --phv-cut "$DPC" --lpf-hz "$DLF" \
                        --bass-db "$DBD" --bass-hz "$DBH" \
                        --mid-db "$DMD" --mid-hz "$DMH" \
                        --notch-hz "$DNH" --notch-db "$DND" \
                        --lim-thr "$DLT" --voice3-enh "$DV3" 2>&1`
                    TRC=$?
                    R_PHV=`printf '%s\n' "$TOUT" | $BB awk -F '=' '$1=="PHV_L"{print $2; exit}'`
                    R_PHV_DB=`printf '%s\n' "$TOUT" | $BB awk -F '=' '$1=="PHV_DB"{print $2; exit}'`
                    R_PLAY=`printf '%s\n' "$TOUT" | $BB awk -F '=' '$1=="PLAYVOL"{print $2; exit}'`
                    R_PLAY_DB=`printf '%s\n' "$TOUT" | $BB awk -F '=' '$1=="PLAYVOL_DB"{print $2; exit}'`
                    R_CAN=`printf '%s\n' "$TOUT" | $BB awk -F '=' '$1=="CANVOL0"{print $2; exit}'`
                    R_ACAN=`printf '%s\n' "$TOUT" | $BB awk -F '=' '$1=="AMBCANVOL0"{print $2; exit}'`
                    R_LIM=`printf '%s\n' "$TOUT" | $BB awk -F '=' '$1=="LIMITY"{print $2; exit}'`
                    if [ "$TRC" = "0" ]; then
                        printf '{"ok":true,"act":"%s","preset":"%s","phv_cut":"%s","hw":{"phv_l":"%s","phv_db":"%s","playvol":"%s","playvol_db":"%s","canvol0":"%s","ambcanvol0":"%s","limity":"%s"}}\n' \
                            "$ACT" "$DP" "$DPC" "$R_PHV" "$R_PHV_DB" "$R_PLAY" "$R_PLAY_DB" "$R_CAN" "$R_ACAN" "$R_LIM"
                    else
                        printf '{"ok":false,"error":"%s"}\n' "$(printf '%s' "$TOUT" | json_escape)"
                    fi
                else
                    printf '{"ok":false,"error":"a40_dnc_tune binary missing"}\n'
                fi
                ;;
            open_aclab)
                if pid_alive "$TMP_DIR/a40_aclab.pid"; then
                    kill `$BB cat "$TMP_DIR/a40_aclab.pid"` 2>/dev/null
                    printf '{"ok":true,"act":"open_aclab","state":"closed"}\n'
                elif [ -x "$BIN_ACLAB" ]; then
                    if pid_alive "$TMP_DIR/a40_menu.pid"; then
                        kill `$BB cat "$TMP_DIR/a40_menu.pid"` 2>/dev/null
                        $BB sleep 1
                    fi
                    $BB setsid "$BIN_ACLAB" </dev/null >/dev/null 2>&1 &
                    printf '{"ok":true,"act":"open_aclab","state":"opened"}\n'
                else
                    printf '{"ok":false,"error":"a40_aclab binary not executable"}\n'
                fi
                ;;
            usbmic)
                UM=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="mode"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                UG=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="gain"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                UL=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="lowcut"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                case "$UG" in ''|*[!0-9]*) ;; *) [ "$UG" -ge 0 ] && [ "$UG" -le 36 ] && persist_setting_kv USBMIC_GAIN_DB "$UG" ;; esac
                case "$UL" in 0|1) persist_setting_kv USBMIC_LOWCUT "$UL" ;; esac
                if [ -x "$SCRIPT_DIR/a40_usb_mic.sh" ]; then
                    case "$UM" in
                        on|1|combo|mic)
                            persist_setting_kv USBMIC_EN 1
                            OUT=`sh "$SCRIPT_DIR/a40_usb_mic.sh" on 1 2>&1`
                            printf '{"ok":true,"act":"usbmic","mode":"on","msg":"%s"}\n' "$(printf '%s' "$OUT" | json_escape)"
                            ;;
                        off|0)
                            persist_setting_kv USBMIC_EN 0
                            OUT=`sh "$SCRIPT_DIR/a40_usb_mic.sh" off 1 2>&1`
                            printf '{"ok":true,"act":"usbmic","mode":"off","msg":"%s"}\n' "$(printf '%s' "$OUT" | json_escape)"
                            ;;
                        config)
                            if pid_alive "$TMP_DIR/a40_usbmic.pid"; then
                                kill -HUP `$BB cat "$TMP_DIR/a40_usbmic.pid"` 2>/dev/null
                            fi
                            printf '{"ok":true,"act":"usbmic","mode":"config"}\n'
                            ;;
                        *)
                            printf '{"ok":false,"error":"invalid mode"}\n'
                            ;;
                    esac
                else
                    printf '{"ok":false,"error":"a40_usb_mic.sh missing"}\n'
                fi
                ;;
            rec_toggle)
                if [ "$VAL" = "0" ] || ( [ "$VAL" != "1" ] && pid_alive "$TMP_DIR/a40_rec.pid" ); then
                    [ -f "$TMP_DIR/a40_rec.pid" ] && kill `$BB cat "$TMP_DIR/a40_rec.pid"` 2>/dev/null
                    printf '{"ok":true,"act":"rec_toggle","state":"stopped"}\n'
                elif [ -x "$BIN_REC" ]; then
                    RG=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="gain"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    RL=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="lowcut"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                    RD=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="dir"{print $2; exit}' | url_decode | $BB tr -d '\r'`
                    case "$RG" in ''|*[!0-9]*) RG=`read_kv_default "$(active_settings_file)" REC_GAIN_DB 18` ;; *) [ "$RG" -ge 0 ] && [ "$RG" -le 36 ] && persist_setting_kv REC_GAIN_DB "$RG" || RG=18 ;; esac
                    case "$RL" in 0|1) persist_setting_kv REC_LOWCUT "$RL" ;; *) RL=`read_kv_default "$(active_settings_file)" REC_LOWCUT 1` ;; esac
                    case "$RD" in
                        /contents/*|/contents_ext/*)
                            case "$RD" in *..*) RD=/contents/MUSIC/Recordings ;; *) persist_setting_kv REC_DIR "$RD" ;; esac ;;
                        *) RD=`read_kv_default "$(active_settings_file)" REC_DIR /contents/MUSIC/Recordings` ;;
                    esac
                    $BB setsid "$BIN_REC" --gain "$RG" --lowcut "$RL" --dir "$RD" </dev/null >/dev/null 2>&1 &
                    printf '{"ok":true,"act":"rec_toggle","state":"started","gain":"%s","lowcut":"%s","dir":"%s"}\n' "$RG" "$RL" "$(printf '%s' "$RD" | json_escape)"
                else
                    printf '{"ok":false,"error":"a40_rec binary not executable"}\n'
                fi
                ;;
            save_combos)
                KC="$DATA_DIR/key_combos.conf"
                CODE_VOL_UP=`read_kv_default "$KC" CODE_VOL_UP 115`
                CODE_VOL_DOWN=`read_kv_default "$KC" CODE_VOL_DOWN 114`
                CODE_PLAY=`read_kv_default "$KC" CODE_PLAY 28`
                CODE_NEXT=`read_kv_default "$KC" CODE_NEXT 106`
                CODE_PREV=`read_kv_default "$KC" CODE_PREV 105`
                CODE_HOLD=`read_kv_default "$KC" CODE_HOLD 35`
                double_key_code=`read_kv_default "$KC" double_key_code 0`
                combo_vol_both=`read_kv_default "$KC" combo_vol_both cycle_nc`
                combo_play_volup=`read_kv_default "$KC" combo_play_volup screenshot`
                combo_play_voldown=`read_kv_default "$KC" combo_play_voldown toggle_gain`
                combo_next_prev=`read_kv_default "$KC" combo_next_prev open_menu`
                double_key=`read_kv_default "$KC" double_key toggle_lowlat`
                menu_hold_ms=`read_kv_default "$KC" menu_hold_ms 0`
                menu_require_hold=`read_kv_default "$KC" menu_require_hold 1`

                PARSED=`printf '%s\n' "$BODY" | $BB tr '&' '\n'`
                OLD_IFS="$IFS"
                IFS='
'
                for line in $PARSED; do
                    k=`printf '%s' "$line" | $BB awk -F '=' '{print $1}' | url_decode | $BB tr -d ' \t\r'`
                    v=`printf '%s' "$line" | $BB awk -F '=' '{print $2}' | url_decode | $BB tr -d ' \t\r'`
                    case "$k" in
                        CODE_VOL_UP|CODE_VOL_DOWN|CODE_PLAY|CODE_NEXT|CODE_PREV|CODE_HOLD|double_key_code)
                            case "$v" in ''|*[!0-9]*) ;; *) [ "$v" -ge 0 ] && [ "$v" -le 999 ] && eval "$k=\"$v\"" ;; esac
                            ;;
                        menu_hold_ms)
                            case "$v" in ''|*[!0-9]*) ;; *) [ "$v" -ge 0 ] && [ "$v" -le 5000 ] && menu_hold_ms="$v" ;; esac
                            ;;
                        menu_require_hold)
                            case "$v" in 0|1) menu_require_hold="$v" ;; esac
                            ;;
                        combo_vol_both|combo_play_volup|combo_play_voldown|combo_next_prev|double_key)
                            case "$v" in cycle_nc|screenshot|toggle_gain|toggle_lowlat|chg_toggle|toggle_rec|open_menu|none) eval "$k=\"$v\"" ;; esac
                            ;;
                    esac
                done
                IFS="$OLD_IFS"

                cat << EOF > "$KC"
# Key combos & calibrated keycodes for a40_keyd
CODE_VOL_UP=$CODE_VOL_UP
CODE_VOL_DOWN=$CODE_VOL_DOWN
CODE_PLAY=$CODE_PLAY
CODE_NEXT=$CODE_NEXT
CODE_PREV=$CODE_PREV
CODE_HOLD=$CODE_HOLD
double_key_code=$double_key_code
combo_window_ms=450
double_window_ms=1200
menu_hold_ms=$menu_hold_ms
menu_require_hold=$menu_require_hold
log_events=1
combo_vol_both=$combo_vol_both
combo_play_volup=$combo_play_volup
combo_play_voldown=$combo_play_voldown
combo_next_prev=$combo_next_prev
double_key=$double_key
EOF
                if [ -f "$TMP_DIR/a40_keyd.pid" ]; then
                    kill -HUP `$BB cat "$TMP_DIR/a40_keyd.pid"` 2>/dev/null
                fi
                printf '{"ok":true,"act":"save_combos"}\n'
                ;;
            wifi_on)
                "$SCRIPT_DIR/a40_wifi.sh" on
                ;;
            wifi_off)
                "$SCRIPT_DIR/a40_wifi.sh" off
                ;;
            wifi_disconnect)
                "$SCRIPT_DIR/a40_wifi.sh" disconnect
                ;;
            wifi_connect)
                W_SSID=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="ssid"{sub(/^ssid=/,""); print; exit}' | url_decode`
                [ -n "$W_SSID" ] || W_SSID=`get_qs_param ssid`
                W_PSK=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="psk"{sub(/^psk=/,""); print; exit}' | url_decode`
                [ -n "$W_PSK" ] || W_PSK=`get_qs_param psk`
                W_SAVED=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="saved"{print $2; exit}' | url_decode`
                [ -n "$W_SAVED" ] || W_SAVED=`get_qs_param saved`
                if [ "$W_SAVED" = "1" ]; then
                    "$SCRIPT_DIR/a40_wifi.sh" connect_saved "$W_SSID"
                else
                    "$SCRIPT_DIR/a40_wifi.sh" connect "$W_SSID" "$W_PSK"
                fi
                ;;
            wifi_forget)
                W_SSID=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="ssid"{sub(/^ssid=/,""); print; exit}' | url_decode`
                [ -n "$W_SSID" ] || W_SSID=`get_qs_param ssid`
                "$SCRIPT_DIR/a40_wifi.sh" forget "$W_SSID"
                ;;
            spotify_start)
                SP_MODE=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="mode"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                "$SCRIPT_DIR/a40_spotify.sh" start "$SP_MODE"
                ;;
            spotify_stop)
                "$SCRIPT_DIR/a40_spotify.sh" stop
                ;;
            spotify_logout)
                "$SCRIPT_DIR/a40_spotify.sh" logout
                ;;
            spotify_config)
                SP_NAME=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="device_name"{sub(/^device_name=/,""); print; exit}' | url_decode`
                SP_PROXY=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="proxy_url"{sub(/^proxy_url=/,""); print; exit}' | url_decode`
                SP_BR=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="bitrate"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                SP_FLAC=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="flac"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                SP_AUTH=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="auth_mode"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                SP_NORM=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="norm"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                SP_AMODE=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="audio_mode"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                "$SCRIPT_DIR/a40_spotify.sh" save_config "$SP_NAME" "$SP_PROXY" "$SP_BR" "$SP_FLAC" "$SP_AUTH" "$SP_NORM" "$SP_AMODE"
                ;;
            ytm_start)
                "$SCRIPT_DIR/a40_ytm.sh" start
                ;;
            ytm_stop)
                "$SCRIPT_DIR/a40_ytm.sh" stop
                ;;
            ytm_logout)
                "$SCRIPT_DIR/a40_ytm.sh" logout
                ;;
            ytm_config)
                Y_PROXY=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="proxy"{sub(/^proxy=/,""); print; exit}' | url_decode`
                [ -n "$Y_PROXY" ] || Y_PROXY=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="proxy_url"{sub(/^proxy_url=/,""); print; exit}' | url_decode`
                Y_QUAL=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="quality"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                Y_AMODE=`printf '%s\n' "$BODY" | $BB tr '&' '\n' | $BB awk -F '=' '$1=="audio_mode"{print $2; exit}' | url_decode | $BB tr -d ' \t\r'`
                "$SCRIPT_DIR/a40_ytm.sh" save_config "$Y_PROXY" "$Y_QUAL" "$Y_AMODE"
                ;;
            *)
                printf '{"ok":false,"error":"unknown live_control act"}\n'
                ;;
        esac
        ;;

    screenshot)
        json_header
        if is_contents_mounted; then
            SDIR="$CFW_DIR/screenshots"
        else
            SDIR="$VAR_SHOT_DIR"
        fi
        $BB mkdir -p "$SDIR" 2>/dev/null
        STAMP=`$BB date '+%Y%m%d_%H%M%S' 2>/dev/null`
        FNAME="shot_${STAMP}.bmp"
        OUT="$SDIR/$FNAME"
        if [ -x "$BIN_KEYD" ]; then
            ERR=`"$BIN_KEYD" --screenshot "$OUT" 2>&1`
            RC=$?
            if [ "$RC" = "0" ] && [ -s "$OUT" ]; then
                printf '{"ok":true,"file":"%s","path":"%s"}\n' "$FNAME" "$(printf '%s' "$OUT" | json_escape)"
            else
                printf '{"ok":false,"error":"%s"}\n' "$(printf '%s' "$ERR" | json_escape)"
            fi
        else
            printf '{"ok":false,"error":"a40_keyd binary not executable"}\n'
        fi
        ;;

    list_shots)
        json_header
        FILES=""
        for d in "$CFW_DIR/screenshots" "$VAR_SHOT_DIR"; do
            [ -d "$d" ] || continue
            for f in "$d"/*.bmp; do
                [ -f "$f" ] || continue
                bn=`$BB basename "$f"`
                FILES="${FILES}${bn}
"
            done
        done
        SORTED=`printf '%s' "$FILES" | $BB awk 'NF' | $BB sort -ru`
        printf '{"ok":true,"files":['
        FIRST=1
        for bn in $SORTED; do
            [ "$FIRST" = "1" ] && FIRST=0 || printf ','
            printf '"%s"' "$(printf '%s' "$bn" | json_escape)"
        done
        printf ']}\n'
        ;;

    get_shot)
        FNAME=`get_qs_param file`
        case "$FNAME" in
            ""|*/*|*..*|*[!A-Za-z0-9_.-]*)
                printf "Status: 400 Bad Request\r\nContent-Type: text/plain\r\n\r\ninvalid filename\n"
                exit 0
                ;;
            *.bmp) ;;
            *)
                printf "Status: 400 Bad Request\r\nContent-Type: text/plain\r\n\r\nonly bmp allowed\n"
                exit 0
                ;;
        esac
        TARGET=""
        if [ -f "$CFW_DIR/screenshots/$FNAME" ]; then
            TARGET="$CFW_DIR/screenshots/$FNAME"
        elif [ -f "$VAR_SHOT_DIR/$FNAME" ]; then
            TARGET="$VAR_SHOT_DIR/$FNAME"
        fi
        if [ -n "$TARGET" ]; then
            printf "Content-Type: image/bmp\r\nCache-Control: no-store\r\n\r\n"
            $BB cat "$TARGET"
        else
            printf "Status: 404 Not Found\r\nContent-Type: text/plain\r\n\r\nnot found\n"
        fi
        ;;

    list_recs)
        json_header
        CDIR=`read_kv_default "$(active_settings_file)" REC_DIR /contents/MUSIC/Recordings`
        FILES=""
        for d in "$CDIR" "/contents/MUSIC/Recordings" "/contents_ext/MUSIC/Recordings" "$CFW_DIR/recordings" "$VAR_REC_DIR"; do
            [ -d "$d" ] || continue
            for f in "$d"/*.wav; do
                [ -f "$f" ] || continue
                bn=`$BB basename "$f"`
                FILES="${FILES}${bn}
"
            done
        done
        SORTED=`printf '%s' "$FILES" | $BB awk 'NF' | $BB sort -ru`
        printf '{"ok":true,"files":['
        FIRST=1
        for bn in $SORTED; do
            [ "$FIRST" = "1" ] && FIRST=0 || printf ','
            printf '"%s"' "$(printf '%s' "$bn" | json_escape)"
        done
        printf ']}\n'
        ;;

    get_rec|del_rec)
        FNAME=`get_qs_param file`
        case "$FNAME" in
            ""|*/*|*..*|*[!A-Za-z0-9_.-]*)
                printf "Status: 400 Bad Request\r\nContent-Type: text/plain\r\n\r\ninvalid filename\n"
                exit 0
                ;;
            *.wav) ;;
            *)
                printf "Status: 400 Bad Request\r\nContent-Type: text/plain\r\n\r\nonly wav allowed\n"
                exit 0
                ;;
        esac
        CDIR=`read_kv_default "$(active_settings_file)" REC_DIR /contents/MUSIC/Recordings`
        TARGET=""
        for d in "$CDIR" "/contents/MUSIC/Recordings" "/contents_ext/MUSIC/Recordings" "$CFW_DIR/recordings" "$VAR_REC_DIR"; do
            if [ -f "$d/$FNAME" ]; then
                TARGET="$d/$FNAME"
                break
            fi
        done
        if [ "$CMD" = "del_rec" ]; then
            json_header
            if [ -n "$TARGET" ] && $BB rm -f "$TARGET"; then
                printf '{"ok":true,"deleted":"%s"}\n' "$(printf '%s' "$FNAME" | json_escape)"
            else
                printf '{"ok":false,"error":"not found or delete failed"}\n'
            fi
        elif [ -n "$TARGET" ]; then
            printf "Content-Type: audio/wav\r\nCache-Control: no-store\r\n\r\n"
            $BB cat "$TARGET"
        else
            printf "Status: 404 Not Found\r\nContent-Type: text/plain\r\n\r\nnot found\n"
        fi
        ;;

    log)
        json_header
        NAME=`get_qs_param name`
        LPATH=""
        case "$NAME" in
            boot)  LPATH="$CFW_DIR/feat_boot_log.txt" ;;
            perf)  LPATH="$TMP_DIR/a40_perf.log" ;;
            chg)   LPATH="$TMP_DIR/a40_chg_guard.log" ;;
            keyd)  LPATH="$TMP_DIR/a40_keyd.log" ;;
            keys)  LPATH="$TMP_DIR/a40_key_events.log" ;;
            menu)  LPATH="$TMP_DIR/a40_menu.log" ;;
            bthid) LPATH="$TMP_DIR/a40_bthid.log" ;;
            aclab) LPATH="$TMP_DIR/a40_aclab.log" ;;
            stc)   LPATH="$TMP_DIR/a40_stc.log" ;;
            rec)   LPATH="$TMP_DIR/a40_rec.log" ;;
            web)   LPATH="$TMP_DIR/a40_web.log" ;;
            rndis) LPATH="$TMP_DIR/a40_rndis.log" ;;
        esac
        if [ -n "$LPATH" ] && [ -r "$LPATH" ]; then
            CONTENT=`$BB tail -n 200 "$LPATH" 2>/dev/null | json_escape`
            printf '{"ok":true,"name":"%s","path":"%s","text":"%s"}\n' "$NAME" "$LPATH" "$CONTENT"
        else
            printf '{"ok":true,"name":"%s","path":"%s","text":"(empty or missing)"}\n' "$NAME" "$LPATH"
        fi
        ;;

    ui_custom)
        json_header
        UC_F="/data/a40_ui/ui_custom.json"
        [ -s "$UC_F" ] || UC_F="$SCRIPT_DIR/ui_qml/ui_custom.json"
        if [ -s "$UC_F" ]; then
            printf '{"ok":true,"ui_custom":'
            $BB cat "$UC_F"
            printf '}\n'
        else
            printf '{"ok":true,"ui_custom":{"version":1,"settings":{},"home_buttons":[]}}\n'
        fi
        ;;

    save_ui_custom)
        json_header
        BODY=`read_post_body`
        TRIM_FIRST=`printf '%s' "$BODY" | $BB tr -d ' \t\r\n' | $BB cut -c1`
        if [ "$TRIM_FIRST" = "{" ] && [ "${#BODY}" -gt 10 ] && [ "${#BODY}" -lt 65536 ]; then
            $BB mkdir -p /data/a40_ui 2>/dev/null
            $BB chmod 755 /data/a40_ui 2>/dev/null
            printf '%s\n' "$BODY" > /data/a40_ui/ui_custom.json.tmp
            $BB mv -f /data/a40_ui/ui_custom.json.tmp /data/a40_ui/ui_custom.json
            $BB chmod 644 /data/a40_ui/ui_custom.json
            $BB sync 2>/dev/null
            printf '{"ok":true}\n'
        else
            printf '{"ok":false,"error":"invalid json payload"}\n'
        fi
        ;;

    reset_ui_custom)
        json_header
        if [ -s "$SCRIPT_DIR/ui_qml/ui_custom.json" ]; then
            $BB mkdir -p /data/a40_ui 2>/dev/null
            $BB chmod 755 /data/a40_ui 2>/dev/null
            $BB cp -f "$SCRIPT_DIR/ui_qml/ui_custom.json" /data/a40_ui/ui_custom.json
            $BB chmod 644 /data/a40_ui/ui_custom.json
            $BB sync 2>/dev/null
            printf '{"ok":true,"ui_custom":'
            $BB cat /data/a40_ui/ui_custom.json
            printf '}\n'
        else
            printf '{"ok":false,"error":"default ui_custom.json missing"}\n'
        fi
        ;;

    check_arm_rebuild_db)
        json_header
        ARMF="$TMP_DIR/a40_arm_rebuild_db"
        if [ -f "$ARMF" ]; then
            TS=`read_num_or_zero "$ARMF"`
            NOW=`$BB date +%s 2>/dev/null`
            $BB rm -f "$ARMF"
            DIFF=$((NOW - TS))
            if [ "$DIFF" -ge -5 ] && [ "$DIFF" -le 15 ]; then
                printf '{"ok":true,"armed":true}\n'
            else
                printf '{"ok":true,"armed":false}\n'
            fi
        else
            printf '{"ok":true,"armed":false}\n'
        fi
        ;;

    dnc_status)
        json_header
        if [ -x "$BIN_DNC_TUNE" ]; then
            TOUT=`"$BIN_DNC_TUNE" --status 2>/dev/null`
            R_PHV=`printf '%s\n' "$TOUT" | $BB awk -F '=' '$1=="PHV_L"{print $2; exit}'`
            R_PHV_DB=`printf '%s\n' "$TOUT" | $BB awk -F '=' '$1=="PHV_DB"{print $2; exit}'`
            R_PLAY=`printf '%s\n' "$TOUT" | $BB awk -F '=' '$1=="PLAYVOL"{print $2; exit}'`
            R_PLAY_DB=`printf '%s\n' "$TOUT" | $BB awk -F '=' '$1=="PLAYVOL_DB"{print $2; exit}'`
            R_CAN=`printf '%s\n' "$TOUT" | $BB awk -F '=' '$1=="CANVOL0"{print $2; exit}'`
            R_ACAN=`printf '%s\n' "$TOUT" | $BB awk -F '=' '$1=="AMBCANVOL0"{print $2; exit}'`
            R_LIM=`printf '%s\n' "$TOUT" | $BB awk -F '=' '$1=="LIMITY"{print $2; exit}'`
            printf '{"ok":true,"hw":{"phv_l":"%s","phv_db":"%s","playvol":"%s","playvol_db":"%s","canvol0":"%s","ambcanvol0":"%s","limity":"%s"}}\n' \
                "$R_PHV" "$R_PHV_DB" "$R_PLAY" "$R_PLAY_DB" "$R_CAN" "$R_ACAN" "$R_LIM"
        else
            printf '{"ok":false,"error":"a40_dnc_tune binary missing"}\n'
        fi
        ;;

    stc_live)
        json_header
        STC_RUN=false; pid_alive "$TMP_DIR/a40_stc.pid" && STC_RUN=true
        STC_ST=`read_kv_default "$TMP_DIR/a40_stc.state" STATE STOPPED`
        STC_DB=`read_kv_default "$TMP_DIR/a40_stc.state" DBFS -120.0`
        STC_FL=`read_kv_default "$TMP_DIR/a40_stc.state" FLOOR -90.0`
        STC_TR=`read_kv_default "$TMP_DIR/a40_stc.state" TRIGGERS 0`
        STC_CAL=`read_kv_default "$TMP_DIR/a40_stc.state" CAL 0`
        [ -s "$DATA_DIR/stc_voice_cal.conf" ] && STC_CAL=1
        CAL_PH=`read_kv_default "$TMP_DIR/a40_stc_cal.state" PHASE 0`
        CAL_PCT=`read_kv_default "$TMP_DIR/a40_stc_cal.state" PCT 0`
        CAL_OK=`read_kv_default "$TMP_DIR/a40_stc_cal.state" OK 0`
        CAL_MSG=""
        if [ -f "$TMP_DIR/a40_stc_cal.state" ]; then
            CAL_MSG=`$BB awk -F '=' '$1=="MSG"{sub(/^MSG=/,""); print; exit}' "$TMP_DIR/a40_stc_cal.state" 2>/dev/null`
        fi
        if ! pid_alive "$TMP_DIR/a40_stc_cal.pid" && [ "$CAL_PH" != "0" ]; then
            CAL_PH=0
        fi
        printf '{"ok":true,"stc":{"running":%s,"state":"%s","dbfs":"%s","floor":"%s","triggers":%s,"cal":%s},"stc_cal":{"phase":%s,"pct":%s,"ok":%s,"msg":"%s"}}\n' \
            "$STC_RUN" "$(printf '%s' "$STC_ST" | json_escape)" "$STC_DB" "$STC_FL" "$STC_TR" "$STC_CAL" \
            "$CAL_PH" "$CAL_PCT" "$CAL_OK" "$(printf '%s' "$CAL_MSG" | json_escape)"
        ;;

    ui_bundle)
        json_header
        SF=`active_settings_file`
        UC_F="/data/a40_ui/ui_custom.json"
        [ -s "$UC_F" ] || UC_F="$SCRIPT_DIR/ui_qml/ui_custom.json"
        STC_RUN=false; pid_alive "$TMP_DIR/a40_stc.pid" && STC_RUN=true
        STC_ST=`read_kv_default "$TMP_DIR/a40_stc.state" STATE STOPPED`
        STC_DB=`read_kv_default "$TMP_DIR/a40_stc.state" DBFS -120.0`
        STC_FL=`read_kv_default "$TMP_DIR/a40_stc.state" FLOOR -90.0`
        STC_TR=`read_kv_default "$TMP_DIR/a40_stc.state" TRIGGERS 0`
        STC_CAL=`read_kv_default "$TMP_DIR/a40_stc.state" CAL 0`
        [ -s "$DATA_DIR/stc_voice_cal.conf" ] && STC_CAL=1
        CAL_PH=`read_kv_default "$TMP_DIR/a40_stc_cal.state" PHASE 0`
        CAL_PCT=`read_kv_default "$TMP_DIR/a40_stc_cal.state" PCT 0`
        CAL_OK=`read_kv_default "$TMP_DIR/a40_stc_cal.state" OK 0`
        CAL_MSG=""
        if [ -f "$TMP_DIR/a40_stc_cal.state" ]; then
            CAL_MSG=`$BB awk -F '=' '$1=="MSG"{sub(/^MSG=/,""); print; exit}' "$TMP_DIR/a40_stc_cal.state" 2>/dev/null`
        fi
        if ! pid_alive "$TMP_DIR/a40_stc_cal.pid" && [ "$CAL_PH" != "0" ]; then CAL_PH=0; fi

        UM_AUTO=`read_num_or_zero "${SYS_BASE}/sys/module/a40_uac_mic/parameters/auto_attach"`
        DAC_DIR=`read_num_or_zero "${SYS_BASE}/sys/module/a40_uac_mic/parameters/dac_direct"`
        R_RUN=false; $BB grep -q 'rndis0:' "${SYS_BASE}/proc/net/dev" 2>/dev/null && R_RUN=true
        WIFI_EN=false; WIFI_ST="OFF"; WIFI_SSID=""; WIFI_IP=""
        if [ -d /sys/class/net/wlan0 ]; then
            WIFI_EN=true
            WIFI_IP=`$BB ifconfig wlan0 2>/dev/null | $BB awk '/inet addr:/{sub(/.*inet addr:/,""); sub(/ .*/,""); print; exit}'`
            if [ -x "$SCRIPT_DIR/wifi/wpa_cli" ] && [ -S /tmp/wpa_ctrl/wlan0 ]; then
                _ws_r=`"$SCRIPT_DIR/wifi/wpa_cli" -p /tmp/wpa_ctrl -i wlan0 status 2>/dev/null`
                _wst=`printf '%s\n' "$_ws_r" | $BB awk -F= '$1=="wpa_state"{print $2; exit}'`
                WIFI_SSID=`printf '%s\n' "$_ws_r" | $BB awk -F= '$1=="ssid"{sub(/^ssid=/,""); print; exit}'`
                case "$_wst" in
                    COMPLETED) [ -n "$WIFI_IP" ] && WIFI_ST="CONNECTED" || WIFI_ST="DHCP" ;;
                    SCANNING) WIFI_ST="SCANNING" ;;
                    AUTHENTICATING|ASSOCIATING|ASSOCIATED|4WAY_HANDSHAKE|GROUP_HANDSHAKE) WIFI_ST="CONNECTING" ;;
                    *) WIFI_ST="DISCONNECTED" ;;
                esac
            else
                WIFI_ST="DISCONNECTED"
            fi
        fi
        BSTAT=`read_line_raw "${SYS_BASE}/sys/class/power_supply/battery/status"`
        NCM=`get_amixer_val 1`; GAIN=`get_amixer_val 29`; LAT=`get_amixer_val 40`

        FM=`read_kv_default "$SF" FM 0`; NC=`read_kv_default "$SF" NC 0`; CA=`read_kv_default "$SF" CA 0`
        VPT=`read_kv_default "$SF" VPT 0`; LINEOUT=`read_kv_default "$SF" LINEOUT 0`; NC_IN_DAC=`read_kv_default "$SF" NC_IN_DAC 1`
        PERF_TUNE=`read_kv_default "$SF" PERF_TUNE 1`; IO_SCHED=`read_kv_default "$SF" IO_SCHED deadline`
        SD_READAHEAD=`read_kv_default "$SF" SD_READAHEAD 1024`; CPU_SCENE=`read_kv_default "$SF" CPU_SCENE 0`
        CPU_MAX_FREQ=`read_kv_default "$SF" CPU_MAX_FREQ 1300000`; CPU_SLEEP_MAX=`read_kv_default "$SF" CPU_SLEEP_MAX 1300000`
        DAC_LOWLAT=`read_kv_default "$SF" DAC_LOWLAT 0`; DAC_DIRECT_S=`read_kv_default "$SF" DAC_DIRECT 0`; CHG_GUARD=`read_kv_default "$SF" CHG_GUARD 1`
        CHG_LIMIT=`read_kv_default "$SF" CHG_LIMIT 85`; CHG_DAC_LIMIT=`read_kv_default "$SF" CHG_DAC_LIMIT 75`
        CHG_STOP_CMD=`read_kv_default "$SF" CHG_STOP_CMD CO.F`; KEY_COMBO=`read_kv_default "$SF" KEY_COMBO 1`
        WEB_UI=`read_kv_default "$SF" WEB_UI 1`; USB_RNDIS=`read_kv_default "$SF" USB_RNDIS 0`
        STC_THRESH_DB=`read_kv_default "$SF" STC_THRESH_DB 10`; STC_TRIG_MS=`read_kv_default "$SF" STC_TRIG_MS 100`
        STC_HOLD=`read_kv_default "$SF" STC_HOLD 8`; STC_DUCK=`read_kv_default "$SF" STC_DUCK 25`
        STC_AMB_MODE=`read_kv_default "$SF" STC_AMB_MODE 6`; STC_VOICE_STRICT=`read_kv_default "$SF" STC_VOICE_STRICT 1`
        STC_ALERT=`read_kv_default "$SF" STC_ALERT 0`
        ASM_MODE=`read_kv_default "$SF" ASM_MODE 5`
        DNC_PRESET=`read_kv_default "$SF" DNC_PRESET stock`
        DNC_PHV_CUT=`read_kv_default "$SF" DNC_PHV_CUT 0`
        DNC_LPF_HZ=`read_kv_default "$SF" DNC_LPF_HZ 9124`
        DNC_BASS_DB=`read_kv_default "$SF" DNC_BASS_DB 0`
        DNC_BASS_HZ=`read_kv_default "$SF" DNC_BASS_HZ 160`
        DNC_MID_DB=`read_kv_default "$SF" DNC_MID_DB 0`
        DNC_MID_HZ=`read_kv_default "$SF" DNC_MID_HZ 700`
        DNC_NOTCH_HZ=`read_kv_default "$SF" DNC_NOTCH_HZ 8000`
        DNC_NOTCH_DB=`read_kv_default "$SF" DNC_NOTCH_DB -20`
        DNC_LIM_THR=`read_kv_default "$SF" DNC_LIM_THR 159`
        DNC_VOICE3_ENH=`read_kv_default "$SF" DNC_VOICE3_ENH 1`
        NC_USER_GAIN=`read_kv_default "$SF" NC_USER_GAIN 30`
        NC_BASE_L=`read_kv_default "$SF" NC_BASE_L 25`
        NC_BASE_R=`read_kv_default "$SF" NC_BASE_R 25`
        NC_AMB_GAIN=`read_kv_default "$SF" NC_AMB_GAIN 30`
        NC_HP_TYPE=`read_kv_default "$SF" NC_HP_TYPE 2`

        printf '{"ok":true,"ui_custom":'
        if [ -s "$UC_F" ]; then $BB cat "$UC_F"; else printf '{"version":1,"settings":{},"home_buttons":[]}'; fi
        SP_RUN=false; pid_alive "/tmp/a40_spotify/spotifyd.pid" && SP_RUN=true
        YTM_RUN=false; pid_alive "/tmp/a40_ytm/ytmd.pid" && YTM_RUN=true
        printf ',"status":{"battery":{"status":"%s"},"audio":{"nc_mode":"%s","smaster_gain":"%s","playback_lat":"%s"},"daemons":{"rndis":%s},"stc":{"running":%s,"state":"%s","dbfs":"%s","floor":"%s","triggers":%s,"cal":%s},"usbmic":{"enabled":%s,"dac_direct":%s},"wifi":{"enabled":%s,"state":"%s","ssid":"%s","ip":"%s"},"spotify":{"running":%s},"ytm":{"running":%s}},' \
            "$(printf '%s' "$BSTAT" | json_escape)" "$NCM" "$GAIN" "$LAT" "$R_RUN" \
            "$STC_RUN" "$(printf '%s' "$STC_ST" | json_escape)" "$STC_DB" "$STC_FL" "$STC_TR" "$STC_CAL" \
            "$( [ "$UM_AUTO" = "1" ] && echo true || echo false )" "$DAC_DIR" \
            "$WIFI_EN" "$WIFI_ST" "$(printf '%s' "$WIFI_SSID" | json_escape)" "$(printf '%s' "$WIFI_IP" | json_escape)" "$SP_RUN" "$YTM_RUN"
        printf '"stc_cal":{"phase":%s,"pct":%s,"ok":%s,"msg":"%s"},' \
            "$CAL_PH" "$CAL_PCT" "$CAL_OK" "$(printf '%s' "$CAL_MSG" | json_escape)"
        printf '"settings":{"FM":"%s","NC":"%s","CA":"%s","VPT":"%s","LINEOUT":"%s","NC_IN_DAC":"%s","PERF_TUNE":"%s","IO_SCHED":"%s","SD_READAHEAD":"%s","CPU_SCENE":"%s","CPU_MAX_FREQ":"%s","CPU_SLEEP_MAX":"%s","DAC_LOWLAT":"%s","DAC_DIRECT":"%s","CHG_GUARD":"%s","CHG_LIMIT":"%s","CHG_DAC_LIMIT":"%s","CHG_STOP_CMD":"%s","KEY_COMBO":"%s","WEB_UI":"%s","USB_RNDIS":"%s","STC_THRESH_DB":"%s","STC_TRIG_MS":"%s","STC_HOLD":"%s","STC_DUCK":"%s","STC_AMB_MODE":"%s","STC_VOICE_STRICT":"%s","STC_ALERT":"%s","ASM_MODE":"%s","DNC_PRESET":"%s","DNC_PHV_CUT":"%s","DNC_LPF_HZ":"%s","DNC_BASS_DB":"%s","DNC_BASS_HZ":"%s","DNC_MID_DB":"%s","DNC_MID_HZ":"%s","DNC_NOTCH_HZ":"%s","DNC_NOTCH_DB":"%s","DNC_LIM_THR":"%s","DNC_VOICE3_ENH":"%s","NC_USER_GAIN":"%s","NC_BASE_L":"%s","NC_BASE_R":"%s","NC_AMB_GAIN":"%s","NC_HP_TYPE":"%s"}}\n' \
            "$FM" "$NC" "$CA" "$VPT" "$LINEOUT" "$NC_IN_DAC" "$PERF_TUNE" "$IO_SCHED" "$SD_READAHEAD" "$CPU_SCENE" "$CPU_MAX_FREQ" "$CPU_SLEEP_MAX" "$DAC_LOWLAT" "$DAC_DIRECT_S" "$CHG_GUARD" "$CHG_LIMIT" "$CHG_DAC_LIMIT" "$CHG_STOP_CMD" "$KEY_COMBO" "$WEB_UI" "$USB_RNDIS" "$STC_THRESH_DB" "$STC_TRIG_MS" "$STC_HOLD" "$STC_DUCK" "$STC_AMB_MODE" "$STC_VOICE_STRICT" "$STC_ALERT" "$ASM_MODE" "$DNC_PRESET" "$DNC_PHV_CUT" "$DNC_LPF_HZ" "$DNC_BASS_DB" "$DNC_BASS_HZ" "$DNC_MID_DB" "$DNC_MID_HZ" "$DNC_NOTCH_HZ" "$DNC_NOTCH_DB" "$DNC_LIM_THR" "$DNC_VOICE3_ENH" "$NC_USER_GAIN" "$NC_BASE_L" "$NC_BASE_R" "$NC_AMB_GAIN" "$NC_HP_TYPE"
        ;;

    wifi_status)
        json_header
        "$SCRIPT_DIR/a40_wifi.sh" status
        ;;

    wifi_scan)
        json_header
        "$SCRIPT_DIR/a40_wifi.sh" scan
        ;;

    spotify_status)
        json_header
        "$SCRIPT_DIR/a40_spotify.sh" status
        ;;

    spotify_api)
        json_header
        SP_PATH=`get_qs_param path`
        SP_METHOD=`get_qs_param method`
        [ -n "$SP_METHOD" ] || SP_METHOD="${REQUEST_METHOD:-GET}"
        case "$SP_PATH" in
            /*) ;;
            *) SP_PATH="/$SP_PATH" ;;
        esac
        SP_REQ="$SCRIPT_DIR/spotify/a40_sp_req"
        if [ "$SP_METHOD" = "POST" ]; then
            SP_BODY=`read_post_body`
            [ -n "$SP_BODY" ] || SP_BODY="{}"
            _out=`printf '%s' "$SP_BODY" | "$SP_REQ" POST "$SP_PATH" - 15 2>/dev/null`
            _rc=$?
        else
            _out=`"$SP_REQ" GET "$SP_PATH" 15 2>/dev/null`
            _rc=$?
        fi
        if [ "$_rc" = "1" ]; then
            printf '{"ok":false,"error":"spotify daemon unreachable"}\n'
        elif [ -z "$_out" ]; then
            if [ "$_rc" = "0" ]; then
                printf '{"ok":true}\n'
            else
                printf '{"ok":false,"error":"spotify api error (rc=%s)"}\n' "$_rc"
            fi
        else
            printf '%s\n' "$_out"
        fi
        ;;

    spotify_cover)
        SP_CURL=`get_qs_param url`
        printf 'Content-Type: image/jpeg\r\nCache-Control: public, max-age=86400\r\n\r\n'
        _enc_url=`printf '%s' "$SP_CURL" | $BB awk 'BEGIN{for(i=0;i<256;i++)ord[sprintf("%c",i)]=i}{for(i=1;i<=length($0);i++){c=substr($0,i,1);if(c~/[A-Za-z0-9._~-]/)printf "%s",c;else printf "%%%02X",ord[c]}}'`
        "$SCRIPT_DIR/spotify/a40_sp_req" RAW "/a40/cover?url=${_enc_url}" 10 2>/dev/null
        ;;

    spotify_log)
        printf 'Content-Type: text/plain; charset=utf-8\r\nCache-Control: no-store\r\n\r\n'
        "$SCRIPT_DIR/a40_spotify.sh" log
        ;;

    ytm_status)
        json_header
        "$SCRIPT_DIR/a40_ytm.sh" status
        ;;

    ytm_api)
        json_header
        Y_PATH=`get_qs_param path`
        Y_METHOD=`get_qs_param method`
        [ -n "$Y_METHOD" ] || Y_METHOD="${REQUEST_METHOD:-GET}"
        case "$Y_PATH" in
            /*) ;;
            *) Y_PATH="/$Y_PATH" ;;
        esac
        SP_REQ="$SCRIPT_DIR/spotify/a40_sp_req"
        if [ "$Y_METHOD" = "POST" ]; then
            Y_BODY=`read_post_body`
            [ -n "$Y_BODY" ] || Y_BODY="{}"
            _out=`printf '%s' "$Y_BODY" | A40_REQ_PORT=3679 "$SP_REQ" POST "$Y_PATH" - 25 2>/dev/null`
            _rc=$?
        else
            _out=`A40_REQ_PORT=3679 "$SP_REQ" GET "$Y_PATH" 25 2>/dev/null`
            _rc=$?
        fi
        if [ "$_rc" = "1" ]; then
            printf '{"ok":false,"error":"ytm daemon unreachable"}\n'
        elif [ -z "$_out" ]; then
            if [ "$_rc" = "0" ]; then
                printf '{"ok":true}\n'
            else
                printf '{"ok":false,"error":"ytm api error (rc=%s)"}\n' "$_rc"
            fi
        else
            printf '%s\n' "$_out"
        fi
        ;;

    ytm_cover)
        Y_CURL=`get_qs_param url`
        printf 'Content-Type: image/jpeg\r\nCache-Control: public, max-age=86400\r\n\r\n'
        _enc_url=`printf '%s' "$Y_CURL" | $BB awk 'BEGIN{for(i=0;i<256;i++)ord[sprintf("%c",i)]=i}{for(i=1;i<=length($0);i++){c=substr($0,i,1);if(c~/[A-Za-z0-9._~-]/)printf "%s",c;else printf "%%%02X",ord[c]}}'`
        A40_REQ_PORT=3679 "$SCRIPT_DIR/spotify/a40_sp_req" RAW "/cover?url=${_enc_url}" 10 2>/dev/null
        ;;

    ytm_log)
        printf 'Content-Type: text/plain; charset=utf-8\r\nCache-Control: no-store\r\n\r\n'
        "$SCRIPT_DIR/a40_ytm.sh" log
        ;;

    reboot)
        json_header
        (
            $BB sleep 1
            $BB sync
            /system/bin/reboot 2>/dev/null || /bin/reboot 2>/dev/null || $BB reboot -f
        ) </dev/null >/dev/null 2>&1 &
        printf '{"ok":true,"rebooting":true}\n'
        ;;

    lan_cache|lan_cache_status|key_send|fs_list|fs_download|fs_upload|fs_delete|storage_stats|keepawake_status|keepawake_set)
        "$SCRIPT_DIR/a40_tools.sh" "$CMD"
        ;;

    panel_toggle|panel_open|panel_close|panel_status)
        json_header
        PANEL_SH="/system/etc/.a40_feat/on_key_action.sh"
        PANEL_PIDF="$TMP_DIR/a40_panel.pid"
        is_open=0
        pid_alive "$PANEL_PIDF" && is_open=1
        if [ "$CMD" != "panel_status" ] && [ -f "$PANEL_SH" ]; then
            if [ "$is_open" = "1" ] && [ "$CMD" != "panel_open" ]; then
                echo native > /data/a40_feat/ui_mode 2>/dev/null
                kill `$BB cat "$PANEL_PIDF" 2>/dev/null` 2>/dev/null
                $BB sleep 2
                is_open=0
            elif [ "$is_open" = "0" ] && [ "$CMD" != "panel_close" ]; then
                echo panel > /data/a40_feat/ui_mode 2>/dev/null
                $BB setsid /system/etc/.a40_feat/bin/a40_panel </dev/null >/dev/null 2>&1 &
                $BB sleep 2
                is_open=0
                pid_alive "$PANEL_PIDF" && is_open=1
            fi
        fi
        if [ "$is_open" = "1" ]; then
            printf '{"ok":true,"act":"panel","state":"open","pid":%s}\n' "`$BB cat "$PANEL_PIDF" 2>/dev/null | $BB tr -dc 0-9`"
        else
            printf '{"ok":true,"act":"panel","state":"closed"}\n'
        fi
        ;;

    fw_ping)
        json_header
        printf '{"ok":true,"svc":"a40_fw","ver":1}\n'
        ;;

    fw_list)
        json_header
        printf '{"ok":true,"svc":"a40_fw","ver":1,"targets":['
        _first=1
        for _t in panel keyd api lan tools photos start_web index on_key wifi wifi_boot mix guard; do
            _ps=`fw_target_paths "$_t"` || continue
            _p=""
            for _x in $_ps; do _p="$_x"; break; done
            _sz=`$BB stat -c '%s' "$_p" 2>/dev/null || echo 0`
            _md=`$BB md5sum "$_p" 2>/dev/null | $BB awk '{print $1}'`
            _bk=`$BB ls -t /data/a40_fw/backups/ 2>/dev/null | $BB grep "^${_t}\." | $BB head -n 1`
            [ "$_first" = "1" ] && _first=0 || printf ','
            printf '{"target":"%s","path":"%s","size":%s,"md5":"%s","last_backup":"%s"}' "$_t" "$_p" "$_sz" "$_md" "$_bk"
        done
        printf ']}\n'
        ;;

    fw_put)
        json_header
        T=`get_qs_param target`
        WANT_MD5=`get_qs_param md5 | $BB tr 'A-Z' 'a-z'`
        RESTART=`get_qs_param restart`
        LEN="${CONTENT_LENGTH:-0}"
        case "$LEN" in ''|*[!0-9]*) LEN=0 ;; esac
        if [ "$LEN" -le 0 ] || [ "$LEN" -gt 20000000 ]; then
            printf '{"ok":false,"error":"bad length (1..20000000 bytes)"}\n'; exit 0
        fi
        PATHS=`fw_target_paths "$T"`
        if [ -z "$PATHS" ]; then
            printf '{"ok":false,"error":"unknown target","target":"%s"}\n' "$T"; exit 0
        fi
        set -- `fw_target_kind "$T"`
        KIND="$1"; MODE="$2"
        # 1) receive body into /tmp only
        TMPF="$TMP_DIR/.fw_put.$$.tmp"
        $BB head -c "$LEN" > "$TMPF"
        ACT=`$BB stat -c '%s' "$TMPF" 2>/dev/null || echo 0`
        if [ "$ACT" != "$LEN" ]; then
            $BB rm -f "$TMPF"
            printf '{"ok":false,"error":"short body","got":%s,"want":%s}\n' "$ACT" "$LEN"; exit 0
        fi
        GOT_MD5=`$BB md5sum "$TMPF" 2>/dev/null | $BB awk '{print $1}'`
        if [ -n "$WANT_MD5" ] && [ -n "$GOT_MD5" ] && [ "$WANT_MD5" != "$GOT_MD5" ]; then
            $BB rm -f "$TMPF"
            printf '{"ok":false,"error":"md5 mismatch","got":"%s","want":"%s"}\n' "$GOT_MD5" "$WANT_MD5"; exit 0
        fi
        # 2) syntax check scripts before touching /system
        if [ "$KIND" = "script" ]; then
            if ! $BB sh -n "$TMPF" 2>/dev/null; then
                $BB rm -f "$TMPF"
                printf '{"ok":false,"error":"syntax check failed"}\n'; exit 0
            fi
        fi
        # 3) remount /system rw
        if ! fw_system_rw; then
            $BB rm -f "$TMPF"
            printf '{"ok":false,"error":"remount rw failed"}\n'; exit 0
        fi
        # 4) backup + atomic install (rollback on failure)
        $BB mkdir -p /data/a40_fw/backups 2>/dev/null
        TS=`$BB date +%Y%m%d_%H%M%S 2>/dev/null`
        [ -n "$TS" ] || TS="$$"
        BK=""; _i=0
        for P in $PATHS; do
            _i=$((_i + 1))
            if [ -f "$P" ]; then
                _b="/data/a40_fw/backups/${T}.${TS}.${_i}.bak"
                if $BB cp -f "$P" "$_b" 2>/dev/null; then
                    BK="${BK}${BK:+,}${_b}"
                fi
            fi
        done
        # prune older backups of this target: /data is only 36MB and a panel backup is ~7.7MB.
        # Keep the fresh backup(s) we just made (in $BK); delete stale ${T}.*.bak only after copy succeeded.
        if [ -n "$BK" ]; then
            for _ob in /data/a40_fw/backups/${T}.*.bak; do
                [ -f "$_ob" ] || continue
                case ",$BK," in
                    *",$_ob,"*) ;;
                    *) $BB rm -f "$_ob" 2>/dev/null ;;
                esac
            done
        fi
        _ok=1; _i=0
        for P in $PATHS; do
            _i=$((_i + 1))
            _new="${P}.fwnew.$$"
            if ! $BB cp -f "$TMPF" "$_new" 2>/dev/null || ! $BB chmod "$MODE" "$_new" 2>/dev/null || ! $BB mv -f "$_new" "$P" 2>/dev/null; then
                $BB rm -f "$_new" 2>/dev/null
                _ok=0; break
            fi
        done
        if [ "$_ok" != "1" ]; then
            _i=0
            for P in $PATHS; do
                _i=$((_i + 1)); _b="/data/a40_fw/backups/${T}.${TS}.${_i}.bak"
                [ -f "$_b" ] && $BB cp -f "$_b" "$P" 2>/dev/null
            done
            $BB sync 2>/dev/null
            $BB rm -f "$TMPF"
            fw_system_ro >/dev/null
            printf '{"ok":false,"error":"install failed, rolled back"}\n'; exit 0
        fi
        $BB sync 2>/dev/null
        $BB rm -f "$TMPF"
        # 5) remount ro (best effort; stays rw if busy)
        FS_NOW=`fw_system_ro`
        # 6) optional service restart
        RS="none"; RS_PID=""
        case "$RESTART" in
            panel)
                if pid_alive "$TMP_DIR/a40_panel.pid"; then
                    _old=`$BB cat "$TMP_DIR/a40_panel.pid" 2>/dev/null | $BB tr -dc 0-9`
                    kill "$_old" 2>/dev/null
                    fw_wait_gone "$_old"
                fi
                $BB setsid /system/etc/.a40_feat/bin/a40_panel </dev/null >/dev/null 2>&1 &
                _w=0
                while [ "$_w" -lt 50 ]; do
                    pid_alive "$TMP_DIR/a40_panel.pid" && break
                    $BB usleep 100000 2>/dev/null || $BB sleep 1
                    _w=$((_w + 1))
                done
                if pid_alive "$TMP_DIR/a40_panel.pid"; then RS="panel_started"; else RS="panel_start_failed"; fi
                RS_PID=`$BB cat "$TMP_DIR/a40_panel.pid" 2>/dev/null | $BB tr -dc 0-9`
                ;;
            keyd)
                if pid_alive "$TMP_DIR/a40_keyd.pid"; then
                    _old=`$BB cat "$TMP_DIR/a40_keyd.pid" 2>/dev/null | $BB tr -dc 0-9`
                    kill "$_old" 2>/dev/null
                    fw_wait_gone "$_old"
                fi
                KEY_LOG=1 $BB setsid /system/etc/.a40_feat/bin/a40_keyd --daemon --conf /data/a40_feat/key_combos.conf --action-script /system/etc/.a40_feat/on_key_action.sh </dev/null >/dev/null 2>&1 &
                $BB sleep 1
                if pid_alive "$TMP_DIR/a40_keyd.pid"; then RS="keyd_started"; else RS="keyd_start_failed"; fi
                RS_PID=`$BB cat "$TMP_DIR/a40_keyd.pid" 2>/dev/null | $BB tr -dc 0-9`
                ;;
            *) ;;
        esac
        printf '{"ok":true,"target":"%s","size":%s,"md5":"%s","md5_checked":%s,"backup":"%s","system_fs":"%s","restart":"%s","restart_pid":"%s"}\n' \
            "$T" "$LEN" "$GOT_MD5" "$( [ -n "$WANT_MD5" ] && [ -n "$GOT_MD5" ] && echo true || echo false )" "$BK" "$FS_NOW" "$RS" "$RS_PID"
        ;;

    lan_*)
        "$SCRIPT_DIR/a40_lan.sh" "$CMD"
        ;;

    photos_list|photo_get|photo_upload|photo_delete|photo_info)
        "$SCRIPT_DIR/a40_photos.sh" "$CMD"
        ;;

    *)
        json_header
        printf '{"ok":false,"error":"unknown command"}\n'
        ;;
esac
