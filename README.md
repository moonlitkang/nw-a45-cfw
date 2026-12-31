# NW-A45 CFW 改造套件（WiFi 远程控制 + 机内自绘面板 v4 + 电脑桥）

Sony Walkman NW-A45（MT8590，官方固件 V1.10 + CFW 底座）的改造工程：让设备自己连 WiFi 上线，用浏览器/电脑/侧键/机内触摸面板控制，不再依赖 USB 线。

> 仅用于本人自有设备。刷机有风险，请先备份。仓库已公开，**不含任何 WiFi 凭据、账号密码与本机路径配置**（设备端 WiFi 凭据单独存放在设备的 wpa_supplicant.conf，不入库）。

## 组成

```
┌────────────────────────── 电脑 (Windows) ──────────────────────────┐
│  a45_bridge.py  :8765   HTTP 服务：音乐索引 / 相册索引 / PCM 转码流  │
│  tools/remote_flash.py  远程刷写（发现设备 / 推文件 / 开关面板）      │
│  tools/remote_exec.py   远程执行（自动发现 IP / 快速注入 / 跑脚本）   │
│  tools/a45_offload.py   把设备 /contents/MUSIC 逐文件校验迁出        │
└───────────────┬────────────────────────────────────────────────────┘
                │ 局域网 HTTP（无代理）
┌───────────────▼────────────── 设备 NW-A45 (root) ──────────────────┐
│  busybox httpd :8080  /cgi-bin/api.sh   （状态、文件、注入、fw_put） │
│  /system/etc/cfw_web/                                                │
│    api.sh           CGI 总入口（panel_* / fw_* / lan_cache / fs_*）  │
│    a40_lan.sh       网络音乐播放（wget 拉 PCM → aplay -D hw:0,1）     │
│    a40_wifi.sh      WiFi 连接/守护（wpa_supplicant + udhcpc）         │
│    a40_keyd_guard.sh 开机守护：keyd + httpd + 拉起 a40_ui_guard      │
│    a40_ui_guard.sh  界面守护：ui_mode=panel 时保持面板作为主界面      │
│    start_web.sh     拉起 httpd（带重试幂等检查）                      │
│  a40_panel          480x800 自绘面板 v4（底部导航四页 + 精确电量）    │
│  a40_keyd + on_key_action.sh  侧键映射：打开/关闭面板、切回原生       │
└────────────────────────────────────────────────────────────────────┘
```

## 机内面板 v4（2026-12-31 全新重做）

- **底部手机式导航**：播放 / 曲库 / 照片 / 设置（不再用顶部页签）
- **播放页**：240×240 大封面（电脑桥实时取原图）、居中歌名/歌手、可拖动进度条（松手跳转）、大圆钮上一曲/播放暂停/下一曲、音量滑块（点/拖直接调）
- **曲库页**：目录/全部 分段切换、返回上级、扁平列表（细分隔线、时长右对齐、当前曲红条高亮）、上下惯性抛动、后台异步加载不卡界面
- **照片页**：照片按 480×528 视口完整呈现（桥按 `w/h` 出图，不再被控制条遮挡），独立信息行（张数 + 加载中/幻灯片中/旋转·缩放徽标）+ 两行大按钮（上一张/幻灯片/下一张/旋转/放大/缩小）；1x 时左右滑动切图；**放大（150%/200%）= 整幅放大 + 视口平移**——拖动即平移查看画面任意区域（放大帧 720×792/960×1056，面板内直接移动窗口，不重新请求），轻点画面切换缩放倍率，1x 时轻点无动作、拖动才切图；**双层预取秒开**——桥端看过一张后台解码相邻两张、面板端双槽预取前后两张到本地文件（frame_pf0/1.raw），前后切换都直接读本地不走网络；传输走 RGB565（2 字节/像素比 RGB888 减半：1x ~507KB、200% ~2.0MB、封面 ~115KB），面板端逐行展开回 32 位像素，肉眼几乎无差
- **设置页**：32 项按场景分组（播放与音频 / 音效 / 降噪与环境声 / 电池与充电 / 性能与调度 / 界面与按键）：iOS 式绿色开关、胶囊值+箭头枚举、整行滑块；**竖向手势永远滚动、横向才拖滑块**（修复旧版滑块行“没法往下抛”）
- **精确电量**：状态栏电池图标 + 整数百分比；设置页「电池与充电」组显示精确电量%、**电压到 mV（3.759 V）**、供电状态（充电中/放电中/未充电/已充满）、电源连接（USB/充电器/电池）、按耗电速率估算可用时间
- **替代索尼原生界面**：`/data/a40_feat/ui_mode` = `panel` 时，`a40_ui_guard.sh` 看门狗让面板成为主界面（崩溃 3 秒内自动拉起、开机自动启动并等 WiFi 就绪再加载曲库）；设置页有开关与「切回索尼原生界面」按钮，长按电源键 1.2 秒也切回原生；切回后看门狗不会强行再拉起
- **侧键**：面板在前台时独占 `icx_key`：音量±调本播放器音量、播放键切播放/暂停、上一曲/下一曲切歌；HOLD 开关 = 物理锁键（开启时面板启动提示“HOLD 已开启：侧键锁定”）
- **流畅度**：封面/曲库/照片全异步下载；进度条与状态栏局部重绘 + 局部刷屏；32bpp 快速刷屏通道；实测（设备端 `perf` 日志）渲染 avg 1–8ms、刷屏 avg 1–15ms（旧版整帧同步刷新约 20–40ms 且含同步 wget 卡顿）
- **省电与熄屏（v4.1 修正）**：面板运行期间全程持有 wake_lock——**熄屏只关背光、系统不休眠**，点屏或按任意键立即点亮（旧版熄屏释放 wake_lock 导致系统挂起、触摸收不到，只能按电源键）；自动熄屏时长在设置页「自动熄屏」可选 关闭/1/3/5/10 分钟（默认 5 分钟，存 `/data/a40_feat/panel_autobl`），**播放音乐/幻灯片放映/加载中绝不自动熄屏**
- **图标修正（v4.2）**：上一曲 |◀、播放 ▶、下一曲 ▶| 三角方向与竖条位置全部重画（旧版上一曲显示成 ▶、下一曲显示成 ◀|、暂停态播放键显示成 ◀）

