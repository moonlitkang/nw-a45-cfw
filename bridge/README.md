# A45 局域网音乐/相册桥（a45_bridge.py）

在电脑上运行的小型 HTTP 服务：把电脑上的歌曲与照片共享给 Sony NW-A45（无需拷贝到播放器）。

## 快速开始（本机）

- 双击桌面 **`A45启动局域网音乐桥.bat`**，或直接双击 **`A45打开WiFi网页控制台.bat`**（会自动在后台拉起音乐桥）。
- 打开 Walkman 控制台 → **局域网音乐** / **相册幻灯片** 页。
- 手机、平板、其他电脑浏览器访问 `http://<播放器IP>:8080/` 同样可以点歌、看相册幻灯片。

## 工作原理

- 音乐：播放器通过 WiFi 向本桥请求 `/api/pcm?id=...`，桥用 ffmpeg 实时解码为 44.1kHz/16bit 立体声 PCM，
  播放器端 `wget | aplay -D hw:0,1` 直接送入 CXD3778GF DAC 出声。原文件留在电脑，不占 Walkman 空间。
- 照片：桥用 Pillow 生成缩略图（缓存到 `thumbs/`），相册页在浏览器里全屏浏览/幻灯片/全屏展示。
- 自动注册：桥启动时扫描 `192.168.101.150-230:8080` 找到播放器并把自身地址写入服务器列表；之后每 30 秒只对已知播放器 IP 做一次轻量检查，仅在播放器重启换 IP 时才重新扫描（UDP 广播默认关闭，避免无谓唤醒 WiFi）。
- 索引缓存：`index_music.json` / `index_photos.json`，首次扫描后再次启动只需 1-2 秒。

## 配置（config.json）

```json
{
  "port": 8765,
  "music_dirs": ["F:\\mucia", "F:\\CloudMusic", "..."],
  "photo_dirs": ["E:\\DCIM", "G:\\照片归档", "..."],
  "min_duration": 20.0,
  "min_size": 204800,
  "ffmpeg": "",
  "subnet_prefix": "192.168.101."
}
```

- 增删音乐/照片文件夹后重启桥，或在控制台「工具箱 → 重扫音乐桥」。
- `min_duration` 会过滤掉短于 20 秒的音效文件；`min_size` 过滤过小文件。
- ffmpeg 自动在 `E:\nraw\ffmpeg.exe` 等位置查找，也可在 `ffmpeg` 字段写绝对路径。

## 其他电脑也共享歌曲

1. 把整个 `lan_bridge` 文件夹复制到另一台电脑（需安装 Python 3 + `mutagen`、`Pillow` 以及 ffmpeg）。
2. 修改那台电脑的 `config.json` 中的 `music_dirs` / `photo_dirs`（首次运行会自动探测常见音乐/照片目录）。
3. 在那台电脑运行 `python a45_bridge.py`。
4. 回到控制台「局域网音乐」点「自动发现局域网音乐桥」，或手动添加 `http://<那台电脑IP>:8765`；
   页面顶部会出现多个服务器标签，点选即可切换曲库。相册页的「照片服务器」下拉框同样可选。

## API 摘要

- `GET /api/ping` `/api/status` `/api/rescan`
- `GET /api/songs?q=&sort=&offset=&limit=` → 歌曲列表
- `GET /api/browse?path=` → 文件夹视图（`path=""` 列全部音乐根目录，`path="0"` 列第 0 个根的子目录，
  `path="0/音乐"` 继续下钻；返回 `dirs:[{name,path,count}], songs:[...], parent, name, total`）
- `GET /api/cover?id=` → 封面（内嵌 APIC / 同目录 cover.jpg / 占位图）
- `GET /api/cover?id=&raw=1&size=110` → 原始 RGBA 缩略图（`size*size*4` 字节，无头；给播放器自绘面板用，
  `size` 范围 32..256，默认 110；无封面返回 404）
- `GET /api/stream?id=` → 原始音频（支持 Range，浏览器试听/下载）
- `GET /api/pcm?id=&start=` → ffmpeg 解码后的原始 PCM（供 Walkman aplay）
- `GET /api/photos?offset=&limit=` / `GET /api/photo?id=&thumb=1`
