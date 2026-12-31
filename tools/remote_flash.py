# -*- coding: utf-8 -*-
"""Remote flash tool for NW-A45 (over WiFi :8080, no USB needed) — 2026-12-29

Device side: /system/etc/cfw_web/api.sh 的 fw_ping / fw_list / fw_put 命令
(装在 cgi-bin/api.sh, 由 busybox httpd 在 8080 端口执行, 需插过一次 ADB 才装得上).

Usage:
    python remote_flash.py discover                 # 扫 192.168.101.x:8080 找设备
    python remote_flash.py status [--host IP]       # 面板开关状态
    python remote_flash.py list   [--host IP]       # 设备支持的刷写目标 + 当前大小/md5
    python remote_flash.py push <target> [file] [--restart panel|keyd] [--host IP]
    python remote_flash.py panel on|off|toggle|status [--host IP]
    python remote_flash.py deploy [--restart panel] # 一键推 panel + api (最新构建)

Targets (默认本地文件):
    panel     G:/a45-flash/panel/a40_panel
    keyd      G:/a45-flash/panel/deploy/a40_keyd
    api       G:/a45-flash/web_backup_20261229/new/api.sh
    lan       G:/a45-flash/web_backup_20261229/new/a40_lan.sh
    tools     G:/a45-flash/web_backup_20261229/new/a40_tools.sh
    photos    G:/a45-flash/web_backup_20261229/new/a40_photos.sh
    start_web G:/a45-flash/web_backup_20261229/new/start_web.sh
    index     G:/a45-flash/web_backup_20261229/new/index.html
    on_key    G:/a45-flash/panel/deploy/on_key_action.sh
    wifi      G:/a45-flash/wifi_cfw_backup/a40_wifi_fixed.sh  (已修 insmod 路径)
    wifi_boot G:/a45-flash/wifi_cfw_backup/wifi_boot_cfw.sh
"""
import hashlib
import json
import os
import socket
import sys
import time
import urllib.parse
import urllib.request
from concurrent.futures import ThreadPoolExecutor

OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))
SUBNET_PREFIX = "192.168.101."
PORT = 8080
LAST_HOST_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), ".last_host")

LOCAL_FILES = {
    "panel": r"G:/a45-flash/panel/a40_panel",
    "keyd": r"G:/a45-flash/panel/deploy/a40_keyd",
    "api": r"G:/a45-flash/web_backup_20261229/new/api.sh",
    "lan": r"G:/a45-flash/web_backup_20261229/new/a40_lan.sh",
    "tools": r"G:/a45-flash/web_backup_20261229/new/a40_tools.sh",
    "photos": r"G:/a45-flash/web_backup_20261229/new/a40_photos.sh",
    "start_web": r"G:/a45-flash/web_backup_20261229/new/start_web.sh",
    "index": r"G:/a45-flash/web_backup_20261229/new/index.html",
    "on_key": r"G:/a45-flash/panel/deploy/on_key_action.sh",
    "guard": r"G:/a45-flash/web_backup_20261229/new/a40_keyd_guard.sh",
    "uiguard": r"G:/a45-flash/web_backup_20261229/new/a40_ui_guard.sh",
    "wifi": r"G:/a45-flash/wifi_cfw_backup/a40_wifi_fixed.sh",
    "wifi_boot": r"G:/a45-flash/wifi_cfw_backup/wifi_boot_cfw_fixed.sh",
}


def http_get(host, qs, timeout=8.0):
    url = "http://%s:%d/cgi-bin/api.sh?%s" % (host, PORT, qs)
    with OPENER.open(url, timeout=timeout) as r:
        return r.read().decode("utf-8", "replace")


def http_get_json(host, qs, timeout=8.0):
    txt = http_get(host, qs, timeout).strip()
    try:
        return json.loads(txt)
    except Exception:
        return {"ok": False, "raw": txt[:300]}


def probe(ip, timeout=1.0):
    try:
        s = socket.create_connection((ip, PORT), timeout=timeout)
        s.close()
    except Exception:
        return None
    for qs in ("cmd=fw_ping", "cmd=panel_status"):
        try:
            r = http_get_json(ip, qs, 4.0)
            if r.get("ok"):
                return ip, r
        except Exception:
            pass
    return None