## 目录

| 路径 | 职责 |
|---|---|
| `device/api.sh` | 设备端 CGI 总入口：状态查询、`panel_toggle/open/close/status`、`fw_ping/fw_list/fw_put`（远程刷写：md5 校验 + 备份 + 原子替换 + 重启服务）、`lan_cache`（引导注入）、`fs_download/fs_upload/fs_delete`、`lan_play/pause/seek/stop/volume`、`live_control`（nc_mode/asm_mode/gain/lowlat/dac_direct/nc_expert/set_kv/cpu_policy/stc_toggle，GET 查询串亦可）、`screenshot`、`reboot`、`storage_stats` |
| `device/a40_lan.sh` | 局域网播放：`wget <bridge>/api/pcm?...` → fifo → `aplay -D hw:0,1 -t raw -f S16_LE -c 2 -r 44100`，状态落盘 `/data/a40_lan/*`，播完自动恢复混音器；暂停态也即时响应音量 |
| `device/a40_wifi.sh` | WiFi 上线与守护（修过 insmod 路径；凭据由设备端单独配置，不入库） |
| `device/wifi_boot_cfw.sh` | 开机自启 WiFi + 网络 watchdog |
| `device/start_web.sh` | 启动 busybox httpd 8080（幂等检查带 3 次重试，避免忙碌时误判重复拉起） |
| `device/a40_keyd_guard.sh` | 开机守护：保证 `a40_keyd` 同时持有 `event0`+`event4`；巡检 httpd 存活；启动 `a40_ui_guard.sh` |
| `device/a40_ui_guard.sh` | 界面守护：`ui_mode=panel` 且确认面板未运行（连续 2 次巡检）才直接拉起二进制（不做 toggle，避免与刷写重启撞车）；同时巡检 httpd |
| `device/a40_tools.sh` | `lan_cache` 注入、`fs_upload`（白名单含 `/tmp` 及子目录）、按键/截图等工具命令 |
| `panel/a40_panel.c` | 机内面板 v4 源码（单文件）：数据加载/异步下载/触摸状态机/四页渲染/设置/电量/自检通道 `sim_poll`（`tap`/`drag`/`swipe`/`setscroll`/`libscroll`/`ensure_row`/`batinfo`/`info`/`wake`/`pwr`/`pwrlong`） |
| `panel/qsg_guard.c/.h` | QSG（高通车载图形）系统调用保护层 |
| `panel/deploy/on_key_action.sh` | 侧键动作：`open_menu` 关闭旧面板（SIGTERM + 最多等 4s 完整清理）再拉起，并同步 `ui_mode` |
| `panel/gen_panel_font.py` | 由字库生成 `a40_panel_font.h`（生成物 ~35MB，不入库，构建前自行生成；改中文文案后必须重跑） |
| `panel/panel_selftest.py` | 面板全流程自测（55 项断言，纯 WiFi HTTP，自动发现 IP） |
| `bridge/a45_bridge.py` | 电脑桥：`/api/ping`、`/api/songs`、`/api/browse`、`/api/photos`、`/api/pcm`、`/api/cover`（`raw=1&size=N` 任意尺寸）、`/api/photo?frame=1&w=&h=`（按面板视口尺寸出图，v4.1）+ 相邻照片后台预取（切图秒开）；`fmt=565` 出 RGB565（传输减半） |
| `bridge/config.example.json` | 配置模板（`music_dirs` / `photo_dirs`，真实 `config.json` 不入库） |
| `tools/remote_flash.py` | 设备发现（写 `.last_host`）、状态、开关面板、`push <target> --restart`（目标含 panel/keyd/api/lan/tools/guard/uiguard/start_web/on_key/...） |
| `tools/remote_exec.py` | 远程执行助手：自动发现 IP（`A45_HOST`/`A45_SUBNET` 可覆盖）、`run/inject/get/upload/find`；假地址用 `127.0.0.1:9` 秒拒，避免旧版 ~20s DNS 超时 |
| `tools/remote_deploy.py` | 批量部署辅助 |
| `tools/a45_offload.py` | 把设备 `/contents/MUSIC` 按清单（size+md5）迁出到本地并校验，可选 `--delete` |
| `tools/a45_music.py` | 传音乐/放音乐 CLI：搜歌点播（电脑桥串流）、暂停/继续/拖动/音量、`verify` 以 ALSA RUNNING+hw_ptr 为准、`upload` 拷歌进 `/contents/MUSIC` |
| `tools/SKILL.md` / `tools/SKILL_music_transfer.md` | 给 agent 用的操作技能说明 |
| `docs/项目交接报告.md` | 工程交接记录（架构、踩坑、验收证据） |
| `docs/screenshots/` | 真机验收截图（player/library/photos/settings） |

