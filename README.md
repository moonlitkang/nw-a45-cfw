# NW-A45 CFW 改造套件（WiFi 远程控制 + 机内自绘面板 + 电脑桥）

Sony Walkman NW-A45（MT8590，官方固件 V1.10 + CFW 底座）的改造工程：让设备自己连 WiFi 上线，用浏览器/电脑/侧键就能控制，不再依赖 USB 线。

> 仅用于本人自有设备。刷机有风险，请先备份。仓库为 **private**，不含任何 WiFi 凭据、账号密码与本机路径配置。

## 组成

```
┌────────────────────────── 电脑 (Windows) ──────────────────────────┐
│  a45_bridge.py  :8765   HTTP 服务：音乐索引 / 相册索引 / PCM 转码流  │
│  (计划任务 A45Bridge 常驻，开机自启)                                 │
│  tools/remote_flash.py  远程刷写（发现设备 / 推文件 / 开关面板）      │
│  tools/a45_offload.py   把设备 /contents/MUSIC 逐文件校验迁出        │
└───────────────┬────────────────────────────────────────────────────┘
                │ 局域网 HTTP（无代理）
┌───────────────▼────────────── 设备 NW-A45 (root) ──────────────────┐
│  busybox httpd :8080  /cgi-bin/api.sh   （状态、文件、注入、fw_put） │
│  /system/etc/cfw_web/                                                │
│    api.sh           CGI 总入口（含 panel_* / fw_* / lan_cache / fs_*）│
│    a40_lan.sh       网络音乐播放（wget 拉 PCM → aplay -D hw:0,1）     │
│    a40_wifi.sh      WiFi 连接/守护（wpa_supplicant + udhcpc）         │
│    start_web.sh     拉起 httpd                                        │
│  /system/etc/cfw_web/wifi_boot_cfw.sh  开机自启 WiFi + 网络 watchdog  │
│  a40_panel          480x800 自绘面板（音乐页 / 相册页 / 网络状态）     │
│  a40_keyd + on_key_action.sh  侧键映射：打开/关闭面板                 │
└────────────────────────────────────────────────────────────────────┘
```

## 目录

