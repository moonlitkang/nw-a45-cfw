---
name: nw-a45-music-transfer
description: 给 Sony Walkman NW-A45（CFW 机）传音乐 / 放音乐。两条路：①电脑桥 8765 串流播放（不占设备空间，走 WiFi）；②把文件拷进设备 /contents/MUSIC（fs_upload）。适用于：搜歌点播、暂停/继续/拖动/音量、确认「播放器真的出声了」、往设备拷歌、查设备本地曲库、电脑桥不在线怎么起。触发词：A45、NW-A45、Walkman、放歌、点歌、传音乐、拷歌、串流、局域网音乐、a45_bridge、lan_play、8765。
agent_created: true
---

# NW-A45 传音乐 / 放音乐

设备 = Sony Walkman NW-A45（CFW，WiFi :8080，CGI `/cgi-bin/api.sh`，root）。
「传输音乐」在这里有两种含义，都支持：

| 方式 | 音乐在哪 | 占设备空间 | 怎么用 |
|---|---|---|---|
| **A. 串流播放（推荐）** | 留在电脑 | 不占 | 电脑桥 `a45_bridge.py`（:8765）把电脑曲库 ffmpeg 解码成 PCM，设备 `wget \| aplay` 直接出声 |
| **B. 拷进设备** | 设备 `/contents/MUSIC` | 占（设备只剩几 GB） | `upload` → `fs_upload`，单文件 ≤200MB，文件名只能 `A-Za-z0-9._-` |

统一入口：`scripts/a45_music.py`（纯标准库，本机用 native Windows Python 跑）：

```bash
PY="C:/Users/kang/.workbuddy-ai/binaries/python/versions/3.13.12/python.exe"
S="C:/Users/kang/.workbuddy-ai/skills/nw-a45-music-transfer/scripts/a45_music.py"

$PY $S find                          # 找设备（IP 随随机 MAC 漂移，自动扫 192.168.101.2-254:8080）
$PY $S status                        # 设备串流状态 + 面板 + 电脑桥是否在线
$PY $S songs "关键词" --limit 10       # 在电脑曲库搜歌（返回 12 位 hex 的 id）
$PY $S play --q "关键词"               # 搜歌并播放第一条
$PY $S play <12位id>                  # 按 id 播（元数据留空，不影响出声）
$PY $S pause | resume | stop
$PY $S seek 60                       # 跳到第 60 秒
$PY $S vol 80                        # 音量 1..120
$PY $S verify                        # ★ 以「播放器真有输出」为准：pcm RUNNING + hw_ptr 前进
$PY $S upload "D:/x/歌.mp3"           # 拷进设备 /contents/MUSIC（文件名自动转成 ASCII 安全名）
$PY $S local                         # 设备本地曲库统计（storage_stats）
$PY $S bridge                        # 电脑桥不在线时看怎么起
```

## 30 秒流程（串流放歌）

1. `$PY $S bridge` —— 确认电脑桥在线（应打印 `bridge ONLINE http://192.168.101.112:8765 ... songs=496`）。
   不在线：跑 `G:/a45-flash/lan_bridge/start_bridge.bat`，或 `python G:/a45-flash/lan_bridge/a45_bridge.py`（后台常驻计划任务名 `A45Bridge`）。
2. `$PY $S play --q "Mayoiuta"` —— 返回里 `state=playing`。
3. `$PY $S verify` —— 必须看到 `state: RUNNING` 且两次 `hw_ptr` 数值不同（在前进）+ `aplay` 进程在，才算真出声。
   只看到 `state=playing` 不算数：曾出现过状态是 playing 但 aplay 进程已死/设备被占的情况。

## 底层接口（要自己拼 HTTP 时看这里）

设备端（`http://<设备IP>:8080/cgi-bin/api.sh?cmd=...`，全部 GET，返回 JSON）：

| cmd | 参数 | 说明 |
|---|---|---|
| `lan_status` | — | `{"ok":true,"state":"playing\|paused\|stopped\|ended","playing":bool,"srv":"http://PC:8765","id":"<hex>","title":"","artist":"","dur":秒,"pos":秒,"vol":1..120,"sleep_left":0}` |
| `lan_play` | `srv=http://PC:8765` `id=<12位hex>` `title` `artist` `dur` | 起播：存混音器 → apply → `wget /api/pcm?id=..&start=0 \| aplay -D hw:0,1` |
| `lan_pause` | — | 停流，位置记在 `cur_offset`（**不还原混音器**） |
| `lan_resume` | — | 从 `cur_offset` 续播 |
| `lan_seek` | `pos=<秒>` | 播放中：重启流从 pos 开始；暂停中：只记位置 |
| `lan_stop` | — | 停流 + 还原混音器 |
| `lan_volume` | `val=1..120` | 写 `/data/a40_lan/vol`，播放中即时生效 |
| `lan_servers` / `lan_add_server` (`url`,`name`) / `lan_discover` | — | 服务器列表 / 手动加 / 扫网段找桥 |
| `lan_debug` | — | 文本：state、aplay/wget pid 与 ps |
| `lan_log` | — | `/data/a40_lan/lan.log` 末 60 行 |

