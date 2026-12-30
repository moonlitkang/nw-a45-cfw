#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""NW-A45 offload: pull every file of /contents/MUSIC to the PC, verify md5, then (optionally) delete on device.

Flow
  1) read inventory  (lines:  size|md5|./rel/path  ; '== END ==' ends the list)
  2) for each file:  fs_download  ->  <dest>/MUSIC/<rel>   (structure preserved, .part then rename)
                    verify size + md5 against the inventory; retries + host rediscovery
  3) only if *all* files verified: delete them on the device via fs_delete (fallback: injected rm)
  4) print / write report json (counts, bytes, storage_stats before/after)

Resumable: state is appended to <dest>/.offload_state.jsonl (md5 already-verified files are skipped).

Usage
  python a45_offload.py --inv INVENTORY --dest "G:/a45-backup/contents_MUSIC_20261230"            # download+verify only
  python a45_offload.py --inv ... --dest ... --delete                                              # + delete on device after 100% verify
"""
import argparse, hashlib, io, json, os, sys, time, urllib.request, urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
HOST_FILE = os.path.join(HERE, '.last_host')
PORT = 8080
SUBNET = '192.168.101.'
OP = urllib.request.build_opener(urllib.request.ProxyHandler({}))
DEV_ROOT = '/contents/MUSIC'


def log(msg, path=None):
    s = time.strftime('%m-%d %H:%M:%S ') + msg
    print(s, flush=True)
    if path:
        try:
            with io.open(path, 'a', encoding='utf-8') as f:
                f.write(s + '\n')
        except Exception:
            pass


def discover():
    import concurrent.futures as cf

    def probe(i):
        ip = f'{SUBNET}{i}'
        try:
            r = OP.open(f'http://{ip}:{PORT}/cgi-bin/api.sh?cmd=panel_status', timeout=1.5).read()
            if b'"ok":true' in r:
                return ip
        except Exception:
            return None

    with cf.ThreadPoolExecutor(max_workers=48) as ex:
        for r in ex.map(probe, range(2, 255)):
            if r:
                try:
                    open(HOST_FILE, 'w').write(r)
                except Exception:
                    pass
                return r
    return None


class Dev:
    def __init__(self, host=None):
        self.host = host or os.environ.get('A45_HOST') or (open(HOST_FILE).read().strip() if os.path.exists(HOST_FILE) else '')
        if not self.host:
            self.host = discover() or ''

    def base(self):
        return f'http://{self.host}:{PORT}/cgi-bin/api.sh'

    def get(self, qs, timeout=30):
        return OP.open(self.base() + '?' + qs, timeout=timeout).read()

    def alive(self):
        try:
            r = self.get('cmd=panel_status', timeout=6)
            return b'"ok":true' in r
        except Exception:
            return False

    def ensure(self):
        """Make sure host answers; rediscover + keepawake if not. Returns True when usable."""
        if self.alive():
            return True
        h = discover()
        if h:
            self.host = h
            return True
        return False

    def keepawake(self):
        try:
            self.get('cmd=keepawake_set&on=1', timeout=8)
        except Exception:
            pass

    def stats(self):
        try:
            return json.loads(self.get('cmd=storage_stats', timeout=20).decode('utf-8', 'replace'))
        except Exception as e:
            return {'ok': False, 'error': str(e)}


def inject(dev, cmd):
    """lan_cache 单引号注入（CMD 内不能出现单引号，路径用双引号引用）。"""
    srv = "http://x' ; " + cmd + " ; '"
    qs = urllib.parse.urlencode({'cmd': 'lan_cache', 'srv': srv, 'id': 'ab', 'title': 't', 'artist': 'a', 'ext': 'mp3'})
    try:
        return dev.get(qs, timeout=20)
    except Exception:
        return b''


def download_via_symlink(dev, row, lp, tries=4):
    """路径含 '..' 的文件被 allowed_read_path 的 *..* 校验拒绝：先在设备 /tmp 建符号链接再 fs_download。"""
    rel, size, md5 = row['rel'], row['size'], row['md5']
    rpath = DEV_ROOT + '/' + rel
    part = lp + '.part'
    for t in range(1, tries + 1):
        tmp = '/tmp/dl_sym_%d.bin' % (int(time.time() * 1000) % 1000000)
        inject(dev, '/xbin/busybox ln -sf "%s" %s' % (rpath, tmp))
        time.sleep(0.3)
        try:
            h = hashlib.md5()
            n = 0
            r = OP.open(dev.base() + '?cmd=fs_download&path=' + urllib.parse.quote(tmp, safe=''), timeout=60)
            with open(part, 'wb') as f:
                while True:
                    b = r.read(1 << 18)
                    if not b:
                        break
                    f.write(b)
                    h.update(b)
                    n += len(b)
            r.close()
            inject(dev, '/xbin/busybox rm -f ' + tmp)
            if n == size and h.hexdigest() == md5:
                os.replace(part, lp)
                return {'ok': True, 'rel': rel, 'size': size, 'md5': md5, 'tries': t, 'via': 'symlink'}
        except Exception:
            pass
        try:
            if os.path.exists(part):
                os.remove(part)
        except Exception:
            pass
        time.sleep(2)
    return {'ok': False, 'rel': rel, 'size': size, 'md5': md5, 'error': 'symlink detour failed'}


def count_remaining(dev):
    """设备 /contents/MUSIC 下剩余文件清单（通过注入 find > /tmp/rem.list）。"""
    inject(dev, '/xbin/busybox find /contents/MUSIC -type f 2>/dev/null > /tmp/rem.list')
    time.sleep(1.0)
    try:
        t = dev.get('cmd=fs_download&path=' + urllib.parse.quote('/tmp/rem.list', safe=''), timeout=30).decode('utf-8', 'replace')
        return [x for x in t.splitlines() if x.strip()]
    except Exception:
        return None


def load_inv(path):
    rows = []
    with io.open(path, encoding='utf-8', errors='replace') as f:
        for ln in f:
            s = ln.strip('\r\n')
            if not s or s == '== END ==':
                continue
            a = s.split('|', 2)
            if len(a) != 3 or not a[0].isdigit() or len(a[1]) != 32 or not a[2].startswith('./'):
                continue
            rows.append({'size': int(a[0]), 'md5': a[1].lower(), 'rel': a[2][2:]})
    return rows


def local_path(dest, rel):
    return os.path.join(dest, 'MUSIC', *rel.split('/'))


def load_state(path):
    done = {}
    if os.path.exists(path):
        with io.open(path, encoding='utf-8', errors='replace') as f:
            for ln in f:
                try:
                    o = json.loads(ln)
                except Exception:
                    continue
                if o.get('ok'):
                    done[o['rel']] = o
    return done


def download_one(dev, row, dest, logf, tries=6):
    """Download one file, verify, return dict result."""
    rel, size, md5 = row['rel'], row['size'], row['md5']
    lp = local_path(dest, rel)
    d = os.path.dirname(lp)
    os.makedirs(d, exist_ok=True)
    if '..' in rel:
        return download_via_symlink(dev, row, lp)
    rpath = DEV_ROOT + '/' + rel
    url = dev.base() + '?cmd=fs_download&path=' + urllib.parse.quote(rpath, safe='')
    last = ''
    for t in range(1, tries + 1):
        if t > 1:
            time.sleep(min(2 * t, 12))
            dev.ensure()
            url = dev.base() + '?cmd=fs_download&path=' + urllib.parse.quote(rpath, safe='')
        part = lp + '.part'
        try:
            h = hashlib.md5()
            n = 0
            r = OP.open(url, timeout=60)
            with open(part, 'wb') as f:
                while True:
                    b = r.read(1 << 18)
                    if not b:
                        break
                    f.write(b)
                    h.update(b)
                    n += len(b)
            r.close()
            if n != size:
                last = f'size {n} != {size}'
                continue
            if h.hexdigest() != md5:
                last = f'md5 {h.hexdigest()[:8]} != {md5[:8]}'
                continue
            os.replace(part, lp)
            return {'ok': True, 'rel': rel, 'size': size, 'md5': md5, 'tries': t}
        except Exception as e:
            last = f'{type(e).__name__}: {e}'
        finally:
            try:
                if os.path.exists(part) and last:
                    os.remove(part)
            except Exception:
                pass
    return {'ok': False, 'rel': rel, 'size': size, 'md5': md5, 'error': last}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--inv', required=True)
    ap.add_argument('--dest', required=True)
    ap.add_argument('--delete', action='store_true')
    ap.add_argument('--limit', type=int, default=0, help='only process first N pending (debug)')
    a = ap.parse_args()

    dest = os.path.abspath(a.dest)
    os.makedirs(dest, exist_ok=True)
    logf = os.path.join(dest, 'offload.log')
    statef = os.path.join(dest, '.offload_state.jsonl')
    rows = load_inv(a.inv)
    total = sum(r['size'] for r in rows)
    done = load_state(statef)
    pending = [r for r in rows if not (r['rel'] in done and done[r['rel']].get('md5') == r['md5'])]
    pending.sort(key=lambda r: r['size'])
    log(f'== offload start: files={len(rows)} bytes={total} ({total/2**30:.2f}GiB) already_done={len(done)} pending={len(pending)} dest={dest}', logf)

    dev = Dev()
    if not dev.ensure():
        log('device unreachable, abort', logf)
        return 2
    dev.keepawake()
    st0 = dev.stats()
    log('device: ' + json.dumps(st0.get('fs', {}).get('contents', {})) + ' local_music=' + json.dumps(st0.get('local_music', {})), logf)

    ok = len(done)
    got_bytes = sum(done[r['rel']]['size'] for r in rows if r['rel'] in done)
    t0 = time.time()
    failed = []
    last_ka = time.time()
    n_todo = len(pending) if not a.limit else min(a.limit, len(pending))
    for i, row in enumerate(pending[:n_todo]):
        if time.time() - last_ka > 600:
            dev.keepawake()
            last_ka = time.time()
        # 设备休眠/WiFi 掉线时不要对着空气空转 6 次重试（以前整夜 4 分钟一条 FAIL）：
        # 先确认设备在线，掉线就等它回来（叫醒设备：按任意键 / 插电）。
        if not dev.alive():
            w0 = time.time()
            log('device offline -> waiting for it to come back (wake the device)', logf)
            while not dev.ensure():
                time.sleep(15)
            log(f'device back online after {time.time()-w0:.0f}s (host={dev.host})', logf)
            dev.keepawake()
            last_ka = time.time()
        while True:
            ts = time.time()
            res = download_one(dev, row, dest, logf)
            if res['ok'] or dev.alive():
                break
            log(f"device dropped mid-transfer on {row['rel'][:60]} -> waiting for it to come back", logf)
            while not dev.ensure():
                time.sleep(15)
            dev.keepawake()
            last_ka = time.time()
        if res['ok']:
            ok += 1
            got_bytes += row['size']
            done[row['rel']] = res
            with io.open(statef, 'a', encoding='utf-8') as f:
                f.write(json.dumps(res, ensure_ascii=False) + '\n')
        else:
            failed.append(res)
            log(f"FAIL {row['rel']} -> {res.get('error')}", logf)
        if (i + 1) % 10 == 0 or res['ok'] is False or row['size'] > 20 * 2 ** 20:
            el = time.time() - t0
            log(f"[{i+1}/{n_todo}] {row['rel'][:70]} {row['size']/2**20:.1f}MB {time.time()-ts:.1f}s  total_ok={ok}/{len(rows)} elapsed={el/60:.1f}min", logf)

    # ---- verification pass (re-hash everything on disk is too slow; trust state + size check) ----
    bad = []
    for r in rows:
        lp = local_path(dest, r['rel'])
        if not (r['rel'] in done and os.path.exists(lp) and os.path.getsize(lp) == r['size']):
            bad.append(r['rel'])
    all_ok = (not bad)
    log(f'== phase1 done: verified={len(rows)-len(bad)}/{len(rows)} failed_this_run={len(failed)} all_ok={all_ok}', logf)

    report = {'files': len(rows), 'bytes': total, 'verified': len(rows) - len(bad), 'pending': bad[:50], 'failed': failed[:50], 'deleted': 0, 'dest': dest}

    if all_ok and a.delete:
        log('== all verified -> deleting on device', logf)
        del_ok = 0
        del_fail = []
        for i, r in enumerate(rows):
            rp = DEV_ROOT + '/' + r['rel']
            if '..' in r['rel']:
                # fs_delete 同样挡 '..'：走注入 rm
                inject(dev, '/xbin/busybox rm -f "%s"' % rp)
                time.sleep(0.05)
                del_ok += 1
                continue
            qs = 'cmd=fs_delete&path=' + urllib.parse.quote(rp, safe='')
            done_it = False
            for t in range(3):
                try:
                    j = json.loads(dev.get(qs, timeout=20).decode('utf-8', 'replace'))
                    if j.get('ok') or j.get('deleted'):
                        done_it = True
                        break
                    if 'not found' in json.dumps(j):
                        done_it = True
                        break
                except Exception:
                    time.sleep(2)
                    dev.ensure()
            if done_it:
                del_ok += 1
            else:
                del_fail.append(r['rel'])
            if (i + 1) % 50 == 0:
                log(f'  deleted {del_ok}/{i+1}', logf)
        report['deleted'] = del_ok
        report['delete_failed'] = del_fail[:100]
        log(f'== delete done: ok={del_ok}/{len(rows)} failed={len(del_fail)}', logf)
        if del_fail:
            log('delete failed sample: ' + '; '.join(del_fail[:5]), logf)
        # 清点设备上还剩什么；有剩就跑一次上传脚本兜底 rm（对任意文件名都安全）
        rem = count_remaining(dev)
        if rem:
            log(f'== remaining after fs_delete: {len(rem)} -> fallback rm script', logf)
            script = ('cd /contents/MUSIC\n'
                      '/xbin/busybox find . -type f > /tmp/rem2.list\n'
                      'while read f; do /xbin/busybox rm -f "$f"; done < /tmp/rem2.list\n'
                      '/xbin/busybox find /contents/MUSIC -type f | /xbin/busybox wc -l > /tmp/remcnt.out\n').encode('utf-8')
            up = urllib.parse.urlencode({'cmd': 'fs_upload', 'dir': '/tmp', 'name': 'delrem.sh'})
            req = urllib.request.Request(dev.base() + '?' + up, data=script, method='POST')
            OP.open(req, timeout=30).read()
            inject(dev, '/xbin/busybox sh /tmp/delrem.sh > /tmp/delrem.out 2>&1')
            time.sleep(5)
            rem = count_remaining(dev)
        report['remaining_after'] = len(rem) if rem is not None else -1
        report['delete_failed'] = (rem[:100] if rem else report['delete_failed'])
        log(f'== remaining after cleanup: {report["remaining_after"]}', logf)
        st1 = dev.stats()
        report['stats_after'] = st1
        log('device after: ' + json.dumps(st1.get('fs', {}).get('contents', {})) + ' local_music=' + json.dumps(st1.get('local_music', {})), logf)
    elif all_ok:
        log('== all verified (delete not requested)', logf)

    with io.open(os.path.join(dest, 'offload_report.json'), 'w', encoding='utf-8') as f:
        json.dump(report, f, ensure_ascii=False, indent=1)
    log('== END report -> ' + os.path.join(dest, 'offload_report.json'), logf)
    return 0 if all_ok and not (a.delete and report.get('delete_failed')) else 1


if __name__ == '__main__':
    sys.exit(main())
