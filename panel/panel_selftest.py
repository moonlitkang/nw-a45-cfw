#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Panel end-to-end self test driver (v2).

Drives the on-device panel through /tmp/a40_panel/cmd (sim tap / pwr / pwrlong),
reads /tmp/a40_panel.log and checks each step + measures tap->render latency.
"""
import os, sys, time, urllib.parse, subprocess

sys.path.insert(0, r'C:/Users/kang/.workbuddy-ai/skills/nw-a45-remote-ops/scripts')
import remote_exec as rx  # noqa: E402

ADB = os.environ.get('A45_ADB', r'G:/a45-build/platform-tools/adb.exe')
FORCE_ADB = os.environ.get('SELFTEST_ADB', '') == '1'
LOG = '/tmp/a40_panel.log'
CMD = '/tmp/a40_panel/cmd'
results = []
fb_all = []


def adb_shell(cmd, timeout=20):
    try:
        r = subprocess.run([ADB, 'shell', cmd], capture_output=True, timeout=timeout)
        return (r.stdout or b'').decode('utf-8', 'replace')
    except Exception as e:
        return '<adb failed %s>' % e


def inject_any(cmd):
    """lan_cache 注入；USB 插着时 /contents 未挂载会被拒 -> 自动回退到 adb shell。
    注意：adb shell 会话退出时会把同进程组刚 fork 的面板一起带走（setsid 还没执行完），
    所以经 adb 调 open_menu 时让会话多活 0.6s（真机侧键走 keyd，不受影响）。"""
    if 'open_menu' in cmd:
        cmd = cmd + '; sleep 0.6'
    if FORCE_ADB:
        return adb_shell(cmd)
    try:
        r = rx.inject(cmd)
        if '"ok":true' in r.replace(' ', ''):
            return r
        return adb_shell(cmd)
    except Exception:
        return adb_shell(cmd)


def log_text():
    try:
        return rx.get('cmd=fs_download&path=' + urllib.parse.quote(LOG), timeout=30).decode('utf-8', 'replace')
    except Exception as e:
        return '<log fetch failed %s>' % e


def send(line):
    inject_any('echo "%s" > %s' % (line, CMD))


def check(name, cond, detail=''):
    results.append((name, bool(cond), detail))
    print(('  PASS ' if cond else '  FAIL ') + name + (' | ' + detail if detail else ''))
    return cond


def wait_log(substr, timeout=6.0, after=0):
    t0 = time.time()
    while time.time() - t0 < timeout:
        t = log_text()
        new = t[after:]
        if substr in new:
            return True, new, time.time() - t0
        time.sleep(0.10)
    t = log_text()
    return False, t[after:], time.time() - t0


def grab_fb(new):
    vals = []
    for l in new.splitlines():
        if 'ui feedback' in l:
            try:
                v = int(l.split('ui feedback ')[1].split('ms')[0])
                vals.append(v)
                fb_all.append(v)
            except Exception:
                pass
    return vals


def step(title, line, expect, timeout=6.0, show=6):
    print('\n== %s  [%s]' % (title, line))
    base = len(log_text())
    send(line)
    ok, new, el = wait_log(expect, timeout=timeout, after=base)
    for l in [x for x in new.splitlines() if x.strip()][-show:]:
        print('   ' + l)
    v = grab_fb(new)
    check(title + ' -> ' + expect, ok, '%.2fs fb=%s' % (el, v))
    return ok, new


def main():
    t = log_text()
    print('panel log bytes:', len(t))
    for l in t.splitlines()[-4:]:
        print('  ' + l)

    # ---------- photos page ----------
    step('进入相册页(点「照片」)', 'tap 346 35', 'photos list req', timeout=3)
    ok, new, el = wait_log('photos loaded: 7772', timeout=14)
    for l in [x for x in new.splitlines() if x.strip()][-6:]:
        print('   ' + l)
    check('相册全量加载 7772 张', ok, '%.2fs' % el)
    ok, new, el = wait_log('frame ok idx=0', timeout=8)
    for l in [x for x in new.splitlines() if x.strip()][-4:]:
        print('   ' + l)
    check('第一张照片帧到位', ok, '%.2fs' % el)
    grab_fb(new)

    # ---------- photo actions ----------
    step('点「下一张」', 'tap 397 724', 'frame req idx=1', timeout=4)
    ok, new, el = wait_log('frame ok idx=1', timeout=6)
    for l in new.splitlines()[-3:]:
        print('   ' + l)
    check('下一张 -> frame ok', ok, '%.2fs' % el)
    grab_fb(new)

    step('点「旋转」', 'tap 83 772', 'rot=90', timeout=4)
    ok, new, el = wait_log('frame ok idx=1', timeout=6)
    for l in new.splitlines()[-3:]:
        print('   ' + l)
    check('旋转 -> 旋转帧到位', ok, '%.2fs' % el)
    grab_fb(new)

    step('点「放大」', 'tap 240 772', 'zoom=150', timeout=4)
    ok, new, el = wait_log('frame ok idx=1', timeout=6)
    check('放大 -> 放大帧到位', ok, '%.2fs' % el)
    grab_fb(new)

    step('点「缩小」回 100%', 'tap 397 772', 'zoom=100', timeout=4)
    ok, new, el = wait_log('frame ok idx=1', timeout=6)
    check('缩小 -> 帧到位', ok, '%.2fs' % el)
    grab_fb(new)

    step('点「上一张」', 'tap 83 724', 'frame req idx=0', timeout=4)
    ok, new, el = wait_log('frame ok idx=0', timeout=6)
    check('上一张 -> frame ok', ok, '%.2fs' % el)
    grab_fb(new)

    step('点「幻灯片」开', 'tap 240 724', 'slide on', timeout=3)
    ok, new, el = wait_log('frame req idx=', timeout=7)
    for l in new.splitlines()[-4:]:
        print('   ' + l)
    check('幻灯片 4s 后自动翻页', ok, '%.2fs' % el)
    grab_fb(new)
    step('点「幻灯片」关', 'tap 240 724', 'slide off', timeout=3)

    # ---------- exit confirm ----------
    ok, new = step('点「退出」(第1次，应只提示)', 'tap 436 35', 'exit armed', timeout=3)
    check('第1次退出没有真退', 'exit cleanup' not in new)

    # ---------- back to music ----------
    step('点「音乐」回音乐页', 'tap 348 35', 'tap x=348 y=35 page=1', timeout=3)
    step('点第1行「全部歌曲」', 'tap 240 492', 'tap dir __all__', timeout=4)
    ok, new, el = wait_log('browse __all__:', timeout=5)
    for l in new.splitlines()[-3:]:
        print('   ' + l)
    check('进入全部歌曲(列表加载)', ok, '%.2fs' % el)
    grab_fb(new)

    step('点第1首歌播放', 'tap 240 578', 'lan_play', timeout=4)
    time.sleep(0.55)   # 面板传输键有 400ms 防连点锁
    step('点播放/暂停 -> 暂停', 'tap 240 254', 'lan_pause', timeout=4)
    time.sleep(0.55)
    step('再点播放/暂停 -> 继续', 'tap 240 254', 'lan_resume', timeout=4)
    time.sleep(0.55)
    step('点「下一曲」', 'tap 395 254', 'lan_play', timeout=4)
    time.sleep(0.55)
    step('点「上一曲」', 'tap 84 254', 'lan_play', timeout=4)
    step('点「音量-」', 'tap 122 338', 'lan_volume', timeout=4)
    step('点「音量+」', 'tap 358 338', 'lan_volume', timeout=4)

    # ---------- power key ----------
    step('电源键短按 -> 熄屏', 'pwr', 'backlight off', timeout=3)
    step('电源键短按 -> 亮屏', 'pwr', 'backlight on', timeout=3)

    # ---------- keyd open_menu toggle (combo path) ----------
    print('\n== 组合键 open_menu：关闭旧面板')
    base = len(log_text())
    inject_any('/xbin/busybox sh /system/etc/.a40_feat/on_key_action.sh open_menu')
    ok, new, el = wait_log('exit cleanup done', timeout=6, after=base)
    for l in new.splitlines()[-4:]:
        print('   ' + l)
    check('open_menu 关闭面板(走完整清理)', ok, '%.2fs' % el)
    time.sleep(1.2)
    print('\n== 重新打开面板（经设备 httpd 的 panel_toggle，与网页控制台同一条路）')
    base = len(log_text())
    # 不能用 adb shell 触发：adb 会话退出会把刚 fork 出来的面板一起带走（实测 setsid 也挡不住），
    # 真机侧键走 keyd、网页走 httpd，都不受影响。
    try:
        r = rx.get('cmd=panel_toggle', timeout=15).decode('utf-8', 'replace')
    except Exception as e:
        r = '<panel_toggle failed %s>' % e
    print('   panel_toggle -> ' + r.strip()[:140])
    ok, new, el = wait_log('panel start songs=', timeout=8, after=base)
    for l in new.splitlines()[-4:]:
        print('   ' + l)
    check('open_menu 重新拉起面板', ok, '%.2fs' % el)
    time.sleep(1.0)
    print('panel_status:', rx.get('cmd=panel_status', timeout=10).decode())

    print('\n== feedback latencies (ms):', fb_all)
    if fb_all:
        check('所有操作反馈 < 500ms', max(fb_all) < 500, 'max=%dms avg=%dms n=%d' % (
            max(fb_all), sum(fb_all) // len(fb_all), len(fb_all)))

    bad = [r for r in results if not r[1]]
    print('\n==== SUMMARY: %d/%d passed ====' % (len(results) - len(bad), len(results)))
    for r in bad:
        print('  FAILED: ' + r[0] + ' ' + r[2])
    return 0 if not bad else 1


if __name__ == '__main__':
    sys.exit(main())
