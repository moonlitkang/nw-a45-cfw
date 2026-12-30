#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""NW-A45 音乐传输 / 串流播放 一站式 CLI（无第三方依赖，stdlib only）。

设备：Sony Walkman NW-A45（CFW，WiFi :8080，CGI /cgi-bin/api.sh，root）
电脑桥：a45_bridge.py（:8765，把电脑曲库 ffmpeg 解码成 PCM 推给播放器 aplay）

用法（示例）：
    python a45_music.py find                     # 找设备（IP 会漂移）
    python a45_music.py status                   # 设备串流状态 + 面板 + 电脑桥
    python a45_music.py songs 关键词 [--limit N]  # 在电脑曲库搜歌
    python a45_music.py play <歌曲id>            # 播放（id 来自 songs / 控制台）
    python a45_music.py play --q 关键词          # 搜歌并播放第一条
    python a45_music.py pause | resume | stop
    python a45_music.py seek <秒>
    python a45_music.py vol <1..120>
    python a45_music.py verify                   # 以「播放器真有输出」为准（pcm RUNNING + hw_ptr 前进）
    python a45_music.py upload <本地文件> [设备目录]  # 拷歌进设备 /contents/MUSIC（默认）
    python a45_music.py local                    # 设备本地曲库统计
    python a45_music.py bridge                   # 电脑桥是否在线 / 怎么起

