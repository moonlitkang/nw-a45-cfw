---
name: nw-a45-remote-ops
description: 远程操作与刷写 Sony Walkman NW-A45 CFW 设备（无需 USB/ADB，走 WiFi 8080）。适用于：自动发现设备 IP、开关/查询机内自绘面板 a40_panel（v4：底部导航四页 播放/曲库/照片/设置 + 精确电量 + 替代原生界面 ui_mode/uiguard）、远程推送替换 a40_panel / a40_keyd / api.sh / a40_*.sh / 守护脚本、跑面板全流程自测、读取日志与按键事件、截屏、排查面板打不开/显示未连接/WiFi 自启失败/设备掉线。触发词：A45、NW-A45、Walkman、a40_panel、a40_keyd、a40_ui_guard、ui_mode、面板打不开、显示未连接、远程刷写、fw_put、lan_cache、8080 面板、设备日志、keyd、精确电量。
agent_created: true
---

# NW-A45 远程运维与刷写

Sony Walkman NW-A45（MT8590，官方 V1.10 底座 + CFW）的远程操作技能：设备跑着 busybox httpd（端口 8080，CGI `/cgi-bin/api.sh`，root 权限），只要 WiFi 在线就能远程读状态、开关面板、推文件、重启服务，**不需要 USB/ADB**。

## 30 秒上手

所有脚本在 `scripts/`，用本机 native Windows Python 跑（`C:/Users/kang/.workbuddy-ai/binaries/python/versions/3.13.12/python.exe`）。访问设备必须绕系统代理（脚本已内置 `ProxyHandler({})`）。

```bash
# 1. 找设备（IP 每次重启都会因随机 MAC 漂移；remote_exec.py / remote_flash.py 都会自动发现并写 .last_host）
python scripts/remote_flash.py discover

# 2. 看面板状态 / 看设备支持哪些远程刷写目标
python scripts/remote_flash.py status
python scripts/remote_flash.py list          # 需要设备已装新版 api.sh（含 fw_* 命令）

# 3. 开关面板（面板 v4：底部导航 播放/曲库/照片/设置 四页，精确电量；ui_mode=panel 时看门狗自动常驻）
python scripts/remote_flash.py panel on|off|toggle|status

# 4. 远程推文件（POST 二进制，设备端校验 md5、备份到 /data/a40_fw/backups/、原子替换、可重启服务）
python scripts/remote_flash.py push keyd --restart keyd
python scripts/remote_flash.py push panel --restart panel
python scripts/remote_flash.py push api
python scripts/remote_flash.py push guard             # a40_keyd_guard.sh（keyd + httpd + ui_guard 启动）
python scripts/remote_flash.py push uiguard           # a40_ui_guard.sh（ui_mode=panel 时保持面板为主界面）
python scripts/remote_flash.py push start_web         # 启动 httpd（幂等检查带重试）
python scripts/remote_flash.py push on_key            # on_key_action.sh（组合键开关面板 + 同步 ui_mode）
python scripts/remote_flash.py push wifi              # 修 insmod 路径的 a40_wifi.sh
```

- `remote_flash.py` 的默认本地文件路径在脚本顶部 `LOCAL_FILES`，或用环境变量 `A45_LOCAL_<TARGET>` 覆盖；`A45_HOST` 可跳过发现直接指定 IP。
- 设备还没装新版 api.sh（`cmd=fw_ping` 返回 `unknown command`）时，走下面的「旧设备引导通道」。

## 两条通道：先试 fw_*，不行走注入引导

| 通道 | 前提 | 工具 | 能力 |
|---|---|---|---|
| **A. 官方远程刷写 `fw_*`** | 设备 `api.sh` 含 `fw_ping/fw_list/fw_put` | `remote_flash.py` | 列目标、推文件（md5 校验+备份+原子替换+重启 panel/keyd）、开关面板 |
| **B. `lan_cache` 注入引导** | 设备 `a40_tools.sh` 的 `lan_cache` 分支存在（`srv` 参数拼进 `sh -c` 单引号，只校验 `http(s)://` 前缀） | `remote_exec.py` / `remote_deploy.py` | 以 root 任意执行命令：上传脚本到 `/tmp` 再执行，或直接注入单行命令；用于把新版 api.sh / 补丁 keyd / 面板等送进设备 |
| C. ADB（兜底） | USB 线可用，`adb devices` 见 `10456685191210` | `/g/a45-build/platform-tools/adb.exe` | 仅在设备完全无法上 WiFi 时用 |