## 编译

工具链：zig（`zig cc` 交叉编译到 musl，静态链接）。

```bash
# 1) 生成字体头（仓库不含 ~35MB 的 a40_panel_font.h；改中文文案后重跑）
python panel/gen_panel_font.py

# 2) 面板（ARM，设备用）
zig cc -target arm-linux-musleabihf -static -mcpu=cortex_a7+neon -O2 \
       -o a40_panel panel/a40_panel.c panel/qsg_guard.c

# 3) 面板（Windows 宿主预览 + 排版/手势自检）
zig cc -DPANEL_HOST_PREVIEW -target x86_64-windows-gnu -O2 \
       -o panel_preview.exe panel/a40_panel.c
./panel_preview.exe --preview out.bmp --page 0|3|1|2 [--scroll N]
./panel_preview.exe --layoutcheck      # 45 项：墨迹盒零重叠（含照片页）+ 手势回归
```

## 部署与运行

```bash
# 电脑桥：复制配置后启动
copy bridge\config.example.json bridge\config.json    # 填 music_dirs / photo_dirs
python bridge/a45_bridge.py                           # 默认 8765

# 发现设备（IP 随随机 MAC 漂移，重启后自动重新发现）
python tools/remote_flash.py discover
python tools/remote_flash.py status

# 远程推送（设备端 md5 校验 + 备份 /data/a40_fw/backups/ + 原子替换）
python tools/remote_flash.py push panel --restart panel
python tools/remote_flash.py push api
python tools/remote_flash.py push guard      # 需重启守护生效：见 docs
python tools/remote_flash.py push uiguard

# 开启「面板替代原生界面」（写 /data/a40_feat/ui_mode = panel）
python tools/remote_exec.py run <<< 'echo panel > /data/a40_feat/ui_mode'
```

设备端要求：root、busybox httpd 8080（`/cgi-bin/api.sh`）、`/system/etc/cfw_web/` 下的脚本。所有本机 HTTP 访问必须绕过系统代理（脚本已内置 `ProxyHandler({})`）。

## 验证（2026-12-31 实测）

### 1. 宿主自检 `--layoutcheck` — 45/45 通过

