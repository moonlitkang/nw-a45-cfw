---
name: nw-a45-remote-ops
description: 远程操作与刷写 Sony Walkman NW-A45 CFW 设备（无需 USB/ADB，走 WiFi 8080）。适用于：发现设备 IP、开关/查询机内自绘面板 a40_panel、远程推送并替换 a40_panel / a40_keyd / api.sh / a40_*.sh / WiFi 脚本、读取设备日志与按键事件、截屏、排查侧键组合（HOLD ON + 上一曲+下一曲）失效、WiFi 开机自启失败、设备掉线。触发词：A45、NW-A45、Walkman、a40_panel、a40_keyd、面板打不开、远程刷写、fw_put、lan_cache、8080 面板、设备日志、keyd。
agent_created: true
---

# NW-A45 远程运维与刷写

Sony Walkman NW-A45（MT8590，官方 V1.10 底座 + CFW）的远程操作技能：设备跑着 busybox httpd（端口 8080，CGI `/cgi-bin/api.sh`，root 权限），只要 WiFi 在线就能远程读状态、开关面板、推文件、重启服务，**不需要 USB/ADB**。

## 30 秒上手

所有脚本在 `scripts/`，用本机 native Windows Python 跑（`C:/Users/kang/.workbuddy-ai/binaries/python/versions/3.13.12/python.exe`）。访问设备必须绕系统代理（脚本已内置 `ProxyHandler({})`）。

```bash
# 1. 找设备（IP 会因随机 MAC 漂移；扫 192.168.101.1-254:8080，结果写入 .last_host）
python scripts/remote_flash.py discover

# 2. 看面板状态 / 看设备支持哪些远程刷写目标
python scripts/remote_flash.py status
python scripts/remote_flash.py list          # 需要设备已装新版 api.sh（含 fw_* 命令）

# 3. 开关面板（面板是 480x800 fb0 自绘：音乐页 + 电脑相册页 + 网络状态）
python scripts/remote_flash.py panel on|off|toggle|status

# 4. 远程推文件（POST 二进制，设备端校验 md5、备份到 /data/a40_fw/backups/、原子替换、可重启服务）
python scripts/remote_flash.py push keyd --restart keyd
python scripts/remote_flash.py push panel --restart panel
python scripts/remote_flash.py push api
python scripts/remote_flash.py push wifi            # 修 insmod 路径的 a40_wifi.sh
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

原理：`GET /cgi-bin/api.sh?cmd=lan_cache&srv=<urlencoded "http://x' ; <CMD> ; '">&id=ab&title=t&artist=a&ext=mp3`。`CMD` 里不要用单引号（用双引号或无引号），`&` `>` 等让 urlencode 处理；脚本会自动 URL 编码。注意 `/tmp` 是 32MB tmpfs，`fs_list` 列不出点文件（脚本用非点文件名 `rx.sh` / `rx.out` / `rx.done`）。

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

## 面板全流程自测与当前基线（2026-12-30）

`G:/a45-cfw-repo/panel/panel_selftest.py`（工作区副本 `C:/Users/kang/WorkBuddy AI/2026-12-28-00-06-12/panel_selftest.py`）：走设备 httpd（`cmd=panel_toggle` 开面板、`cmd=lan_cache` 注入 `/tmp/a40_panel/cmd` 模拟触摸/电源键）跑 33 项全流程，**不依赖 USB/ADB**。

```bash
# 不插线（默认）：WiFi 通道注入，重开面板走 cmd=panel_toggle
python G:/a45-cfw-repo/panel/panel_selftest.py
# 插线（ADB 通道）：A45_ADB 指定 adb.exe，SELFTEST_ADB=1 强制全走 adb
set A45_ADB=G:/a45-build/platform-tools/adb.exe && set SELFTEST_ADB=1 && python G:/a45-cfw-repo/panel/panel_selftest.py
```

- 覆盖：相册全量加载（7772 张）→ 下一张/旋转/放大/缩小/上一张 → 幻灯片开/关+4s 自动翻页 → 退出二次确认 → 音乐页列表 → 点歌/暂停/继续/下一曲/上一曲/音量± → 电源键熄/亮屏 → `open_menu` 关闭（走完整清理）→ `panel_toggle` 重开。点按反馈看面板日志 `ui feedback Nms`（实测 max 126ms / avg ~30ms，要求 <500ms）。
- **传输键有 400ms 防连点锁**（`last_action`），自测里传输键之间 sleep 0.55s；`do_next/do_prev/do_toggle_play` 开头会 `read_lan_state(st)` 取盘上最新状态（修复「刚点歌 1s 内点暂停误发 lan_play」「连点下一曲不动」）。
- **当前设备基线（2026-12-30）**：`a40_panel` **7,775,656B md5 `ce43c4ab414b8e81fa33f22c98be4b6b`**（+状态新鲜度、`main: enter`、单实例守卫等待旧实例退出、`slide on/off`、`exit armed/confirmed` 日志）；`on_key_action.sh` **7093B md5 `5abfbeb6183b1c2d0c7a191ebfcc3283`**（`open_menu` 关闭旧面板改 SIGTERM 轮询最多 4s，等完整清理再拉起，实测 `waited=1000ms`）。
- **重要坑：经 `adb shell` 启动的后台进程会随 adb 会话退出被连带杀掉**（`setsid`、子 shell、`setsid sh -c` 实测全 DEAD；会话里垫 `sleep 0.6` 才活）。所以自测/远程重开面板一律走设备自身 httpd 的 `cmd=panel_toggle`（与网页控制台同一条路）；`open_menu` 经 adb 注入时在命令后拼 `; sleep 0.6` 让面板 fork 出来。
- Windows 下 `adb shell "<cmd>"` 若报 `C:/Program: not found`（MSYS 路径转换），命令前加 `true; ` 规避。
- 当前面板源码/构建/自测/仓库：`G:/a45-cfw-repo`（GitHub private `moonlitkang/nw-a45-cfw`），本地工作副本仍在 `G:/a45-flash/panel`、`G:/a45-flash/lan_bridge`。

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
- **面板网络状态**：新版 `a40_panel` 音乐页顶栏显示 IP/「WiFi 未连接」+「电脑桥在线/离线/检测中」，相册页显示「桥在线/离线/检测中/无WiFi」。电脑桥是 PC 上的 `a45_bridge.py`（端口 8765，`/api/ping`）。

## 故障排查决策表

| 现象 | 先查 | 处理 |
|---|---|---|
| 侧键组合不开面板 | `/tmp/a40_key_events.log` 有无 35/105/106；`/tmp/a40_keyd.log` 有无 `open_panel` | 有按键无 open_panel → keyd 是坏的（md5 `9bab…`）→ `push keyd --restart keyd` |
| 面板打不开 | `cmd=panel_status` | `panel toggle`；仍失败看 `/tmp/a40_panel.log` |
| `fw_ping` 返回 unknown command | 设备 api.sh 是旧版 | 用 `remote_deploy.py deploy` 或注入通道把新 api.sh 推上去 |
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
- 源码与构建产物：`G:/a45-flash/panel/a40_panel.c`（面板源码，含 110×110 封面 + 文件夹浏览）、`G:/a45-flash/panel/a40_panel`（新构建 7,741,272B md5 `76408f82…`）、`G:/a45-flash/panel/deploy/`（keyd 补丁、on_key_action.sh、remote_*.py）、`G:/a45-flash/web_backup_20261229/new/`（web 脚本与 api.sh）、`G:/a45-flash/wifi_cfw_backup/`（WiFi 修复脚本）。