| 路径 | 职责 |
|---|---|
| `device/api.sh` | 设备端 CGI 总入口：状态查询、`panel_toggle/open/close/status`、`fw_ping/fw_list/fw_put`（远程刷写：md5 校验 + 备份 + 原子替换 + 重启服务）、`lan_cache`（旧设备引导注入）、`fs_download/fs_upload/fs_delete`、`lan_play/pause/seek/stop/volume`、`storage_stats` |
| `device/a40_lan.sh` | 局域网播放：`wget <bridge>/api/pcm?...` → fifo → `aplay -D hw:0,1 -t raw -f S16_LE -c 2 -r 44100`，状态落盘 `/data/a40_lan/*`，播完自动恢复混音器 |
| `device/a40_wifi.sh` | WiFi 上线与守护（修过 insmod 路径；`ensure_wpa_conf` 只写骨架，凭据由设备端单独配置，不入库） |
| `device/wifi_boot_cfw.sh` | 开机自启 WiFi + 网络 watchdog（`H:/CFW/custom_boot.sh` 调用） |
| `device/start_web.sh` | 启动 busybox httpd 8080 |
| `device/a40_keyd_guard.sh` | keyd 输入守护：保证 `a40_keyd` 同时持有 `event0`（电源键）与 `event4`（icx_key 侧键）；冷启动 keyd 抢跑只拿到 event0 会导致 HOLD+PREV+NEXT 打不开面板，本守护每 20s 巡检并重启 keyd |
| `panel/a40_panel.c` | 机内面板（480x800，异步渲染 + 自检通道）：音乐列表/点歌/暂停/切歌/音量、相册（7772 张，旋转/放大/缩小/幻灯片）、电源键熄亮屏、退出二次确认、单实例守卫 |
| `panel/qsg_guard.c/.h` | QSG（高通车载图形）系统调用保护层 |
| `panel/deploy/on_key_action.sh` | 侧键动作：关闭旧面板（SIGTERM + 最多等 4s 完整清理）再拉起新面板 |
| `panel/gen_panel_font.py` | 由字库生成 `a40_panel_font.h`（生成物 35MB，不入库，构建前自行生成） |
| `panel/panel_selftest.py` | 面板全流程自测（33 项，走设备 httpd，不依赖 USB） |
| `bridge/a45_bridge.py` | 电脑桥 v1.2.0：`/api/ping`、`/api/songs`、`/api/photos`、`/api/pcm?id=&start=`（按需转码/切流）、`/api/cover`；启动时扫描 `192.168.101.150-230:8080` 找到播放器并上报自身地址 |
| `bridge/config.example.json` | 配置模板（`music_dirs` / `photo_dirs`，真实 `config.json` 不入库） |
| `tools/remote_flash.py` | 设备发现（写 `.last_host`）、状态、开关面板、`push <target> --restart` |
| `tools/remote_exec.py` | `lan_cache` 注入通道（旧设备没装新版 api.sh 时用） |
| `tools/remote_deploy.py` | 批量部署辅助 |
| `tools/a45_offload.py` | 把设备 `/contents/MUSIC` 按清单（size+md5）迁出到本地并校验，可选 `--delete`，支持断点续传 |
| `tools/SKILL.md` | 给 agent 用的操作技能说明（发现/刷写/排障） |
| `tools/a45_music.py` | 传音乐/放音乐 CLI：搜歌点播（电脑桥串流）、暂停/继续/拖动/音量、`verify` 以 ALSA RUNNING+hw_ptr 为准、`upload` 拷歌进 `/contents/MUSIC` |
| `tools/SKILL_music_transfer.md` | 「传音乐」技能说明（给其他会话用） |
| `docs/项目交接报告.md` | 工程交接记录（架构、踩坑、验收证据） |

## 编译

工具链：zig（`zig cc` 交叉编译到 musl，静态链接）。

```bash
# 1) 生成字体头（仓库不含 35MB 的 a40_panel_font.h）
python panel/gen_panel_font.py          # 输出 panel/a40_panel_font.h

# 2) 面板（ARM，设备用）
zig cc -target arm-linux-musleabihf -static -mcpu=cortex_a7+neon -O2 \
       -o a40_panel panel/a40_panel.c panel/qsg_guard.c

# 3) 面板（Windows 宿主预览，调试 UI）
zig cc -DPANEL_HOST_PREVIEW -target x86_64-windows-gnu -O2 \
       -o panel_preview.exe panel/a40_panel.c
```

## 部署与运行

```bash
# 电脑桥：复制配置后启动（或注册为计划任务 A45Bridge，pythonw -u 常驻）
copy bridge\config.example.json bridge\config.json    # 填 music_dirs / photo_dirs
python bridge/a45_bridge.py                           # 默认 8765

# 发现设备（IP 随随机 MAC 漂移，会扫 192.168.101.1-254:8080 并写 .last_host）
python tools/remote_flash.py discover
python tools/remote_flash.py status
python tools/remote_flash.py panel on

# 远程推送文件（设备端 md5 校验 + 备份到 /data/a40_fw/backups/ + 原子替换）
python tools/remote_flash.py push panel --restart panel
python tools/remote_flash.py push api
```

设备端要求：root、busybox httpd 8080（`/cgi-bin/api.sh`）、`/system/etc/cfw_web/` 下的脚本。所有本机 HTTP 访问必须绕过系统代理（脚本已内置 `ProxyHandler({})`）。

## 验证（2026-12-30 实测）

### 1. 面板全流程自测 `panel_selftest.py` — 33/33 通过（不插线）

覆盖：打开面板 → 相册全量加载（7772 张）→ 下一张 / 旋转 / 放大 / 缩小 / 上一张 → 幻灯片开关 + 4s 自动翻页 → 退出二次确认 → 音乐页全部歌曲列表 → 点歌 / 暂停 / 继续 / 下一曲 / 上一曲 / 音量± → 电源键熄屏/亮屏 → 侧键 `open_menu` 关闭（走完整清理）→ `panel_toggle` 重新打开。