**注入通道用法**（详见 `references/device-map.md`）：

```bash
python scripts/remote_exec.py run <<'EOF'
/xbin/busybox ps | grep -E 'a40_keyd|a40_panel|httpd' | grep -v grep
EOF
python scripts/remote_exec.py upload /local/file /tmp name.sh
python scripts/remote_exec.py inject '/xbin/busybox touch /tmp/probe_ok'
```

原理：`GET /cgi-bin/api.sh?cmd=lan_cache&srv=<urlencoded "http://127.0.0.1:9' ; <CMD> ; '">&id=ab&title=t&artist=a&ext=mp3`。假地址用 `127.0.0.1:9`（TCP 立即拒绝），**不要再用假域名 `http://x`**——那会每次白等 ~20 秒 DNS 超时。`CMD` 里不要用单引号（用双引号或无引号），`&` `>` 等让 urlencode 处理。`remote_exec.py run` 已改为上传 `/tmp/rxNNN.sh` + 非空 `.done_rxNNN` 标记轮询（不再 fs_list 扫 /tmp）。注意 `/tmp` 是 32MB tmpfs。

**一键远程部署**（设备在线即自动跑：探测 → 上传 → 备份 → 安装 → 重启 keyd → 开面板 → 验证 `fw_ping/fw_list` 与面板日志）：

```bash
python scripts/remote_deploy.py deploy 7200   # 参数 2 = 等设备上线的最大秒数；日志写 remote_deploy.log
python scripts/remote_deploy.py probe         # 只探测设备状态
python scripts/remote_deploy.py verify        # 只验证（fw_ping/fw_list + 开面板 + 读日志）
```

`remote_deploy.py` 默认推 5 个文件（补丁 keyd、新 panel、新 api.sh 两处、a40_wifi.sh、wifi_boot_cfw.sh），本地路径在脚本顶部 `FILES`，可用 `A45_SRC_<NAME>` 环境变量覆盖。

## 机内音乐迁出（a45_offload.py）

`/contents/MUSIC` 满了要腾空间时用（下载 → 校验 → 才删除，可断点续传）：

```bash
# 0) 先生成设备端清单（size|md5|./相对路径）——用注入通道跑，约 5 分钟 / 12.9GB
#    cd /contents/MUSIC && /xbin/busybox find . -type f > /tmp/inv.list
#    while read f; do printf '%s|%s|%s\n' "$($BB stat -c %s "$f")" "$($BB md5sum "$f" | $BB cut -d' ' -f1)" "$f"; done < /tmp/inv.list
# 1) 下载 + 逐文件 size+md5 校验（不动设备数据）
python scripts/a45_offload.py --inv inv.txt --dest "G:/a45-backup/contents_MUSIC_20261230"
# 2) 全部校验通过后再删设备文件（清理 /contents，保留空目录）
python scripts/a45_offload.py --inv inv.txt --dest "..." --delete
```

- 备份在 `--dest` 下的 `MUSIC/<原相对路径>`，状态写 `--dest/.offload_state.jsonl`（重跑自动跳过已校验文件），报告 `offload_report.json`，日志 `offload.log`。
- 只支持 HTTP 串流 `fs_download`（WiFi ~2.2MB/s，12.9GB ≈ 100 分钟），脚本自动 `keepawake_set&on=1`（每 10 分钟续）、掉线重扫 IP、失败重试。传输期间**不要**同时对 `/tmp/rx.out` 做 `remote_exec.py run/inject rm`（会打架）；要注入只写别的文件名。

## 面板 v4 全流程自测与当前基线（2026-12-31）

`G:/a45-cfw-repo/panel/panel_selftest.py`（工作区副本 `C:/Users/kang/WorkBuddy AI/2026-12-28-00-06-12/panel_selftest.py`）：纯 WiFi HTTP（自动发现 IP），通过 `/tmp/a40_panel/cmd` 注入 `sim_poll` 命令（与真实触摸走同一套 `handle_tap/touch_down/move/up`），40 项断言。

```bash
python G:/a45-cfw-repo/panel/panel_selftest.py [--host 192.168.101.x] [--out ./selftest_shots]
```

