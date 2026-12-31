#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""NW-A45 远程执行助手（纯 WiFi HTTP :8080，无需 USB/ADB）。

v3 (2026-12-31):
- 自动发现设备 IP（IP 漂移自动重发现；环境变量 A45_HOST 指定设备，A45_SUBNET 指定网段，默认 192.168.101.）
- srv 注入的假地址改用 http://127.0.0.1:9（立即 TCP 拒绝，不再每次白等 ~20 秒假域名 DNS 超时）
- run() 用非空 done 标记文件 + fs_download 轮询，完成即清理临时文件
- 所有请求 ProxyHandler({}) 绕开本机代理

用法：
    python remote_exec.py run [timeout] < script.sh
    python remote_exec.py upload <local> [dir] [name]
    python remote_exec.py inject "<shell command>"
    python remote_exec.py get "<query string>"
    python remote_exec.py find
"""
import os, socket, sys, time, urllib.parse, urllib.request
from concurrent.futures import ThreadPoolExecutor

PORT = 8080
HERE = os.path.dirname(os.path.abspath(__file__))
LAST_HOST_FILE = os.path.join(HERE, '.last_host')

_op = urllib.request.build_opener(urllib.request.ProxyHandler({}))
DEFAULT_HOST = os.environ.get('A45_HOST', '')
BASE = ('http://%s:%d/cgi-bin/api.sh' % (DEFAULT_HOST, PORT)) if DEFAULT_HOST else ''


def base_url():
    global BASE
    h = host()
    if not h:
        raise RuntimeError('NW-A45 未在 WiFi 上找到（可能处于休眠/不在同一局域网，按一下电源键可唤醒）')
    BASE = 'http://%s:%d/cgi-bin/api.sh' % (h, PORT)
    return BASE


def _probe_ip(ip, timeout=1.5):
    try:
        r = _op.open('http://%s:%d/cgi-bin/api.sh?cmd=keepawake_status' % (ip, PORT), timeout=timeout).read()
        return b'ok' in r
    except Exception:
        return False


def discover(sub=None):
    if sub is None:
        sub = os.environ.get('A45_SUBNET', '192.168.101.')
    def probe(i):
        ip = sub + str(i)
        s = socket.socket()
        s.settimeout(0.4)
        try:
            s.connect((ip, PORT))
        except Exception:
            return None
        finally:
            s.close()
        return ip if _probe_ip(ip, 2.0) else None
    with ThreadPoolExecutor(64) as ex:
        for r in ex.map(probe, range(1, 255)):
            if r:
                return r
    return None


def host(force=False):
    global DEFAULT_HOST
    if DEFAULT_HOST and not force and _probe_ip(DEFAULT_HOST, 1.5):
        return DEFAULT_HOST
    if not force and os.path.exists(LAST_HOST_FILE):
        try:
            h = open(LAST_HOST_FILE).read().strip()
            if h and _probe_ip(h, 1.2):
                DEFAULT_HOST = h
                return h
        except Exception:
            pass
    h = discover()
    if h:
        DEFAULT_HOST = h
        try:
            open(LAST_HOST_FILE, 'w').write(h)
        except Exception:
            pass
    return h


def get(qs, timeout=20):
    return _op.open(base_url() + '?' + qs, timeout=timeout).read()


def upload(local, d='/tmp', name=None, timeout=300):
    name = name or os.path.basename(local)
    data = open(local, 'rb').read()
    qs = urllib.parse.urlencode({'cmd': 'fs_upload', 'dir': d, 'name': name})
    req = urllib.request.Request(base_url() + '?' + qs, data=data, method='POST')
    r = _op.open(req, timeout=timeout).read().decode('utf-8', 'replace')
    if '"ok":true' not in r.replace(' ', ''):
        raise RuntimeError('fs_upload failed: ' + r[:200])
    return r


def inject(cmd):
    srv = "http://127.0.0.1:9' ; " + cmd + " ; '"
    qs = urllib.parse.urlencode({'cmd': 'lan_cache', 'srv': srv, 'id': 'ab', 'title': 't', 'artist': 'a', 'ext': 'mp3'})
    return get(qs, timeout=15).decode('utf-8', 'replace')


def run(script_text, timeout=60, name=None):
    """上传 shell 脚本到 /tmp 执行并回读 stdout+stderr，完成后清理临时文件。"""
    tag = 'rx%d' % (int(time.time() * 1000) % 10000000)
    name = name or (tag + '.sh')
    out = '/tmp/%s.out' % tag
    done = '/tmp/.done_' + tag
    lp = os.path.join(HERE, '_rx_' + tag + '.sh')
    with open(lp, 'wb') as f:
        f.write(script_text.encode('utf-8'))
    try:
        upload(lp, '/tmp', name)
        inject('/xbin/busybox rm -f %s %s ; /xbin/busybox sh /tmp/%s > %s 2>&1 ; echo done > %s' % (out, done, name, out, done))
        t0 = time.time()
        while time.time() - t0 < timeout:
            try:
                if b'done' in get('cmd=fs_download&path=' + urllib.parse.quote(done), timeout=5):
                    break
            except Exception:
                pass
            time.sleep(0.25)
        body = get('cmd=fs_download&path=' + urllib.parse.quote(out), timeout=30)
        inject('/xbin/busybox rm -f %s %s /tmp/%s' % (out, done, name))
        return body.decode('utf-8', 'replace')
    finally:
        try:
            os.remove(lp)
        except Exception:
            pass


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == 'run':
        print(run(sys.stdin.read(), timeout=int(sys.argv[2]) if len(sys.argv) > 2 else 60))
    elif len(sys.argv) > 1 and sys.argv[1] == 'upload':
        print(upload(sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else '/tmp', sys.argv[4] if len(sys.argv) > 4 else None))
    elif len(sys.argv) > 1 and sys.argv[1] == 'inject':
        print(inject(sys.argv[2]))
    elif len(sys.argv) > 1 and sys.argv[1] == 'get':
        print(get(sys.argv[2]).decode('utf-8', 'replace'))
    elif len(sys.argv) > 1 and sys.argv[1] == 'find':
        h = discover()
        print(h or 'NOT FOUND')
        sys.exit(0 if h else 2)
    else:
        print('usage: remote_exec.py run [timeout] < script | upload <local> [dir] [name] | inject <cmd> | get <qs> | find')