- 按真实字库墨迹盒检查四页所有可见文字/控件互不重叠、不越出容器与屏幕（含照片页：视口 480×528 恰好被桥出图填满、信息行与两行按钮互不遮挡）
- 手势回归：设置页滑块行上**竖向拖动=滚动且不改值**、横向拖动=改值；上下快抛惯性方向正确；按住 300ms 再抬手不误抛；底部导航切页

### 2. 真机全流程自测 `panel_selftest.py` — 55/55 通过（纯 WiFi，不插线）

覆盖：精确电量读取并与内核节点比对 → 暂停/继续/下一曲/上一曲 → 拖动进度条 seek → 拖动音量条 → 切曲库/全部歌曲（异步加载 496 首）→ 快抛惯性 → 照片页（下一张/上一张/放大/缩小/幻灯片开关/旋转四连击回正）→ **熄屏与点亮**（熄屏后背光 0、wake_lock 仍持有、点屏立即点亮且该次点击被吞掉不触发控件）→ 切设置/滑块行快抛 → CA 开关写盘并还原 → 四页真机截图像素核验。

- **UI 反馈延迟**（`ui feedback Nms`，点按→绘制+刷屏完成）：**max 36 ms / avg ~20 ms**（要求 < 200 ms）
- **帧耗时**（`perf` 日志）：整帧渲染 avg 1–8ms、刷屏 avg 1–15ms；局部重绘（进度条 82 行 / 状态栏 44 行）更省

### 3. 真机不插线重启自愈（2026-12-31 两次实测）

`cmd=reboot` 后全程不插线：设备 24–34 秒回到局域网（IP 每次漂移，自动重新发现）→ 开机脚本自动连 WiFi（~33s）→ `a40_ui_guard` 自动拉起面板 → 面板等待 WiFi 就绪（实测 22.5s）后自动加载 496 首歌/曲库/封面 → `panel_status: open`、`ui_mode=panel`。无需任何手动操作。

### 4. 音乐「播放器真有输出」判定（以 ALSA/DAC 为准，不看界面状态）

- `ps`：`/system/bin/aplay` 存活，`busybox wget` 拉流进程存活
- `/proc/asound/card0/pcm1p/sub0/status`：`state: RUNNING`、`hw_ptr` 按 44100 帧/秒推进
- 混音器：`Master Switch=on`、`output device=1(headphone)` 等路由正常

## 已知注意事项

- **IP 漂移**：设备随机 MAC，**每次重启 IP 都会变**；`remote_exec.py` / `remote_flash.py` 均自动发现并缓存 `.last_host`。
- **系统代理**：本机系统代理会让 `127.0.0.1` / 局域网探活误报失败，所有脚本都显式绕代理。
- **设备休眠**：面板关闭且无播放时 WiFi 会掉线（正常省电行为）；`ui_mode=panel` 时面板常驻并持有 wake_lock，熄屏 180s 后释放让 CPU 休眠（播放中 `a40_lan` 自带 wake_lock）。
- **看门狗与刷写**：`remote_flash.py push panel --restart panel` 与 api `panel_open` 已改为**直接拉起二进制**（不再走 toggle），`ui_guard` 连续两次确认才拉起，避免重启撞车。
- **设置项持久化**：`set_kv` 类写 `/contents/CFW/feat_settings.txt`（回退 `/data/a40_feat/`）；`ui_mode` 在 `/data/a40_feat/ui_mode`。
- **`api.sh` 的 `live_control`**：`nc_expert` 支持 GET 查询串（2026-12-31 修复，面板滑块依赖此通路）；混音 `numid=2` 是只读状态位，NC 模式实际由 `numid=1` 决定。
- **安全**：8080 的 `api.sh` 是 root 权限且 `lan_cache` 可注入 shell 命令，**只应在可信家庭局域网使用，切勿暴露到公网**。`fw_put` 会先备份到 `/data/a40_fw/backups/`。

## 已知限制 / 待办

- 相册/音乐/封面依赖电脑桥常驻（本机计划任务被安全策略禁止创建，需手动运行 `start_bridge.bat` 或加入启动文件夹）。
- 设备电量计只暴露整数百分比；电压可到 mV，剩余时间按耗电速率估算（需耗电 ≥1% 且间隔 ≥10 分钟才出结果）。
- 未决：`fw_system_ro` 根因、类 OS launcher、`remote_deploy.py` 上传名与 `/tmp/a40_panel` 冲突。