设备状态文件都在 `/data/a40_lan/`：`cur_srv cur_id cur_title cur_artist cur_dur cur_offset cur_start state vol servers.txt`。
**别用 `lan_cache` 注入串去写 `cur_*`**（会把 `cur_id` 写成 `ab` 导致面板封面 404）。

电脑桥（`http://<电脑IP>:8765`）：
- `GET /api/ping` → `{"ok":true,"service":"a45-bridge","version":"1.3.0","name":"<主机名>","songs":496,"photos":7772,"scanning":false}`
- `GET /api/songs?q=&sort=&offset=&limit=` → `{"ok":true,"total":N,"songs":[{"id":"bacb4b148531","title":"","artist":"","album":"","dur":211.4,"ext":"flac","size":82998583}]}`
- `GET /api/pcm?id=<id>&start=<sec>` → 44.1kHz/16bit/立体声 raw PCM（设备 aplay 吃这个）
- `GET /api/stream?id=` 原始文件（Range）；`GET /api/cover?id=` 封面；`GET /api/browse?path=` 目录浏览；`GET /api/rescan` 重扫曲库
- 曲库目录在 `G:/a45-flash/lan_bridge/config.json` 的 `music_dirs`；加目录后重启桥或调 `/api/rescan`。

## 拷歌进设备（方式 B）

```bash
$PY $S upload "D:/tmp/track.flac"            # 默认 /contents/MUSIC
$PY $S local                                 # 看剩余空间/本地曲目数
```
- 上限：单文件 ≤200MB（`fs_upload` 硬限制）；目录只能是 `/contents/MUSIC`、`/contents/MUSIC/*`、`/var/a40_photos`、`/tmp`。
- 文件名只允许 `A-Za-z0-9._-`（中文/空格会被拒，脚本会自动替换成 `_`）。
- 拷完要刷新设备曲库（原厂 Walkman 应用下次扫描/重启生效；面板读的是电脑桥曲库，不受影响）。
- 空间紧张时把设备里的歌迁到电脑备份：`python C:/Users/kang/.workbuddy-ai/skills/nw-a45-remote-ops/scripts/a45_offload.py`（带 `--inv <清单>` `--dest <目录>` `--delete`，默认先干跑）。

## 坑（都是踩过的）

- **必须绕代理**：本机系统代理 `127.0.0.1:1081` 会把局域网请求搞成失败，脚本里已 `ProxyHandler({})`；自己写请求别忘了。
- **IP 会漂移**：设备 MAC 每次开机随机，IP 可能从 .209 变 .207/.208；`find` 或 `A45_HOST=<ip>` 指定。`scripts/.last_host` 自动缓存。
- **WiFi 会周期性掉线再自愈**（`reason=100`，`/tmp/a40_wifi/watch.sh` 10s 内重连）：请求超时/连不上先等 10-20 秒重试一次，不要立刻判死。
- **设备休眠**：面板关着且没流播放时 WiFi 可能进省电，第一次请求可能要等 1-3 秒；播放时 `wake_lock` 会顶住。
- **设备端 `rm` 是 toolbox**：在设备上跑脚本要 `/xbin/busybox rm -f`（写自定义脚本时注意）。
- **面板封面/曲目**：面板用桥的 `/api/cover?id=` 拉封面；设备 `cur_id` 被污染时会 `cover: none`，用 `lan_status` 看 `id` 是否正常 hex。
- **侧键打不开面板**：是 keyd 没拿到 `event4`（icx_key 侧键设备），守护脚本 `/system/etc/cfw_web/a40_keyd_guard.sh` 会自动修（见 `nw-a45-remote-ops` 技能）；也可以直接 `api.sh?cmd=panel_open` 远程开。

## 相关

- 远程运维/刷写/日志/截屏/面板：技能 `nw-a45-remote-ops`（`C:/Users/kang/.workbuddy-ai/skills/nw-a45-remote-ops/`）。
- 电脑桥源码：`G:/a45-flash/lan_bridge/a45_bridge.py`（README 同目录）。
- 设备端串流脚本：`/system/etc/cfw_web/a40_lan.sh`（仓库副本 `G:/a45-cfw-repo/device/a40_lan.sh`）。