- 点按反馈延迟（面板日志 `ui feedback Nms`）：**max 126 ms / avg ~30 ms**（要求 < 500 ms）。
- 插线（ADB 通道）与不插线（WiFi 通道）各跑一轮，均 33/33。

### 2. 音乐「播放器真有输出」判定（以 ALSA/DAC 为准，不看界面状态）

- `ps`：`/system/bin/aplay` 存活，`busybox wget` 拉流进程存活。
- `/proc/asound/card0/pcm1p/sub0/status`：`state: RUNNING`、`delay: 22052`（缓冲满、无欠载）、`hw_ptr` 按 44100 帧/秒推进（5s 增量 220520，2s 增量 88208）。
- `hw_params`：`S16_LE 2ch 44100`；`/tmp/a40_lan/aplay.err`、`wget.err` 均 0 字节；dmesg `input_fs = 21, output_fs = 21`。
- 混音器：`Master Switch=on`、`Master Volume=100`、`output device=1(headphone)`、`headphone amp=1`、各路 mute=off。
- 播完自动切下一曲：实测尾部 seek 后自动 `lan_play` 下一首成功。

### 3. 真机不插线重启自愈

`cmd=reboot` 后全程不插线：设备自动重新连上 WiFi（IP 从 `.207` 漂到 `.208`，由 discover 自动找回）、8080 可用、`usb_online=0`、`contents_mounted=true`、面板可由 `panel_toggle` 拉起。

### 4. 插线 / 不插线 差异

| 项 | 插 USB 线 | 拔线（WiFi 独立运行） |
|---|---|---|
| 网络 / 8080 / 面板 | 正常 | 正常（主路径） |
| ADB | 可用（需开机 0B8B 窗口抓取） | 不可用 |
| 设备存储枚举 | MTP `VID_054C&PID_0C71`，`/contents` 不挂载 | `/contents` 自动挂回，`local_music` 可见 |
| `lan_cache` 注入 | 被拒（存储被 USB 占用） | 可用 |
| `fs_upload/fs_download` 对 `/contents` | 失效 | 正常 |
| 面板串流播放 | 正常 | 正常 |

## 已知注意事项

- **ADB 会话坑**：经 `adb shell` 启动的后台进程会随 adb 会话退出被连带杀掉（`setsid`/子 shell 都无效）；要重启面板请走设备自身 httpd 的 `panel_toggle`。
- **IP 漂移**：设备随机 MAC，重启后 IP 可能变化；`remote_flash.py discover` 会重新写入 `.last_host`，桥启动时也会扫描 `192.168.101.150-230`。
- **系统代理**：本机系统代理会让 `127.0.0.1` / 局域网探活误报失败，所有脚本都显式绕代理。
- **设备休眠 / WiFi 掉线**：长时间大文件传输期间设备可能休眠或掉线，`a45_offload.py` 会等待设备回来再续传；必要时需要按键唤醒设备。
- **`/contents` 路径含 `..` 的文件**：`fs_download` 校验会拒绝，`a45_offload.py` 走设备端 `/tmp` 符号链接绕行。
- **安全**：8080 的 `api.sh` 是 root 权限且 `lan_cache` 可注入 shell 命令，**只应在可信家庭局域网使用，切勿暴露到公网**。`fw_put` 会先备份到 `/data/a40_fw/backups/`，出问题可用备份回滚。

## 已知限制 / 待办

- 相册/音乐依赖电脑桥常驻（`A45Bridge` 计划任务），桥没起时面板只显示状态不能播放。
- `a40_offload.py` 迁出完成后需复核 `offload_report.json` 的 `verified/deleted` 与设备 `storage_stats`。
- 未决：`fw_system_ro` 根因、类 OS launcher、`remote_deploy.py` 上传名与 `/tmp/a40_panel` 冲突。