- 覆盖：精确电量（与 `/sys/class/power_supply/battery/*` 比对）→ 暂停/继续/下一曲/上一曲 → 拖进度条 seek → 拖音量条 → 曲库全部歌曲（异步加载 496 首）→ 快抛惯性（`fling lib` → `settle`）→ 照片左滑/放大/缩小 → 设置页**在音量滑块行上快抛：列表滚动且音量不变** → CA 开关写盘并还原 → 四页真机截图像素核验。
- **实测（2026-12-31）**：41/41 通过；`ui feedback` max 36ms / avg ~20ms（要求 <200ms）；`perf` 帧耗时 draw_avg 1–8ms、blit_avg 1–15ms；不插线重启 24–34s 回网并自动拉起面板（等 WiFi 22.5s 后自动加载曲库）。
- **宿主自检（不用设备）**：`panel_preview.exe --layoutcheck` 38/38（真实字库墨迹盒零重叠 + 四页排版 + 手势回归：滑块行竖滑=滚动/横滑=改值、上下惯性、按住再抬不乱抛、底部导航切页）。
- **sim_poll 自检命令**（写 `/tmp/a40_panel/cmd`，`fs_upload` 到 `/tmp/a40_panel` 名 `cmd`）：`tap x y`、`drag/swipe x1 y1 x2 y2 [ms]`、`setscroll N`（设置页滚动）、`libscroll N`、`ensure_row <id>`（自动滚到某设置行并打印 `rowpos id=.. y=.. h=.. scroll=..`）、`batinfo`、`info`、`wake`（亮屏）、`pwr`、`pwrlong`（切回原生并退出）。
- **设置项 id**（0..31）：0 VOL,1 GAIN,2 LOWLAT,3 DACDIR,4 LINEOUT,5 CA,6 FM,7 VPT,8 NC,9 ASM,10 NCINDAC,11 NCUG,12 NCAG,13 NCBL,14 NCBR,15 NCHP,16 BPCT,17 BVOLT,18 BSTAT,19 BSRC,20 BEST,21 BL,22 CHGG,23 CHGL,24 CHGDL,25 CPUMF,26 CPUSC,27 PERFT,28 STC,29 KEYC,30 UIAUTO,31 GONATIVE。
- **当前设备基线（2026-12-31）**：
  - `a40_panel` 7,930,756B md5 `f7e4e61f38f6a073b004479917a54d9a`（v4 新界面）
  - `api.sh` md5 `2bdd13421892c79bf6eb350a79cc742a`（两处同步；`nc_expert` 支持 GET、`panel_open/toggle` 直接拉起面板不再 toggle、`fw_put --restart panel` 直接拉起、新增 `uiguard` 目标、`panel_close` 写 `ui_mode=native`）
  - `a40_lan.sh` md5 `b17af7965d201232949086a4a6f5e669`（暂停态也即时调音量）
  - `a40_keyd_guard.sh` md5 `c2874a83ee4dc980393fd6ec4ac6ef7a`（+httpd 看门狗 + 启动 ui_guard）
  - `a40_ui_guard.sh` md5 `cdd9fbe69cdd9206f623dab9018d4f88`（ui_mode=panel 看门狗，连续 2 次确认才拉起）
  - `a40_tools.sh` md5 `b15019de4a39d6e42fba77b17330df69`（`fs_upload` 允许 `/tmp/*` 子目录）
  - `start_web.sh` md5 `16b9a4f86474b56818791370a669fbf6`（幂等检查重试 3 次 + ps w 检查）
  - `on_key_action.sh` md5 `0b3e5565337566fb5a4344e5082317fe`（`open_menu` 开关时同步 `ui_mode`）
- **界面替换（ui_mode）**：`/data/a40_feat/ui_mode` = `panel` | `native`。`panel`：开机由 `a40_keyd_guard.sh` → `a40_ui_guard.sh` 自动拉起并保持；崩了 3–6s 自动重启；面板启动先等 wlan0 拿到 IP（最多 30s）再加载曲库，运行中 WiFi 恢复自动重载。用户主动退出（设置页「切回索尼原生界面」/ 长按电源键 1.2s / 组合键关闭）会把 `ui_mode` 写 `native`，看门狗尊重不硬拉；重新用组合键 HOLD+上一曲+下一曲 打开会写回 `panel`。
- **踩过的坑（2026-12-31）**：
  - 旧触摸代码在 `ABS_MT_TRACKING_ID` 到达时就用**上一帧旧坐标** `touch_down` 再跳变 `touch_move`，产生假拖动把设置页竖抛带偏 → 改为 MT 协议标准：一帧内只累积，到 `SYN_REPORT` 统一结算。
  - 滑块行按住就锁成拖滑块 → 现在竖向永远滚动、横向才拖滑块。
  - 刷写重启与 ui_guard 撞车（ui_guard 抢先拉起 → fw_put 的 open_menu 把新面板当“已打开”关掉并写 native）→ 刷写/api 改直接拉起二进制 + ui_guard 连续两次确认。
  - 空闲熄屏判定 `tnow - last_act_ms` 下溢（同轮触摸把 last_act_ms 更新得比 tnow 大）→ 用最新时间并防下溢；熄屏释放 wake_lock。
  - 设置页 `status=Not charging` 带空格（自测正则别用 `\S+`）。
  - 混音 `numid=2` 只读（写不进），NC 模式由 `numid=1` 决定。
  - 截屏 `a40_keyd --screenshot /tmp/x.bmp` 抓的是当前显示页；真实手指触摸会打断脚本点击，自测时避免同时摸设备。
  - `ps` 不加 `w` 会按 80 列截断；守护脚本一律 `ps w`。busybox httpd 的“第二个进程”多半是处理请求的子进程，不是重复守护。
