#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""NW-A45 one-shot remote deployment over WiFi:8080 without ADB/USB.

Waits for device to come online, then via lan_cache injection (root):
  probe -> upload (fs_upload to /tmp) -> backup -> install -> restart keyd -> verify (fw_ping/fw_list + panel).

Usage:
  python remote_deploy.py deploy [wait_secs]   # default wait 7200s; log -> remote_deploy.log
  python remote_deploy.py probe
  python remote_deploy.py verify

Env overrides for local sources: A45_SRC_<KEY> (KEY upper: KEYD, PANEL, API, WIFI, WIFI_BOOT).
Host: A45_HOST, .last_host, else subnet scan.
"""
import hashlib
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import remote_exec as rx  # noqa: E402

LOG = os.path.join(HERE, 'remote_deploy.log')

DEFAULT_SRC = {
    'a40_keyd': r'G:/a45-flash/panel/deploy/a40_keyd',
    'a40_panel': r'G:/a45-flash/panel/a40_panel',
    'api_new.sh': r'G:/a45-flash/web_backup_20261229/new/api.sh',
    'a40_wifi_new.sh': r'G:/a45-flash/wifi_cfw_backup/a40_wifi_fixed.sh',
    'wifi_boot_new.sh': r'G:/a45-flash/wifi_cfw_backup/wifi_boot_cfw_fixed.sh',
}
ENV_KEY = {
    'a40_keyd': 'A45_SRC_KEYD',
    'a40_panel': 'A45_SRC_PANEL',
    'api_new.sh': 'A45_SRC_API',
    'a40_wifi_new.sh': 'A45_SRC_WIFI',
    'wifi_boot_new.sh': 'A45_SRC_WIFI_BOOT',
}


def log(msg):
    line = f'[{time.strftime("%H:%M:%S")}] {msg}'
    print(line, flush=True)
    with open(LOG, 'a', encoding='utf-8') as f:
        f.write(line + '\n')


def wait_online(max_secs):
    t0 = time.time()
    while time.time() - t0 < max_secs:
        h = rx.discover()
        if h:
            return h
        time.sleep(4)
    return None


PROBE = r'''
BB=/xbin/busybox
echo '--- date'; date
echo '--- mounts'; grep -E ' /system | /tmp | /data | /contents ' /proc/mounts
echo '--- df'; $BB df -k /tmp /data /system /contents 2>&1
echo '--- ps'; ps | grep -E 'a40_keyd|a40_panel|httpd' | grep -v grep
echo '--- pidfiles'; ls -la /tmp/a40_keyd.pid /tmp/a40_panel.pid 2>&1; echo keydpid=$($BB cat /tmp/a40_keyd.pid 2>/dev/null); echo panelpid=$($BB cat /tmp/a40_panel.pid 2>/dev/null)
echo '--- md5'; $BB md5sum /system/etc/.a40_feat/bin/a40_keyd /system/etc/.a40_feat/bin/a40_panel /system/etc/cfw_web/api.sh /system/etc/cfw_web/www/cgi-bin/api.sh /system/etc/cfw_wifi/a40_wifi.sh /system/etc/cfw_wifi/wifi_boot_cfw.sh 2>&1
echo '--- sbin'; ls -la /sbin/busybox /xbin/busybox 2>&1
echo '--- keyd log'; tail -6 /tmp/a40_keyd.log 2>&1
echo '--- panel log'; tail -8 /tmp/a40_panel.log 2>&1
'''

DEPLOY_TMPL = r'''
BB=/xbin/busybox
TMPD=__TMPD__
echo "=== deploy start $(date) ==="
echo "--- uploaded md5"
$BB md5sum $TMPD/a40_keyd $TMPD/a40_panel $TMPD/api_new.sh $TMPD/a40_wifi_new.sh $TMPD/wifi_boot_new.sh
$BB mount -o rw,remount /system 2>&1 || /system/bin/mount -o rw,remount /system 2>&1
if $BB grep -E ' /system ' /proc/mounts | $BB grep -q 'rw'; then echo "SYSTEM_RW=1"; else echo "SYSTEM_RW=0"; exit 1; fi
TS=$($BB date +%Y%m%d_%H%M%S)
BK=/data/a40_fw/backups
$BB mkdir -p $BK
bk() { if [ -f "$1" ]; then $BB cp -f "$1" "$BK/$2.${TS}.bak" && echo "backup $2 -> $BK/$2.${TS}.bak" || echo "BACKUP FAIL $2"; fi; }
bk /system/etc/.a40_feat/bin/a40_keyd keyd
bk /system/etc/.a40_feat/bin/a40_panel panel
bk /system/etc/cfw_web/api.sh api
bk /system/etc/cfw_wifi/a40_wifi.sh wifi
bk /system/etc/cfw_wifi/wifi_boot_cfw.sh wifi_boot
inst() { $BB cp -f "$1" "$2.new" && $BB chmod $3 "$2.new" && $BB mv -f "$2.new" "$2" && echo "installed $2 $($BB md5sum "$2" | $BB cut -d' ' -f1)" || echo "INSTALL_FAIL $2"; }
inst $TMPD/a40_keyd /system/etc/.a40_feat/bin/a40_keyd 755
inst $TMPD/a40_panel /system/etc/.a40_feat/bin/a40_panel 755
inst $TMPD/api_new.sh /system/etc/cfw_web/api.sh 755
inst $TMPD/api_new.sh /system/etc/cfw_web/www/cgi-bin/api.sh 755
inst $TMPD/a40_wifi_new.sh /system/etc/cfw_wifi/a40_wifi.sh 755
inst $TMPD/wifi_boot_new.sh /system/etc/cfw_wifi/wifi_boot_cfw.sh 755
$BB sync
echo "--- syntax check"
$BB sh -n /system/etc/cfw_web/api.sh && echo api_syntax_ok || echo API_SYNTAX_FAIL
$BB sh -n /system/etc/cfw_wifi/a40_wifi.sh && echo wifi_syntax_ok || echo WIFI_SYNTAX_FAIL
$BB sh -n /system/etc/cfw_wifi/wifi_boot_cfw.sh && echo wboot_syntax_ok || echo WBOOT_SYNTAX_FAIL
echo "--- restart keyd"
if [ -f /tmp/a40_keyd.pid ]; then kill $($BB cat /tmp/a40_keyd.pid) 2>/dev/null; sleep 1; fi
$BB pkill -f a40_keyd 2>/dev/null
sleep 1
KEY_LOG=1 $BB setsid /system/etc/.a40_feat/bin/a40_keyd --daemon --conf /data/a40_feat/key_combos.conf --action-script /system/etc/.a40_feat/on_key_action.sh </dev/null >/dev/null 2>&1 &
sleep 2
echo "--- keyd procs:"; ps | grep a40_keyd | grep -v grep
echo "keydpid=$($BB cat /tmp/a40_keyd.pid 2>/dev/null)"
echo "--- keyd md5: $($BB md5sum /system/etc/.a40_feat/bin/a40_keyd | $BB cut -d' ' -f1)"
echo "=== deploy done ==="
'''


def do_deploy():
    log('=== PROBE ===\n' + rx.run(PROBE, timeout=60))
    # choose upload dir by /tmp free KB (need ~24MB)
    tmp_ok = True
    try:
        st = rx.get('cmd=storage_stats').decode('utf-8', 'replace')
        import json as _j
        free = _j.loads(st).get('fs', {}).get('tmp', {}).get('free', 0)
        tmp_ok = free >= 24 * 1024 * 1024
    except Exception:
        pass
    tmpd = '/tmp' if tmp_ok else '/contents/MUSIC'
    log(f'using upload dir {tmpd}')
    for name, default in DEFAULT_SRC.items():
        local = os.environ.get(ENV_KEY[name], default)
        if not os.path.isfile(local):
            log(f'MISSING LOCAL {local}')
            return False
        md5 = hashlib.md5(open(local, 'rb').read()).hexdigest()
        t0 = time.time()
        r = rx.upload(local, tmpd, 'up_' + name)
        log(f'upload {name} ({os.path.getsize(local)}B md5={md5}) -> {r.strip()} [{time.time()-t0:.1f}s]')
        if '"ok":true' not in r:
            log(f'UPLOAD FAILED {name}: {r}')
            return False
    # 上传名统一加 up_ 前缀，避免与设备 /tmp/a40_panel 等目录同名
    out = rx.run(DEPLOY_TMPL.replace('__TMPD__', tmpd).replace('$TMPD/', '$TMPD/up_'), timeout=120)
    log('=== DEPLOY ===\n' + out)
    ok = ('SYSTEM_RW=1' in out) and ('INSTALL_FAIL' not in out) and ('api_syntax_ok' in out) and ('deploy done' in out)
    log('DEPLOY OK' if ok else 'DEPLOY HAD FAILURES')
    return ok


def do_verify():
    def g(qs):
        return rx.get(qs).decode('utf-8', 'replace').strip()
    log('fw_ping -> ' + g('cmd=fw_ping'))
    log('fw_list -> ' + g('cmd=fw_list')[:400])
    st = g('cmd=panel_status')
    log('panel_status before -> ' + st)
    if '"closed"' in st:
        log('panel_toggle -> ' + g('cmd=panel_toggle'))
    time.sleep(6)
    log('panel_status after -> ' + g('cmd=panel_status'))
    v = r'''
BB=/xbin/busybox
echo '--- panel log tail'; tail -25 /tmp/a40_panel.log 2>&1
echo '--- keyd log tail'; tail -8 /tmp/a40_keyd.log 2>&1
echo '--- key events tail'; tail -8 /tmp/a40_key_events.log 2>&1
echo '--- ps'; ps | grep -E 'a40_keyd|a40_panel' | grep -v grep
'''
    log('=== VERIFY ===\n' + rx.run(v, timeout=40))


if __name__ == '__main__':
    mode = sys.argv[1] if len(sys.argv) > 1 else 'deploy'
    if mode == 'deploy':
        wait = int(sys.argv[2]) if len(sys.argv) > 2 else 7200
        log(f'=== remote_deploy deploy: waiting for device (max {wait}s) ===')
        h = wait_online(wait)
        if not h:
            log('device never came online')
            sys.exit(2)
        log(f'online at {h}')
        if do_deploy():
            do_verify()
    elif mode == 'probe':
        log(rx.run(PROBE, timeout=60))
    elif mode == 'verify':
        do_verify()
    else:
        print(__doc__)