环境变量：A45_HOST=设备IP  A45_BRIDGE=http://PC:8765  A45_PC=<电脑IP>
所有 HTTP 都绕过系统代理（本机 127.0.0.1:1081 会让局域网/本地请求误判失败）。
"""
import json
import os
import re
import socket
import sys
import time
import urllib.parse
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
HOST_FILE = os.path.join(HERE, ".last_host")
DEV_PORT = 8080
BRIDGE_PORT = 8765
SUBNET = "192.168.101."
OP = urllib.request.build_opener(urllib.request.ProxyHandler({}))


# ---------------------------------------------------------------- basics
def die(msg, code=1):
    print("ERROR:", msg)
    sys.exit(code)


def http_get(url, timeout=8.0, binary=False):
    try:
        r = OP.open(url, timeout=timeout)
        data = r.read()
        return data if binary else data.decode("utf-8", "replace")
    except Exception as e:
        return None if not binary else b""


def get_json(url, timeout=8.0):
    txt = http_get(url, timeout)
    if not txt:
        return None
    try:
        return json.loads(txt)
    except Exception:
        return {"ok": False, "raw": txt[:300]}


def local_ip_towards(ip):
    """本机朝该 IP 发包时用的源地址（= 局域网 IP）。"""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((ip, 80))
        return s.getsockname()[0]
    except Exception:
        return "127.0.0.1"
    finally:
        s.close()


# ---------------------------------------------------------------- device host
def discover(verbose=False):
    import concurrent.futures as cf

    def probe(i):
        ip = SUBNET + str(i)
        try:
            r = OP.open("http://%s:%d/cgi-bin/api.sh?cmd=panel_status" % (ip, DEV_PORT), timeout=1.5).read()
            if b'"ok":true' in r:
                return ip
        except Exception:
            return None

    with cf.ThreadPoolExecutor(max_workers=48) as ex:
        for r in ex.map(probe, range(2, 255)):
            if r:
                try:
                    open(HOST_FILE, "w").write(r)
                except Exception:
                    pass
                return r
    return None


def device_host(force_scan=False):
    h = os.environ.get("A45_HOST", "").strip()
    if h:
        return h
    if not force_scan and os.path.exists(HOST_FILE):
        h = open(HOST_FILE).read().strip()
        if h:
            # 快速探活，死了就重扫（IP 随随机 MAC 漂移）
            if get_json("http://%s:%d/cgi-bin/api.sh?cmd=panel_status" % (h, DEV_PORT), timeout=3):
                return h
    h = discover()
    if not h:
        die("设备不在线：扫 %s2-254:%d 无响应（WiFi 没连上 / 关机 / 休眠？）" % (SUBNET, DEV_PORT))
    return h


def api(qs, timeout=15.0, host=None):
    h = host or device_host()
    url = "http://%s:%d/cgi-bin/api.sh?%s" % (h, DEV_PORT, qs)
    d = get_json(url, timeout)
    if d is None:
        die("设备无响应: " + url)
    return d


# ---------------------------------------------------------------- bridge
def bridge_url(host=None):
    u = os.environ.get("A45_BRIDGE", "").strip()
    if u:
        return u.rstrip("/")
    pc = os.environ.get("A45_PC", "").strip()
    if not pc:
        try:
            pc = local_ip_towards(host or device_host())
        except SystemExit:
            # 设备暂时离线也能先查电脑桥：朝网关取本机局域网 IP
            pc = local_ip_towards(SUBNET + "1")
    return "http://%s:%d" % (pc, BRIDGE_PORT)


def bridge_ping(host=None):
    u = bridge_url(host)
    d = get_json(u + "/api/ping", timeout=4)
    if d and d.get("ok"):
        return u, d
    return None, None


# ---------------------------------------------------------------- output
def show(d, keys=None):
    if keys:
        d = {k: d.get(k) for k in keys}
    print(json.dumps(d, ensure_ascii=False))


def lan_status():
    return api("cmd=lan_status")


# ---------------------------------------------------------------- commands
def cmd_find():
    h = device_host(force_scan=True)
    st = get_json("http://%s:%d/cgi-bin/api.sh?cmd=panel_status" % (h, DEV_PORT), timeout=4) or {}
    pc = local_ip_towards(h)
    bu, bp = bridge_ping(h)
    print("device : %s  panel=%s" % (h, st.get("state", "?")))
    print("pc     : %s  bridge=%s" % (pc, ("%s (%s, songs=%s)" % (bu, bp.get("name"), bp.get("songs"))) if bu else "OFFLINE"))
    print("device cmd: python %s status" % os.path.abspath(__file__))


def cmd_status():
    h = device_host()
    ls = lan_status()
    ps = api("cmd=panel_status", host=h)
    bu, bp = bridge_ping(h)
    print("device : %s  panel=%s" % (h, ps.get("state", "?")))
    print("stream : state=%(state)s playing=%(playing)s id=%(id)s title=%(title)s artist=%(artist)s dur=%(dur)s pos=%(pos)s vol=%(vol)s srv=%(srv)s" % ls)
    print("bridge : %s" % (("%s  %s  songs=%s" % (bu, bp.get("name"), bp.get("songs"))) if bu else "OFFLINE"))


def cmd_songs(args):
    limit = 20
    q = []
    i = 0
    while i < len(args):
        if args[i] in ("--limit", "-n") and i + 1 < len(args):
            limit = int(args[i + 1])
            i += 2
            continue
        q.append(args[i])
        i += 1
    bu, bp = bridge_ping()
    if not bu:
        die("电脑桥不在线（%s）。先跑: python %s bridge" % (bridge_url(), os.path.abspath(__file__)))
    url = bu + "/api/songs?q=%s&limit=%d" % (urllib.parse.quote(" ".join(q)), limit)
    d = get_json(url, timeout=20) or {}
    songs = d.get("songs", [])
    print("total=%s shown=%d" % (d.get("total"), len(songs)))
    for s in songs:
        print("%s  %-34s %-22s %4ss  %s" % (s.get("id"), (s.get("title") or "")[:34], (s.get("artist") or "")[:22], int(s.get("dur") or 0), s.get("ext", "")))


def cmd_play(args):
    q = None
    sid = None
    title = artist = None
    dur = 0
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--q" and i + 1 < len(args):
            q = args[i + 1]
            i += 2
            continue
        if a == "--id" and i + 1 < len(args):
            sid = args[i + 1]
            i += 2
            continue
        if a == "--title" and i + 1 < len(args):
            title = args[i + 1]
            i += 2
            continue
        if a == "--artist" and i + 1 < len(args):
            artist = args[i + 1]
            i += 2
            continue
        if q is None and sid is None:
            if re.fullmatch(r"[0-9a-f]{8,16}", a):
                sid = a
            else:
                q = a
        i += 1

    bu, bp = bridge_ping()
    if not bu:
        die("电脑桥不在线（%s）。先跑: python %s bridge" % (bridge_url(), os.path.abspath(__file__)))
    if sid is None:
        d = get_json(bu + "/api/songs?q=%s&limit=5" % urllib.parse.quote(q or ""), timeout=20) or {}
        songs = d.get("songs", [])
        if not songs:
            die("电脑曲库里找不到: %r" % q)
        s = songs[0]
        sid, title, artist, dur = s["id"], s.get("title", ""), s.get("artist", ""), int(s.get("dur") or 0)
        if len(songs) > 1:
            print("命中 %d 条，播放第一条: %s - %s (%ss)" % (len(songs), sid, title, dur))
    # 只给 id 时元数据留空（桥没有按 id 查单曲的接口，标题/艺人只影响面板显示，不影响出声）
    qs = urllib.parse.urlencode({"cmd": "lan_play", "srv": bu, "id": sid, "title": title or "", "artist": artist or "", "dur": dur or 0})
    t0 = time.time()
    d = api(qs, timeout=25)
    print("play %.0fms" % ((time.time() - t0) * 1000), json.dumps(d, ensure_ascii=False))


def cmd_simple(cmd, extra=None):
    qs = "cmd=" + cmd + (("&" + extra) if extra else "")
    t0 = time.time()
    d = api(qs, timeout=25)
    print("%s %.0fms" % (cmd, (time.time() - t0) * 1000), json.dumps(d, ensure_ascii=False))


def cmd_verify():
    """以播放器真有输出为准：ALSA pcm1p RUNNING + hw_ptr 前进 + aplay 进程在。"""
    h = device_host()
    ls = lan_status()
    dbg = api("cmd=lan_debug", host=h)
    print("state=%s playing=%s pos=%s/%s" % (ls.get("state"), ls.get("playing"), ls.get("pos"), ls.get("dur")))
    if isinstance(dbg, dict):
        print("lan_debug:", json.dumps(dbg, ensure_ascii=False)[:200])
    else:
        print("lan_debug raw:", str(dbg)[:200])
    # 设备端脚本（走 lan_cache 注入，依赖同目录兄弟技能 nw-a45-remote-ops 的 remote_exec.py）
    rx = os.path.join(HERE, "..", "..", "nw-a45-remote-ops", "scripts", "remote_exec.py")
    rx = os.path.abspath(rx)
    if not os.path.exists(rx):
        print("(未找到 remote_exec.py，跳过 pcm 深度检查；lan_debug 已给出 aplay/wget 进程)")
        return
    sys.path.insert(0, os.path.dirname(rx))
    try:
        import remote_exec  # noqa
        script = (
            "BB=/xbin/busybox\n"
            "S=/proc/asound/card0/pcm1p/sub0/status\n"
            "echo \"pcm_status: $($BB cat $S 2>/dev/null | $BB head -n 3 | $BB tr '\\n' ' ')\"\n"
            "$BB cat $S 2>/dev/null | $BB grep -E '^(state|hw_ptr)'\n"
            "$BB usleep 1000000\n"
            "$BB cat $S 2>/dev/null | $BB grep -E '^(state|hw_ptr)'\n"
            "echo \"mixer10: $($BB cat /data/a40_lan/vol 2>/dev/null)\"\n"
        )
        out = remote_exec.run(script, timeout=20, host=h)
        print(out.strip())
    except Exception as e:
        print("verify 深度检查失败:", e)


def cmd_upload(args):
    if not args:
        die("用法: upload <本地文件> [设备目录=/contents/MUSIC]")
    local = args[0]
    d = args[1] if len(args) > 1 else "/contents/MUSIC"
    if not os.path.isfile(local):
        die("本地文件不存在: " + local)
    name = os.path.basename(local)
    if not re.fullmatch(r"[A-Za-z0-9._-]+", name):
        safe = re.sub(r"[^A-Za-z0-9._-]+", "_", name)
        print("文件名含非法字符，重命名为: %s" % safe)
        name = safe
    sz = os.path.getsize(local)
    if sz > 209715200:
        die("单文件上限 200MB（设备 fs_upload 限制），当前 %.1fMB" % (sz / 1048576.0))
    h = device_host()
    qs = urllib.parse.urlencode({"cmd": "fs_upload", "dir": d, "name": name})
    data = open(local, "rb").read()
    req = urllib.request.Request("http://%s:%d/cgi-bin/api.sh?%s" % (h, DEV_PORT, qs), data=data, method="POST")
    t0 = time.time()
    try:
        r = OP.open(req, timeout=300).read().decode("utf-8", "replace")
    except Exception as e:
        die("上传失败: %s" % e)
    print("upload %.1fs" % (time.time() - t0), r.strip())


def cmd_local():
    d = api("cmd=storage_stats", timeout=20)
    print(json.dumps(d, ensure_ascii=False)[:600])


def cmd_bridge():
    bu, bp = bridge_ping()
    if bu:
        print("bridge ONLINE %s  name=%s songs=%s photos=%s ver=%s" % (bu, bp.get("name"), bp.get("songs"), bp.get("photos"), bp.get("version")))
        return
    print("bridge OFFLINE at %s" % bridge_url())
    print("启动方法（本机）: 运行 G:/a45-flash/lan_bridge/start_bridge.bat，或计划任务 A45Bridge；")
    print("  或: python G:/a45-flash/lan_bridge/a45_bridge.py")
    print("启动后设备端点『自动发现』: python %s" % "a45_music.py -> cmd=lan_discover")


def main():
    a = sys.argv[1:]
    if not a or a[0] in ("-h", "--help", "help"):
        print(__doc__)
        return
    c = a[0]
    rest = a[1:]
    if c == "find":
        cmd_find()
    elif c == "status":
        cmd_status()
    elif c == "songs":
        cmd_songs(rest)
    elif c == "play":
        cmd_play(rest)
    elif c == "pause":
        cmd_simple("lan_pause")
    elif c == "resume":
        cmd_simple("lan_resume")
    elif c == "stop":
        cmd_simple("lan_stop")
    elif c == "seek":
        if not rest:
            die("用法: seek <秒>")
        cmd_simple("lan_seek", "pos=" + rest[0])
    elif c == "vol":
        if not rest:
            die("用法: vol <1..120>")
        cmd_simple("lan_volume", "val=" + rest[0])
    elif c == "verify":
        cmd_verify()
    elif c == "upload":
        cmd_upload(rest)
    elif c == "local":
        cmd_local()
    elif c == "bridge":
        cmd_bridge()
    elif c == "discover":
        cmd_simple("lan_discover")
    elif c == "servers":
        print(json.dumps(api("cmd=lan_servers"), ensure_ascii=False))
    else:
        print(__doc__)


if __name__ == "__main__":
    main()