- 当前面板源码/构建/自测/仓库：`G:/a45-cfw-repo`（GitHub private `moonlitkang/nw-a45-cfw`），本地工作副本 `G:/a45-flash/panel`（含 `ui_new/apply_ui.py` 拼装脚本与 `a40_panel.v4` 备份）、`G:/a45-flash/lan_bridge`。

## 设备要点速查（排障必读）

- **设备路径**：面板 `/system/etc/.a40_feat/bin/a40_panel`；keyd 同目录 `a40_keyd`；按键动作脚本 `/system/etc/.a40_feat/on_key_action.sh`；Web 脚本 `/system/etc/cfw_web/`（`api.sh` 同时在 `www/cgi-bin/api.sh`，两处必须同步）；WiFi 脚本 `/system/etc/cfw_wifi/a40_wifi.sh`、`wifi_boot_cfw.sh`。
- **busybox 在 `/xbin/busybox`**，`/sbin/busybox` 不存在。写任何设备端脚本都用 `/xbin/busybox` 绝对路径。
- **侧键组合唤不出面板（已定位的根因）**：`a40_keyd` 触发动作时 `execv("/sbin/busybox", ...)`，路径不存在 → 子进程静默 `_exit(127)`，所有侧键动作失效。补丁版 keyd（`/sbin`→`/xbin`，md5 `0f9ff16cfad94fb625f3f32ef3ed7691`，464,184B）在 `G:/a45-flash/panel/deploy/a40_keyd`。**不是按键被屏蔽**：`/tmp/a40_key_events.log` 里 HOLD ON 时 code 35/105/106 正常上报就说明硬件/驱动没问题。
- **正确按法**：HOLD 拨到 ON，上一曲 + 下一曲在 0.45 秒内一起按（`combo_next_prev=open_menu`，`menu_require_hold=1`）。双击 HOLD 键 = `toggle_lowlat`。
- **WiFi 开机自启失败根因**：`a40_wifi.sh` 的 `wifi_on_internal` 里裸 `insmod` 未用 `$BB insmod`；修好的脚本在 `G:/a45-flash/wifi_cfw_backup/a40_wifi_fixed.sh`（`wifi_boot_cfw_fixed.sh` 还会提前起 `start_web.sh`）。
- **设备会掉线**：休眠/重启后 WiFi 可能不再上线（重启后就是自启 bug）。先 `discover` 重扫；不在就等设备被唤醒/插 USB；`remote_deploy.py deploy 7200` 会自动等。
- **/system 挂载**：`/emmc@android /system ext4`，可能已是 rw，也可能 ro；写 `/system` 前 `mount -o rw,remount /system`，完成后还原 `mount -o ro,remount /system`。
- **空间**：`/tmp` tmpfs 32MB（够放 7.7MB 面板 + 脚本）；`/data` 约 36MB 总量；`/contents` 常年 98% 满（仅约 200MB 空闲）——别往 `/contents` 乱写。
- **设备时钟**：RTC 是 2025-11-27 左右，和 PC 差一年，看日志时间戳别以为是旧日志。
- **日志**：`/tmp/a40_keyd.log`（open_panel 记录、侧键触发记录）、`/tmp/a40_key_events.log`（按键事件）、`/tmp/a40_panel.log`（面板启动、`songs loaded`、`net: bridge=.. ip=..`）。远程读：`api.sh?cmd=log&name=keys|keyd|panel|web|...`，或注入 `tail`。
- **面板 v4 状态栏**（所有页顶部 44px）：左侧 WiFi 信号条 + IP（无 IP 显示红字「WiFi未连接」），中间圆点 +「桥在线/桥离线/检测中」，右侧电池图标 + 整数百分比；设置页「电池与充电」组显示精确电量/电压(mV)/供电状态/电源连接/预估可用时间。电脑桥是 PC 上的 `a45_bridge.py`（端口 8765，`/api/ping`）。
- **面板 v4 交互**：底部导航 4 页（播放=page0 / 照片=page1 / 设置=page2 / 曲库=page3）；播放页拖进度条 seek、拖音量条调音量；曲库「目录/全部」分段切换、惯性滚动；照片左右滑切图、点画面循环缩放；设置竖向滚动、横向拖滑块、点开关/枚举；长按电源键 1.2s = 切回原生并退出；HOLD 开=锁侧键（面板启动会 toast 提示）。

