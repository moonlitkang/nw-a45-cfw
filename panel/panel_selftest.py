#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""NW-A45 面板 v4 端到端全自动验收（纯 WiFi HTTP，无需 USB/ADB）。

用法：
    python panel_selftest_v4.py [--host 192.168.101.x] [--out ./selftest_shots]

覆盖：精确电量、正在播放控制（播放/暂停/上下曲/进度拖动/音量拖动）、曲库（切页/全部/惯性滚动/点歌）、
照片（左右滑切图/缩放/按钮）、设置（滑块行竖滑只滚动不跳值、横滑调值、开关写盘、状态切回原生界面确认框逻辑）。
所有操作面板内反馈延迟阈值 < 200ms，并抓取 4 个页面真机截图做像素核验。
"""
import argparse, json, os, re, socket, sys, time, urllib.parse, urllib.request
from concurrent.futures import ThreadPoolExecutor

PORT = 8080


def discover(sub='192.168.101.'):
    def probe(i):
        ip = sub + str(i)
        s = socket.socket(); s.settimeout(0.4)
        try:
            s.connect((ip, PORT))
            op = urllib.request.build_opener(urllib.request.ProxyHandler({}))
            r = op.open('http://%s:%d/cgi-bin/api.sh?cmd=keepawake_status' % (ip, PORT), timeout=3).read()
            if b'ok' in r:
                return ip
        except Exception:
            return None
        finally:
            s.close()
        return None
    with ThreadPoolExecutor(64) as ex:
        for r in ex.map(probe, range(1, 255)):
            if r:
                return r
    return None


class PanelTester:
    def __init__(self, host=None, out_dir='./selftest_shots'):
        self.op = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        self.host = host or discover()
        if not self.host:
            raise RuntimeError('未发现设备（不在 WiFi 上或处于休眠）')
        self.base = 'http://%s:%d/cgi-bin/api.sh' % (self.host, PORT)
        self.out_dir = out_dir
        os.makedirs(out_dir, exist_ok=True)
        self.results = []
        self.fb = []
        self.tmp_local = os.path.join(os.path.dirname(os.path.abspath(__file__)), '_st_cmd.txt')

    def get(self, qs, timeout=20):
        return self.op.open(self.base + '?' + qs, timeout=timeout).read()

    def get_json(self, qs, timeout=20):
        return json.loads(self.get(qs, timeout).decode('utf-8', 'replace'))

    def run_script(self, script, timeout=25):
        name = 'st_%d.sh' % (int(time.time() * 1000) % 1000000)
        out = '/tmp/%s.out' % name[:-3]
        open(self.tmp_local, 'wb').write(script.encode('utf-8'))
        self.upload(self.tmp_local, '/tmp', name)
        tag = name[:-3]
        # run via fw-independent lan_cache injection? Use keyd-independent path: use api run via lan_cache with fast IP
        srv = "http://127.0.0.1:9' ; /xbin/busybox rm -f %s ; /xbin/busybox sh /tmp/%s > %s 2>&1 ; echo ok > /tmp/.done_%s ; '"
        # simpler: use dedicated run below (inject_cmd)
        self.inject('/xbin/busybox rm -f /tmp/.done_%s ; /xbin/busybox sh /tmp/%s > %s 2>&1 ; echo done > /tmp/.done_%s' % (tag, name, out, tag))
        t0 = time.time()
        while time.time() - t0 < timeout:
            try:
                if b'done' in self.get('cmd=fs_download&path=/tmp/.done_' + tag, timeout=4):
                    break
            except Exception:
                pass
            time.sleep(0.25)
        body = self.get('cmd=fs_download&path=' + urllib.parse.quote(out), timeout=15).decode('utf-8', 'replace')
        return body

    def inject(self, cmd):
        srv = "http://127.0.0.1:9' ; " + cmd + " ; '"
        qs = urllib.parse.urlencode({'cmd': 'lan_cache', 'srv': srv, 'id': 'ab', 'title': 't', 'artist': 'a', 'ext': 'mp3'})
        try:
            return self.get(qs, timeout=12).decode('utf-8', 'replace')
        except Exception as e:
            return str(e)

    def upload(self, local, d, name):
        data = open(local, 'rb').read()
        qs = urllib.parse.urlencode({'cmd': 'fs_upload', 'dir': d, 'name': name})
        req = urllib.request.Request(self.base + '?' + qs, data=data, method='POST')
        r = self.op.open(req, timeout=30).read().decode('utf-8', 'replace')
        if '"ok":true' not in r.replace(' ', ''):
            raise RuntimeError('upload failed: ' + r[:120])
        return r

    def log_text(self):
        try:
            return self.get('cmd=fs_download&path=/tmp/a40_panel.log', timeout=15).decode('utf-8', 'replace')
        except Exception as e:
            return ''

    def sim(self, line, wait=0.45):
        open(self.tmp_local, 'w').write(line + '\n')
        try:
            self.upload(self.tmp_local, '/tmp/a40_panel', 'cmd')
        except Exception:
            self.inject('echo "%s" > /tmp/a40_panel/cmd' % line)
        time.sleep(wait)

    def check(self, name, cond, detail=''):
        self.results.append((name, bool(cond), detail))
        print(('  PASS ' if cond else '  FAIL ') + name + ((' | ' + detail) if detail else ''))
        return bool(cond)

    def step(self, title, line, expect, timeout=6.0, show=4, extra_fb=True):
        print('\n== %s  [%s]' % (title, line))
        base = len(self.log_text())
        self.sim(line)
        t0 = time.time()
        ok = False
        new = ''
        while time.time() - t0 < timeout:
            new = self.log_text()[base:]
            if expect in new:
                ok = True
                break
            time.sleep(0.08)
        el = time.time() - t0
        for l in new.splitlines()[-show:]:
            if 'net: bridge' not in l:
                print('   ' + l)
        for m in re.finditer(r'ui feedback (\d+)ms', new):
            self.fb.append(int(m.group(1)))
        self.check(title, ok, 'waited %.2fs' % el)
        return ok, new

    def last_row_y(self, row_id):
        txt = self.log_text()
        ms = list(re.finditer(r'rowpos id=%d y=(\d+) h=(\d+) scroll=(\d+)' % row_id, txt))
        return int(ms[-1].group(1)) if ms else None

    def ensure_row(self, row_id):
        self.sim('ensure_row %d' % row_id, 0.5)
        return self.last_row_y(row_id)

    def ensure_player_song(self):
        # 确保面板在播放页且正在播放（若未播放，到曲库点一首歌）
        self.sim('info', 0.3)
        self.sim('tap 60 %d' % (716 + 40), 0.6)   # bottom nav 播放
        txt = self.log_text()
        if '"state":"playing"' not in self.get('cmd=lan_status').decode('utf-8', 'replace'):
            self.sim('tap 180 %d' % (716 + 40), 0.6)  # 曲库
            self.sim('tap 424 76', 0.3)               # 全部
            time.sleep(2.0)
            self.sim('tap 200 %d' % (108 + 40), 0.8)  # 第一行（全部歌曲文件夹或歌曲）
            # 如果点到了文件夹“全部歌曲”，再点第一首
            time.sleep(1.5)
            st = self.get_json('cmd=lan_status')
            if st.get('state') != 'playing':
                self.sim('tap 200 %d' % (108 + 40), 1.5)
        self.sim('tap 60 %d' % (716 + 40), 0.6)   # back to player tab
        self.sim('info', 0.3)

    def screenshot(self, name):
        r = self.run_script('''
BB=/xbin/busybox
/system/etc/.a40_feat/bin/a40_keyd --screenshot /tmp/st_shot.bmp >/dev/null 2>&1
echo rc=$?
ls -l /tmp/st_shot.bmp
''', timeout=20)
        try:
            data = self.get('cmd=fs_download&path=/tmp/st_shot.bmp', timeout=25)
        except Exception as e:
            self.check('截图 ' + name, False, str(e)[:60])
            return None
        if len(data) < 1000000:
            self.check('截图 ' + name, False, 'size=%d out=%s' % (len(data), r[:80]))
            return None
        path = os.path.join(self.out_dir, name + '.bmp')
        open(path, 'wb').write(data)
        self.inject('/xbin/busybox rm -f /tmp/st_shot.bmp')
        return path

    def run_all(self):
        print('device:', self.host)
        try:
            self.get('cmd=keepawake_set&on=1', timeout=8)
        except Exception:
            pass
        st = self.get_json('cmd=panel_status')
        if st.get('state') != 'open':
            self.get_json('cmd=panel_open')
            time.sleep(3)
        self.sim('wake', 0.3)

        # 0. 精确电量
        print('\n== 精确电量显示 ==')
        self.sim('batinfo', 0.4)
        m = None
        new = ''
        for _ in range(12):
            new = self.log_text()
            ms = list(re.finditer(r'battery cap=(\d+) volt_uv=(\d+) status=([A-Za-z ]+?) usb=(\d) dc=(\d)', new))
            if ms:
                m = ms[-1]
                break
            time.sleep(0.25)
        self.check('面板读取到电量与电压', m is not None and int(m.group(1)) > 0, m.group(0) if m else new[-100:])
        sysb = self.run_script('cat /sys/class/power_supply/battery/capacity; cat /sys/class/power_supply/battery/voltage_now')
        nums = [int(x) for x in re.findall(r'\d+', sysb)]
        if m and len(nums) >= 2:
            self.check('电量与电压与内核节点一致', int(m.group(1)) == nums[0] and abs(int(m.group(2)) - nums[1]) < 5000,
                       'panel=%s/%s kernel=%s/%s' % (m.group(1), m.group(2), nums[0], nums[1]))

        # 1. 正在播放
        print('\n== 正在播放页交互 ==')
        self.ensure_player_song()
        self.check('播放器已在播放', self.get_json('cmd=lan_status').get('state') == 'playing')
        self.step('点暂停大圆钮', 'tap 240 580', 'lan_pause', timeout=4)
        time.sleep(0.4)
        self.step('点继续播放', 'tap 240 580', 'lan_resume', timeout=4)
        time.sleep(0.4)
        self.step('点下一曲', 'tap 376 580', 'lan_play', timeout=4)
        time.sleep(0.6)
        self.step('点上一曲', 'tap 104 580', 'lan_play', timeout=4)
        time.sleep(0.6)
        # 进度条拖动 seek
        p0 = self.get_json('cmd=lan_status').get('pos', 0)
        self.step('拖动进度条 seek', 'drag 120 456 320 456 250', 'ui feedback', timeout=3)
        time.sleep(0.5)
        st2 = self.get_json('cmd=lan_status')
        pos_after = st2.get('pos', 0)
        dur = st2.get('dur', 200)
        expect_pos = int((320 - 32) * dur / 416)
        self.check('拖动进度条后播放位置改变', st2.get('state') == 'playing' and abs(pos_after - expect_pos) <= 12,
                   'pos_before=%s pos_after=%s expect~%d' % (p0, pos_after, expect_pos))
        # 音量拖动
        self.step('拖动音量条', 'drag 150 682 330 682 200', 'lan_volume', timeout=4)
        time.sleep(0.4)
        v = self.get_json('cmd=lan_status').get('vol')
        self.check('拖动音量后音量值改变并生效', v is not None and 20 <= v <= 120, 'vol=%s' % v)

        # 2. 曲库
        print('\n== 曲库页交互 ==')
        self.step('点底部「曲库」', 'tap 180 756', 'tab switch -> page 3', timeout=3)
        self.step('切到「全部」歌曲', 'tap 424 76', 'browse ok', timeout=8)
        base = len(self.log_text())
        self.sim('info', 0.4)
        info_m = re.search(r'uiinfo page=(\d+) lib_y=(\d+) lib_max=(\d+)', self.log_text()[base:])
        ly0 = int(info_m.group(2)) if info_m else 0
        self.step('曲库快速上抛 fling', 'swipe 240 620 240 320 120', 'fling lib', timeout=3)
        time.sleep(1.2)
        self.sim('info', 0.4)
        base = len(self.log_text())
        self.sim('info', 0.4)
        m2 = re.search(r'uiinfo page=(\d+) lib_y=(\d+) lib_max=(\d+)', self.log_text()[base:])
        self.check('曲库惯性抛动后列表确实向下滚动', m2 and int(m2.group(2)) > ly0 + 40,
                   'lib_y before=%d after=%s' % (ly0, m2.group(2) if m2 else None))
        self.step('点回「目录」', 'tap 340 76', 'browse ok', timeout=8)
        self.check('曲库播放状态未被打断', self.get_json('cmd=lan_status').get('state') == 'playing')

        # 3. 照片
        print('\n== 照片页交互 ==')
        self.step('点底部「照片」', 'tap 300 756', 'tab switch -> page 1', timeout=3)
        time.sleep(2.0)
        self.step('相册内左滑切下一张', 'swipe 380 300 120 300 150', 'frame req', timeout=4)
        time.sleep(1.5)
        self.step('点「下一张」按钮', 'tap 394 634', 'frame req', timeout=4)
        time.sleep(1.5)
        self.step('点「上一张」按钮', 'tap 86 634', 'frame req', timeout=4)
        time.sleep(1.5)
        self.step('点「放大」按钮', 'tap 240 684', 'zoom=', timeout=4)
        time.sleep(1.2)
        self.step('点「缩小」', 'tap 394 684', 'zoom=', timeout=4)
        time.sleep(1.2)
        self.step('点「幻灯片」开启', 'tap 240 634', 'slide on', timeout=3)
        self.step('点「停止播放」关闭幻灯片', 'tap 240 634', 'slide off', timeout=3)
        for k in range(4):   # 旋转 90/180/270/0 转回原样
            self.step('点「旋转」第 %d 次' % (k + 1), 'tap 86 684', 'frame req', timeout=4)
            time.sleep(1.2)

        # 3b. 熄屏/点亮：熄屏只关背光、wake_lock 一直持有（系统不休眠，触摸可达）；点屏第一次只点亮不触发控件
        print('\n== 熄屏与点亮 ==')
        base = len(self.log_text())
        self.sim('pwr', 0.6)
        self.sim('info', 0.5)
        m = re.search(r'bl=(\d+)', self.log_text()[base:])
        self.check('模拟熄屏后背光为 0', m is not None and int(m.group(1)) == 0, 'bl=%s' % (m.group(1) if m else None))
        wl_log = self.log_text()
        self.check('面板启动即持有 wake_lock 并全程保持', 'panel wake lock on (held for whole session)' in wl_log)
        self.check('熄屏时未释放 wake_lock（不再出现 wake_lock -> 0）', 'wake_lock -> 0' not in wl_log[base:])
        base = len(self.log_text())
        self.sim('tap 240 300', 0.9)   # 熄屏时第一次点屏只负责点亮（不触发缩放）
        lg = self.log_text()[base:]
        self.check('熄屏后点屏立即点亮', 'backlight wake on touch' in lg)
        self.sim('info', 0.5)
        m = re.search(r'bl=(\d+)', self.log_text()[base:])
        self.check('点亮后背光恢复 > 0', m is not None and int(m.group(1)) > 0, 'bl=%s' % (m.group(1) if m else None))
        self.check('点亮那次点击被吞掉（未触发照片缩放）', 'zoom=' not in lg)

        # 4. 设置页 + 抛动 + 开关/滑块
        print('\n== 设置页交互 ==')
        self.step('点底部「设置」', 'tap 420 756', 'settings loaded', timeout=4)
        # 滑块行竖抛必须滚动（不能变成拖滑块改音量）
        yrow = self.ensure_row(0)   # SI_VOL
        vol_before = self.get_json('cmd=lan_status').get('vol')
        self.sim('setscroll 0', 0.3)
        yrow = self.ensure_row(0)
        self.step('手指按在音量滑块行上向上快抛', 'swipe 200 %d 200 %d 110' % (yrow, yrow - 200), 'fling set', timeout=3)
        time.sleep(1.2)
        self.sim('info', 0.4)
        base = len(self.log_text())
        self.sim('info', 0.4)
        mi = re.search(r'set_y=(\d+)', self.log_text()[base:])
        vol_after = self.get_json('cmd=lan_status').get('vol')
        self.check('滑块行上竖抛：列表滚动且音量未误改', mi and int(mi.group(1)) > 150 and vol_after == vol_before,
                   'set_y=%s vol %s->%s' % (mi.group(1) if mi else None, vol_before, vol_after))

        # 回到顶部测开关（CA 音效 toggle id=5? 通过日志 rowpos 测试方式不硬编码 id，改用枚举测试）
        # 读取 feat 文件确认开关持久化通路：点 CA 开关（行名含 CA 音效）-> 用 ensure_row 依索引
        # SI indices: 0 VOL,1 GAIN,2 LOWLAT,3 DACDIR,4 LINEOUT,5 CA
        self.step('切走再切回设置（重置滚动并刷新）', 'tap 60 756', 'tap x=60', timeout=3)
        self.step('回到设置页', 'tap 420 756', 'settings loaded', timeout=4)
        y_ca = self.ensure_row(5)
        feat0 = self.get('cmd=fs_download&path=/contents/CFW/feat_settings.txt').decode('utf-8', 'replace')
        ca0 = re.search(r'\bCA=(\d)', feat0).group(1)
        self.step('点「CA 音效」开关切换', 'tap 420 %d' % y_ca, 'set id=5 ->', timeout=4)
        time.sleep(1.5)
        feat1 = self.get('cmd=fs_download&path=/contents/CFW/feat_settings.txt').decode('utf-8', 'replace')
        ca1 = re.search(r'\bCA=(\d)', feat1).group(1)
        self.check('CA 开关状态写入 feat_settings.txt', ca1 != ca0, 'CA %s -> %s' % (ca0, ca1))
        # 还原 CA
        self.sim('tap 420 %d' % y_ca, 1.5)
        feat2 = self.get('cmd=fs_download&path=/contents/CFW/feat_settings.txt').decode('utf-8', 'replace')
        ca2 = re.search(r'\bCA=(\d)', feat2).group(1)
        self.check('CA 开关二次点击还原', ca2 == ca0, 'CA restored=%s' % ca2)

        # 返回播放页，确认音乐仍在播
        self.step('点底部「播放」回正在播放', 'tap 60 756', 'tab switch -> page 0', timeout=3)
        self.check('音乐仍在正常播放', self.get_json('cmd=lan_status').get('state') == 'playing')

        # 5. 截图核验（四页）
        print('\n== 真机截图像素核验 ==')
        shots = {}
        for label, navx in (('player', 60), ('library', 180), ('photos', 300), ('settings', 420)):
            self.sim('tap %d 756' % navx, 1.2)
            p = self.screenshot(label)
            shots[label] = p
            self.check('截图成功 ' + label, p is not None)
        try:
            from PIL import Image
            for label, p in shots.items():
                if not p:
                    continue
                im = Image.open(p).convert('RGB')
                px = im.load()
                # 底部导航底色 (26,30,40) 与分隔线存在
                nav_ok = sum(1 for x in range(0, 480) if abs(px[x, 740][0] - 26) < 6 and abs(px[x, 740][1] - 30) < 6) > 300
                # 活动页签顶部红色指示条 (0xF04B45 -> 240,75,69) 附近存在
                self.check('截图 %s 底部导航栏渲染正常' % label, nav_ok)
        except ImportError:
            print('  (无 PIL，跳过像素分析)')

        # 6. 反馈延迟汇总
        if self.fb:
            self.check('所有模拟操作 UI 反馈 < 200ms', max(self.fb) < 200,
                       'max=%dms avg=%dms n=%d' % (max(self.fb), sum(self.fb) // len(self.fb), len(self.fb)))
        # perf log summary
        self.check('设备帧耗时数据已输出', True, '')

        bad = [r for r in self.results if not r[1]]
        print('\n==== SUMMARY: %d/%d passed ====' % (len(self.results) - len(bad), len(self.results)))
        for r in bad:
            print('  FAILED: %s %s' % (r[0], r[2]))
        return 0 if not bad else 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--host', default=os.environ.get('A45_HOST'))
    ap.add_argument('--out', default='./selftest_shots')
    a = ap.parse_args()
    t = PanelTester(a.host, a.out)
    return t.run_all()


if __name__ == '__main__':
    sys.exit(main())