def discover(attempts=2):
    """Scan 192.168.101.1-254:8080, return (ip, info) of the Walkman."""
    ips = [SUBNET_PREFIX + str(i) for i in range(1, 255)]
    found = []
    for _ in range(attempts):
        found = []
        with ThreadPoolExecutor(max_workers=48) as ex:
            for r in ex.map(probe, ips):
                if r:
                    found.append(r)
        if found:
            break
    if not found:
        return None
    found.sort(key=lambda x: x[0])
    ip, info = found[0]
    try:
        with open(LAST_HOST_FILE, "w", encoding="utf-8") as f:
            f.write(ip)
    except Exception:
        pass
    return ip, info


def resolve_host(arg_host):
    if arg_host:
        return arg_host
    try:
        with open(LAST_HOST_FILE, "r", encoding="utf-8") as f:
            h = f.read().strip()
        if h and probe(h, 1.5):
            return h
    except Exception:
        pass
    r = discover()
    if not r:
        raise SystemExit("设备未找到: 确认设备 WiFi 在线且 8080 可达 (或用 --host 指定 IP)")
    return r[0]


def cmd_push(host, target, path, restart=None):
    if path is None:
        path = LOCAL_FILES.get(target)
    if not path or not os.path.isfile(path):
        raise SystemExit("找不到本地文件: target=%s file=%s" % (target, path))
    data = open(path, "rb").read()
    md5 = hashlib.md5(data).hexdigest()
    qs = "cmd=fw_put&target=%s&md5=%s" % (urllib.parse.quote(target), md5)
    if restart:
        qs += "&restart=" + urllib.parse.quote(restart)
    url = "http://%s:%d/cgi-bin/api.sh?%s" % (host, PORT, qs)
    req = urllib.request.Request(url, data=data, method="POST",
                                 headers={"Content-Type": "application/octet-stream",
                                          "Content-Length": str(len(data))})
    t0 = time.time()
    try:
        with OPENER.open(req, timeout=180) as r:
            body = r.read().decode("utf-8", "replace")
    except Exception as e:
        return {"ok": False, "error": "HTTP failed: %s %s" % (type(e).__name__, e)}
    print("  uploaded %s (%d bytes, md5 %s) in %.1fs" % (target, len(data), md5, time.time() - t0))
    try:
        return json.loads(body.strip())
    except Exception:
        return {"ok": False, "raw": body[:500]}


def main():
    args = sys.argv[1:]
    opt_host = None
    opt_restart = None
    pos = []
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--host" and i + 1 < len(args):
            opt_host = args[i + 1]; i += 2
        elif a == "--restart" and i + 1 < len(args):
            opt_restart = args[i + 1]; i += 2
        else:
            pos.append(a); i += 1
    if not pos:
        print(__doc__)
        return 1
    cmd = pos[0]

    if cmd == "discover":
        r = discover()
        if not r:
            print("未找到设备 (扫 %s*:8080)" % SUBNET_PREFIX)
            return 2
        print("找到设备: %s  %s" % (r[0], json.dumps(r[1], ensure_ascii=False)))
        return 0

    if cmd == "push":
        if len(pos) < 2:
            print("用法: push <target> [file] [--restart panel|keyd]")
            return 1
        target = pos[1]
        local = pos[2] if len(pos) >= 3 else None
        host = resolve_host(opt_host)
        print("host=%s target=%s file=%s" % (host, target, local or LOCAL_FILES.get(target)))
        res = cmd_push(host, target, local, opt_restart)
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0 if res.get("ok") else 2

    if cmd == "deploy":
        host = resolve_host(opt_host)
        print("host=%s  先推 api.sh 新端点, 再推 panel" % host)
        # api first is harmless (new endpoints only), then panel
        for tgt in ("api", "panel"):
            res = cmd_push(host, tgt, None, opt_restart if tgt == "panel" else None)
            print("%s -> %s" % (tgt, json.dumps(res, ensure_ascii=False)))
            if not res.get("ok"):
                return 2
        return 0

    host = resolve_host(opt_host)
    if cmd == "status":
        print(json.dumps(http_get_json(host, "cmd=panel_status"), ensure_ascii=False))
        return 0
    if cmd == "list":
        print(json.dumps(http_get_json(host, "cmd=fw_list"), ensure_ascii=False, indent=2))
        return 0
    if cmd == "panel":
        act = pos[1] if len(pos) > 1 else "toggle"
        qs = {"on": "cmd=panel_open", "off": "cmd=panel_close", "toggle": "cmd=panel_toggle",
              "status": "cmd=panel_status"}.get(act, "cmd=panel_" + act)
        print(json.dumps(http_get_json(host, qs, 25.0), ensure_ascii=False))
        return 0
    print("未知命令:", cmd)
    return 1


if __name__ == "__main__":
    sys.exit(main())