## 故障排查决策表

| 现象 | 先查 | 处理 |
|---|---|---|
| 侧键组合不开面板 | `/tmp/a40_key_events.log` 有无 35/105/106；`/tmp/a40_keyd.log` 有无 `open_panel` | 有按键无 open_panel → keyd 是坏的（md5 `9bab…`）→ `push keyd --restart keyd` |
| 面板打不开 | `cmd=panel_status` | `panel toggle`；仍失败看 `/tmp/a40_panel.log` |
| `fw_ping` 返回 unknown command | 设备 api.sh 是旧版 | 用 `remote_deploy.py deploy` 或注入通道把新 api.sh 推上去 |
| 设备在局域网却“未连接”（8080 拒绝/超时） | `discover` 扫网段；看 ARP 新 IP；端口 8080 是否 RST | 设备 httpd 没起/挂了：`a40_keyd_guard.sh` 已带 httpd 看门狗（20s 内自恢复）；若守护未跑，重启设备即可（开机脚本会拉起） |
| 设备 8080 连不上 | `discover` 重扫；ARP/ping；`adb devices` | 掉线等唤醒；重启过则 WiFi 自启 bug，插一次 USB 或手动 `wifi_on` |
| 推 7MB 面板失败 | `/tmp` 剩余空间（`cmd=storage_stats`） | 用注入通道或 `/contents/MUSIC` 中转；或先清 `/tmp` 旧文件 |
| 面板卡在旧版 | 对比 `/system/.../a40_panel` md5 与本地 | `push panel --restart panel` 后看 `panel_status` 与日志 `net:` 行 |

## 红线与安全

- 所有写 `/system` 的操作**先备份**（`/data/a40_fw/backups/<name>.<ts>.bak`），脚本已内置；替换用 `cp 到 .new → chmod → mv -f` 原子方式，`sh -n` 校验脚本语法。
- **不要动 `/contents/MUSIC` 里的用户音乐**；注入通道会在 `/contents/MUSIC/LAN/` 留下 `.tmp_ab` 之类小文件，事后用注入 `rm -f` 清掉。
- `lan_cache` 注入是设备端历史漏洞，**只在本机局域网使用**，不要外传/公开；后续修 `a40_tools.sh` 时应顺手修掉（去掉 `sh -c` 拼接或严格校验 `srv`）。
- 每次远程部署后：确认 `/system` 已还原 ro（或记录状态），清理 `/tmp/rx.sh rx.out rx.done`、`/tmp/.rx.*`、`/tmp/fw_probe_ok` 等临时文件。
- 涉及写台账/交接报告前，按用户全局规则先跑 `current_model.cmd --json` 检出模型。

## 参考

- `references/device-map.md`：设备完整地图（目录/挂载/端点/`fw_*` 协议与目标表/注入细节/已装文件 md5 基线/构建与源码位置/历史踩坑）。
- 源码与构建产物：`G:/a45-flash/panel/a40_panel.c`（面板 v4 源码，由 `ui_new/apply_ui.py` 从基线备份 + 片段拼装）、`G:/a45-flash/panel/a40_panel`（当前构建 7,930,756B md5 `f7e4e61f38f6a073b004479917a54d9a`，备份 `a40_panel.v4`）、`G:/a45-flash/panel/deploy/`（keyd 补丁、on_key_action.sh、remote_*.py）、`G:/a45-flash/web_backup_20261229/new/`（web 脚本与 api.sh）、`G:/a45-flash/wifi_cfw_backup/`（WiFi 修复脚本）。
