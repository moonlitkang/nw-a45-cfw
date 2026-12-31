#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""A45 LAN Music/Photo Bridge.

Runs on a Windows PC in the same LAN as the Sony NW-A45.
- Indexes audio files in configured folders (no copying, files stay where they are)
- Streams raw PCM (ffmpeg decoded) for the Walkman's aplay, original files for browsers
- Serves embedded cover art, photo library and thumbnails
- Broadcasts a UDP beacon and auto-registers itself with the Walkman web console

Stdlib + mutagen + Pillow only.
"""
import argparse
import hashlib
import io
from collections import OrderedDict
import json
import os
import re
import socket
import subprocess
import sys
import threading
import time
import urllib.parse
import urllib.request
import wave
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

try:
    from mutagen import File as MutagenFile
except Exception:  # pragma: no cover
    MutagenFile = None
try:
    from PIL import Image, ImageDraw, ImageOps
except Exception:  # pragma: no cover
    Image = None

VERSION = "1.3.0"
PCM_MAX_CONCURRENT = 3          # cap concurrent ffmpeg decode streams
PCM_CHUNK = 65536               # read size from ffmpeg stdout
PCM_LOWLAT = ["-probesize", "32768", "-analyzeduration", "0"]   # NOTE: -fflags nobuffer truncates mp3/flac output, do not add it
PCM_SEM = threading.BoundedSemaphore(PCM_MAX_CONCURRENT)
BASE_DIR = os.path.dirname(os.path.abspath(__file__))
CONFIG_PATH = os.path.join(BASE_DIR, "config.json")
INDEX_PATH = os.path.join(BASE_DIR, "index_music.json")
PHOTO_INDEX_PATH = os.path.join(BASE_DIR, "index_photos.json")
THUMB_DIR = os.path.join(BASE_DIR, "thumbs")
COVER_DIR = os.path.join(BASE_DIR, "covers")
LOG_PATH = os.path.join(BASE_DIR, "bridge.log")

AUDIO_EXTS = {".mp3", ".flac", ".wav", ".m4a", ".ogg", ".aac", ".ape", ".wma", ".opus", ".dsf"}
IMAGE_EXTS = {".jpg", ".jpeg", ".png", ".bmp", ".webp", ".gif"}

SKIP_DIRS = {
    "windows", "program files", "program files (x86)", "programdata", "steamlibrary",
    "$recycle.bin", "system volume information", "node_modules", ".git", "appdata",
    "windowsapps", "wegameapps", "zcache120", "ldplayer", "$windows.~bt", "msocache",
    "recovery", "perflogs", "config.msi", "__pycache__", ".venv", "venv",
}

DEFAULT_CONFIG = {
    "port": 8765,
    "music_dirs": [],
    "photo_dirs": [],
    "min_duration": 20.0,
    "min_size": 200 * 1024,
    "ffmpeg": "",
    "device_register": True,
    "subnet_prefix": "192.168.101.",
    "device_scan_range": [150, 230],
}

FFMPEG_CANDIDATES = [
    r"E:\nraw\ffmpeg.exe",
    r"E:\Tools\ffmpeg\bin\ffmpeg.exe",
    os.path.expandvars(r"%LOCALAPPDATA%\Microsoft\WinGet\Links\ffmpeg.exe"),
]

log_lock = threading.Lock()


def log(msg):
    line = time.strftime("[%Y-%m-%d %H:%M:%S] ") + str(msg)
    with log_lock:
        try:
            if os.path.exists(LOG_PATH) and os.path.getsize(LOG_PATH) > 2 * 1024 * 1024:
                os.replace(LOG_PATH, LOG_PATH + ".old")
            with open(LOG_PATH, "a", encoding="utf-8") as f:
                f.write(line + "\n")
        except Exception:
            pass
        try:
            print(line, flush=True)
        except Exception:
            pass


def find_ffmpeg(cfg):
    cands = [cfg.get("ffmpeg", "")] + FFMPEG_CANDIDATES
    for c in cands:
        if c and os.path.isfile(c):
            return c
    for c in ("ffmpeg.exe", "ffmpeg"):
        try:
            r = subprocess.run([c, "-version"], capture_output=True, timeout=5)
            if r.returncode == 0:
                return c
        except Exception:
            pass
    return ""


def detect_dirs():
    """Auto-detect music and photo folders on fixed drives (top two levels)."""
    music_re = re.compile(r"(^|[^a-z])(cloudmusic|music|songs?|kugou|qqmusic|netease|mucia|a45-work)([^a-z]|$)")
    photo_re = re.compile(r"(^|[^a-z])(pictures?|photos?|dcim|screenshots?|camera)([^a-z]|$)")
    music_kw = ["音乐", "歌曲", "原神", "baidunetdiskdownload", "酷狗", "网易云"]
    photo_kw = ["照片", "相册", "图片"]
    music_dirs, photo_dirs = [], []
    roots = [f"{d}:/" for d in "DEFG" if os.path.isdir(f"{d}:/")]
    home = os.path.expanduser("~")
    for p in (os.path.join(home, "Music"),):
        if os.path.isdir(p):
            music_dirs.append(p)
    for r in roots:
        try:
            entries = list(os.scandir(r))
        except Exception:
            continue
        for e in entries:
            if not e.is_dir(follow_symlinks=False):
                continue
            name = e.name.lower()
            if name in SKIP_DIRS or e.name.startswith("$"):
                continue
            if any(k in name for k in music_kw) or music_re.search(name):
                music_dirs.append(e.path)
                continue
            if any(k in name for k in photo_kw) or photo_re.search(name):
                photo_dirs.append(e.path)
                continue
            # second level: e.g. D:\娱乐\音乐
            try:
                subs = list(os.scandir(e.path))
            except Exception:
                continue
            if len(subs) > 400:
                continue
            for s in subs:
                if not s.is_dir(follow_symlinks=False):
                    continue
                sn = s.name.lower()
                if sn in SKIP_DIRS:
                    continue
                if any(k in sn for k in music_kw) or music_re.search(sn):
                    music_dirs.append(s.path)
                elif any(k in sn for k in photo_kw) or photo_re.search(sn):
                    photo_dirs.append(s.path)
    # extra known photo folders
    for p in (os.path.join(home, "Pictures"), r"D:\照片", r"E:\DCIM", r"E:\ScreenShot"):
        if os.path.isdir(p) and p not in photo_dirs:
            photo_dirs.append(p)
    # de-dup and drop nested duplicates
    def dedup(dirs):
        out = []
        for d in sorted(set(os.path.normpath(x) for x in dirs), key=len):
            if not any(d.lower().startswith(o.lower() + os.sep) for o in out):
                out.append(d)
        return out
    return dedup(music_dirs), dedup(photo_dirs)


def load_config():
    cfg = dict(DEFAULT_CONFIG)
    if os.path.isfile(CONFIG_PATH):
        try:
            with open(CONFIG_PATH, "r", encoding="utf-8") as f:
                cfg.update(json.load(f))
        except Exception as e:
            log("config load failed: %s" % e)
    if not cfg.get("music_dirs") or not cfg.get("photo_dirs"):
        md, pd = detect_dirs()
        if not cfg.get("music_dirs"):
            cfg["music_dirs"] = md
        if not cfg.get("photo_dirs"):
            cfg["photo_dirs"] = pd
        try:
            with open(CONFIG_PATH, "w", encoding="utf-8") as f:
                json.dump(cfg, f, ensure_ascii=False, indent=2)
        except Exception:
            pass
    return cfg


def sid_for(path):
    return hashlib.sha1(os.path.normcase(os.path.abspath(path)).encode("utf-8", "replace")).hexdigest()[:12]


class Library:
    def __init__(self, cfg):
        self.cfg = cfg
        self.ffmpeg = find_ffmpeg(cfg)
        self.lock = threading.RLock()
        self.songs = {}       # id -> song dict
        self.photos = {}      # id -> photo dict
        self.music_scanning = False
        self.photo_scanning = False
        self.music_scan_time = 0
        self.photo_scan_time = 0
        self.music_cache = {}
        self.photo_cache = {}
        self.frame_cache = OrderedDict()   # id -> 480x800 BGRX raw frame for the Walkman panel
        self.cover_cache = OrderedDict()   # (id,size) -> raw RGBA cover for the panel
        self.thumb_locks = {}
        self._load_cache()
        if self.ffmpeg:
            log("ffmpeg: %s" % self.ffmpeg)
        else:
            log("WARNING: ffmpeg not found, /api/pcm will be unavailable")

    # ---------------- persistence ----------------
    def _load_cache(self):
        try:
            with open(INDEX_PATH, "r", encoding="utf-8") as f:
                self.music_cache = json.load(f)
        except Exception:
            self.music_cache = {}
        try:
            with open(PHOTO_INDEX_PATH, "r", encoding="utf-8") as f:
                self.photo_cache = json.load(f)
        except Exception:
            self.photo_cache = {}
        # populate from cached index immediately (if still exists)
        songs = {}
        for path, m in self.music_cache.items():
            if os.path.isfile(path):
                songs[m["id"]] = dict(m, path=path)
        with self.lock:
            self.songs = songs
        photos = {}
        for path, m in self.photo_cache.items():
            if os.path.isfile(path):
                photos[m["id"]] = dict(m, path=path)
        with self.lock:
            self.photos = photos
        if songs or photos:
            log("cache loaded: %d songs, %d photos" % (len(songs), len(photos)))

    def _save_cache(self):
        try:
            tmp = INDEX_PATH + ".tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(self.music_cache, f, ensure_ascii=False)
            os.replace(tmp, INDEX_PATH)
        except Exception as e:
            log("save music index failed: %s" % e)
        try:
            tmp = PHOTO_INDEX_PATH + ".tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(self.photo_cache, f, ensure_ascii=False)
            os.replace(tmp, PHOTO_INDEX_PATH)
        except Exception as e:
            log("save photo index failed: %s" % e)

    # ---------------- scanning ----------------
    def scan_music(self, force=False):
        if self.music_scanning:
            return
        self.music_scanning = True
        t0 = time.time()
        try:
            new_cache = {}
            songs = {}
            cfg = self.cfg
            min_dur = float(cfg.get("min_duration", 20.0))
            min_size = int(cfg.get("min_size", 200 * 1024))
            for root in cfg.get("music_dirs", []):
                if not os.path.isdir(root):
                    continue
                for dp, dn, fn in os.walk(root):
                    dn[:] = [d for d in dn if d.lower() not in SKIP_DIRS and not d.startswith(".")]
                    for name in fn:
                        ext = os.path.splitext(name)[1].lower()
                        if ext not in AUDIO_EXTS:
                            continue
                        path = os.path.join(dp, name)
                        try:
                            st = os.stat(path)
                        except Exception:
                            continue
                        if st.st_size < min_size:
                            continue
                        old = self.music_cache.get(path)
                        if (not force) and old and old.get("mtime") == st.st_mtime and old.get("size") == st.st_size:
                            new_cache[path] = old
                            songs[old["id"]] = dict(old, path=path)
                            continue
                        meta = self._read_tags(path, ext, st.st_size)
                        if meta is None:
                            continue
                        if meta["dur"] and meta["dur"] < min_dur:
                            continue
                        meta["path"] = path
                        meta["id"] = sid_for(path)
                        meta["mtime"] = st.st_mtime
                        meta["size"] = st.st_size
                        meta["ext"] = ext.lstrip(".")
                        new_cache[path] = meta
                        songs[meta["id"]] = dict(meta, path=path)
            with self.lock:
                self.music_cache = new_cache
                self.songs = songs
                self.music_scan_time = time.time()
            self._save_cache()
            log("music scan done: %d songs in %.1fs" % (len(songs), time.time() - t0))
        except Exception as e:
            log("music scan error: %r" % (e,))
        finally:
            self.music_scanning = False

    def _read_tags(self, path, ext, size):
        title = artist = album = ""
        dur = 0.0
        try:
            if MutagenFile is not None:
                f = MutagenFile(path, easy=True)
                if f is not None:
                    info = getattr(f, "info", None)
                    if info is not None:
                        dur = float(getattr(info, "length", 0) or 0)
                    if getattr(f, "tags", None):
                        def g(k):
                            v = f.tags.get(k)
                            if isinstance(v, (list, tuple)):
                                return str(v[0]).strip() if v else ""
                            return str(v).strip() if v else ""
                        title = g("title") or title
                        artist = g("artist") or artist
                        album = g("album") or album
        except Exception:
            pass
        base = os.path.splitext(os.path.basename(path))[0].strip()
        if not title:
            if " - " in base:
                a, t = base.split(" - ", 1)
                artist = artist or a.strip()
                title = t.strip()
            else:
                title = base
        if not dur and ext == ".wav":
            try:
                dur = max(0.0, (size - 44) / 176400.0)
            except Exception:
                dur = 0.0
        return {"title": title, "artist": artist or "未知艺术家", "album": album or "",
                "dur": round(dur, 1), "ext": ext.lstrip("."), "size": size}

    def scan_photos(self, force=False):
        if self.photo_scanning:
            return
        self.photo_scanning = True
        t0 = time.time()
        try:
            new_cache = {}
            photos = {}
            total = 0
            for root in self.cfg.get("photo_dirs", []):
                if not os.path.isdir(root):
                    continue
                for dp, dn, fn in os.walk(root):
                    dn[:] = [d for d in dn if d.lower() not in SKIP_DIRS and not d.startswith(".")]
                    for name in fn:
                        ext = os.path.splitext(name)[1].lower()
                        if ext not in IMAGE_EXTS:
                            continue
                        path = os.path.join(dp, name)
                        try:
                            st = os.stat(path)
                        except Exception:
                            continue
                        if st.st_size < 8 * 1024:
                            continue
                        total += 1
                        if total > int(self.cfg.get("max_photos", 20000)):
                            break
                        old = self.photo_cache.get(path)
                        if (not force) and old and old.get("mtime") == st.st_mtime and old.get("size") == st.st_size:
                            new_cache[path] = old
                            photos[old["id"]] = dict(old, path=path)
                            continue
                        meta = {"id": sid_for(path), "name": name, "dir": os.path.basename(os.path.dirname(path)),
                                "mtime": st.st_mtime, "size": st.st_size, "ext": ext.lstrip(".")}
                        new_cache[path] = meta
                        photos[meta["id"]] = dict(meta, path=path)
                    if total > int(self.cfg.get("max_photos", 20000)):
                        break
            with self.lock:
                self.photo_cache = new_cache
                self.photos = photos
                self.photo_scan_time = time.time()
            self._save_cache()
            log("photo scan done: %d photos in %.1fs" % (len(photos), time.time() - t0))
        except Exception as e:
            log("photo scan error: %r" % (e,))
        finally:
            self.photo_scanning = False

    def start_scan(self, force=False):
        threading.Thread(target=self.scan_music, args=(force,), daemon=True).start()
        threading.Thread(target=self.scan_photos, args=(force,), daemon=True).start()

    # ---------------- lookups ----------------
    def song_list(self, q="", sort="title", offset=0, limit=60):
        with self.lock:
            items = list(self.songs.values())
        if q:
            ql = q.lower()
            def hit(s):
                return (ql in s["title"].lower() or ql in s["artist"].lower() or ql in s["album"].lower()
                        or ql in os.path.basename(s["path"]).lower())
            items = [s for s in items if hit(s)]
        if sort == "artist":
            items.sort(key=lambda s: (s["artist"].lower(), s["album"].lower(), s["title"].lower()))
        elif sort == "album":
            items.sort(key=lambda s: (s["album"].lower(), s["title"].lower()))
        elif sort == "dur":
            items.sort(key=lambda s: -(s["dur"] or 0))
        elif sort == "recent":
            items.sort(key=lambda s: -s["mtime"])
        else:
            items.sort(key=lambda s: (s["title"].lower(), s["artist"].lower()))
        total = len(items)
        offset = max(0, offset)
        limit = max(1, min(500, limit))
        page = items[offset:offset + limit]
        return total, [self.pub(s) for s in page]

    @staticmethod
    def pub(s):
        return {"id": s["id"], "title": s["title"], "artist": s["artist"], "album": s["album"],
                "dur": s["dur"], "ext": s.get("ext", ""), "size": s["size"]}

    # ---------------- folder browsing (for the Walkman panel) ----------------
    @staticmethod
    def _rel_parts(rel):
        rel = (rel or "").replace("\\", "/").strip("/")
        parts = [p for p in rel.split("/") if p and p != "."]
        if any(p == ".." for p in parts):
            return None
        return parts

    def browse(self, rel=""):
        """Folder view derived from the indexed song paths.

        path ""      -> list of music_dirs roots
        path "0"     -> root 0
        path "0/xx"  -> sub folder
        Returns {ok, path, name, parent, dirs:[{name,path,count}], songs:[pub], total}
        """
        roots = [os.path.normpath(d) for d in self.cfg.get("music_dirs", [])]
        with self.lock:
            songs = list(self.songs.values())
        indexed = []  # (song, root_idx, relpath_posix)
        for s in songs:
            p = os.path.normpath(s.get("path", ""))
            pl = p.lower()
            best, brel = -1, None
            for i, r in enumerate(roots):
                rl = r.lower()
                if pl.startswith(rl + os.sep):
                    if best < 0 or len(r) > len(roots[best]):
                        best, brel = i, p[len(r) + 1:].replace("\\", "/")
            if best >= 0:
                indexed.append((s, best, brel))
        parts = self._rel_parts(rel)
        if parts is None:
            return {"ok": False, "error": "bad path"}
        if not parts:
            counts = {}
            for _s, ri, _rp in indexed:
                counts[ri] = counts.get(ri, 0) + 1
            dirs = []
            for i, r in enumerate(roots):
                dirs.append({"name": r.replace("\\", "/"), "path": str(i), "count": counts.get(i, 0)})
            return {"ok": True, "path": "", "name": "音乐目录", "parent": "",
                    "dirs": dirs, "songs": [], "total": len(songs)}
        try:
            ri = int(parts[0])
        except Exception:
            return {"ok": False, "error": "bad root"}
        if ri < 0 or ri >= len(roots):
            return {"ok": False, "error": "bad root"}
        sub = "/".join(parts[1:])
        sub_l = sub.casefold()
        child_counts = {}
        cur = []
        for s, r_i, rp in indexed:
            if r_i != ri:
                continue
            rpl = rp.casefold()
            if sub_l:
                if not rpl.startswith(sub_l + "/"):
                    continue
                rest = rp[len(sub) + 1:]
            else:
                rest = rp
            if "/" in rest:
                child = rest.split("/", 1)[0]
                child_counts[child] = child_counts.get(child, 0) + 1
            else:
                cur.append(s)
        dirs = [{"name": k, "path": "%d/%s%s" % (ri, sub + "/" if sub else "", k), "count": v}
                for k, v in sorted(child_counts.items(), key=lambda kv: kv[0].casefold())]
        cur.sort(key=lambda s: (os.path.basename(s.get("path", "")).casefold(), s.get("path", "")))
        name = parts[-1] if len(parts) > 1 else roots[ri].replace("\\", "/")
        parent = "/".join(parts[:-1])
        return {"ok": True, "path": "/".join(parts), "name": name, "parent": parent,
                "dirs": dirs, "songs": [self.pub(s) for s in cur], "total": len(songs)}

    def stats(self):
        with self.lock:
            items = list(self.songs.values())
            photos = len(self.photos)
        dur = sum(s["dur"] or 0 for s in items)
        fmts = {}
        artists = {}
        for s in items:
            fmts[s.get("ext", "?")] = fmts.get(s.get("ext", "?"), 0) + 1
            artists[s["artist"]] = artists.get(s["artist"], 0) + 1
        top = sorted(artists.items(), key=lambda kv: -kv[1])[:20]
        return {
            "songs": len(items), "duration": round(dur), "size": sum(s["size"] for s in items),
            "formats": fmts, "top_artists": [{"name": k, "count": v} for k, v in top],
            "photos": photos, "scanning": self.music_scanning or self.photo_scanning,
            "ffmpeg": bool(self.ffmpeg), "music_scan_time": self.music_scan_time,
            "photo_scan_time": self.photo_scan_time, "dirs": self.cfg.get("music_dirs", []),
            "photo_dirs": self.cfg.get("photo_dirs", []),
        }

    def get_song(self, sid):
        with self.lock:
            return self.songs.get(sid)

    def get_photo(self, pid):
        with self.lock:
            return self.photos.get(pid)

    def prefetch_neighbors(self, pid, rot=0, zoom=100, W=None, H=None, fmt="bgrx"):
        """后台解码相邻两张照片进帧缓存，设备面板切上一张/下一张时直接命中缓存（秒开）。"""
        try:
            with self.lock:
                ids = list(self.photos.keys())
            i = ids.index(pid)
        except Exception:
            return

        def work():
            for d in (1, -1):
                j = i + d
                if 0 <= j < len(ids):
                    with self.lock:
                        p = self.photos.get(ids[j])
                    if p:
                        try:
                            self.frame_bytes(p, rot, zoom, W, H, fmt)
                        except Exception:
                            pass
        threading.Thread(target=work, daemon=True).start()

    # ---------------- media helpers ----------------
    def cover_bytes(self, song):
        sid = song["id"]
        cp = os.path.join(COVER_DIR, sid + ".jpg")
        if os.path.isfile(cp):
            try:
                return open(cp, "rb").read()
            except Exception:
                pass
        data = None
        try:
            if MutagenFile is not None:
                f = MutagenFile(song["path"])
                tags = getattr(f, "tags", None) if f else None
                if tags:
                    if hasattr(tags, "getall"):
                        apics = tags.getall("APIC")
                        if apics:
                            data = apics[0].data
                    if data is None and hasattr(tags, "get"):
                        covr = tags.get("covr")
                        if covr:
                            data = bytes(covr[0])
        except Exception:
            data = None
        if data is None:
            d = os.path.dirname(song["path"])
            for fn in ("cover.jpg", "cover.png", "folder.jpg", "folder.png", "AlbumArt.jpg", "front.jpg"):
                p = os.path.join(d, fn)
                if os.path.isfile(p) and os.path.getsize(p) < 8 * 1024 * 1024:
                    try:
                        data = open(p, "rb").read()
                        break
                    except Exception:
                        pass
        if data is None:
            data = self._placeholder(song["title"])
        if Image is not None:
            try:
                im = Image.open(io.BytesIO(data)).convert("RGB")
                im.thumbnail((360, 360))
                buf = io.BytesIO()
                im.save(buf, "JPEG", quality=82)
                data = buf.getvalue()
            except Exception:
                data = self._placeholder(song["title"])
        try:
            os.makedirs(COVER_DIR, exist_ok=True)
            with open(cp, "wb") as f:
                f.write(data)
        except Exception:
            pass
        return data

    def cover_raw(self, song, size=110, fmt="rgba"):
        """Square cover art as raw RGBA bytes (size*size*4) for the Walkman panel."""
        key = (song.get("id"), int(size), fmt)
        with self.lock:
            hit = self.cover_cache.get(key)
            if hit is not None:
                self.cover_cache.move_to_end(key)
                return hit
        data = self.cover_bytes(song)
        if not data or Image is None:
            return b""
        try:
            im = Image.open(io.BytesIO(data))
            im = ImageOps.exif_transpose(im)
            if im.mode != "RGB":
                im = im.convert("RGB")
            im = ImageOps.fit(im, (size, size), Image.LANCZOS)
            if fmt == "565":
                raw = _pack_rgb565(im.tobytes() if im.mode == "RGB" else im.convert("RGB").tobytes())
            else:
                raw = im.convert("RGBA").tobytes()
        except Exception as e:
            log("cover_raw failed %s: %r" % (song.get("title"), e))
            return b""
        with self.lock:
            self.cover_cache[key] = raw
            while len(self.cover_cache) > 64:
                self.cover_cache.popitem(last=False)
        return raw

    @staticmethod
    def _placeholder(text):
        if Image is None:
            return b""
        im = Image.new("RGB", (360, 360), (24, 22, 18))
        d = ImageDraw.Draw(im)
        for y in range(360):
            c = int(30 + 35 * y / 360.0)
            d.line([(0, y), (360, y)], fill=(c + 12, c, c - 12))
        ch = (text.strip()[:1] or "♪")
        try:
            d.text((150, 140), ch, fill=(192, 165, 101))
        except Exception:
            pass
        d.ellipse((140, 130, 220, 210), outline=(192, 165, 101), width=6)
        buf = io.BytesIO()
        im.save(buf, "JPEG", quality=80)
        return buf.getvalue()

    def thumb_bytes(self, photo):
        pid = photo["id"]
        tp = os.path.join(THUMB_DIR, pid + ".jpg")
        if os.path.isfile(tp):
            try:
                with open(tp, "rb") as f:
                    return f.read()
            except Exception:
                pass
        if Image is None:
            return b""
        with self.lock:
            lk = self.thumb_locks.get(pid)
            if lk is None:
                lk = self.thumb_locks[pid] = threading.Lock()
        with lk:
            if os.path.isfile(tp):
                try:
                    with open(tp, "rb") as f:
                        return f.read()
                except Exception:
                    pass
            try:
                im = Image.open(photo["path"])
                try:
                    im.draft("RGB", (1040, 1040))  # fast JPEG DCT downscale
                except Exception:
                    pass
                im = ImageOps.exif_transpose(im)
                im.thumbnail((520, 520))
                if im.mode != "RGB":
                    im = im.convert("RGB")
                buf = io.BytesIO()
                im.save(buf, "JPEG", quality=80)
                data = buf.getvalue()
                os.makedirs(THUMB_DIR, exist_ok=True)
                tmp = tp + ".tmp%d" % threading.get_ident()
                with open(tmp, "wb") as f:
                    f.write(data)
                os.replace(tmp, tp)
                return data
            except Exception as e:
                log("thumb failed %s: %r" % (photo["name"], e))
                return b""


    # ---- on-device panel frame: 480x800, 4 bytes per pixel in B,G,R,X order (LE uint32 = 0x00RRGGBB) ----
    FRAME_W = 480
    FRAME_H = 800

    def frame_bytes(self, photo, rot=0, zoom=100, W=None, H=None, fmt="bgrx"):
        """Return a W x H BGRX raw frame (letterboxed on black) for the Walkman framebuffer panel.
        Default 480x800; panel v4.1 asks w=480&h=528 to fill the photo viewport exactly.
        rot: 0/90/180/270 clockwise; zoom: percent 100..300 (centre crop, 150 = 1.5x 放大)."""
        try:
            rot = int(rot) % 360
            zoom = int(zoom)
        except Exception:
            rot, zoom = 0, 100
        if rot % 90:
            rot = 0
        if zoom < 100:
            zoom = 100
        if zoom > 300:
            zoom = 300
        try:
            W = int(W) if W is not None else self.FRAME_W
        except Exception:
            W = self.FRAME_W
        try:
            H = int(H) if H is not None else self.FRAME_H
        except Exception:
            H = self.FRAME_H
        W = max(64, min(1600, W))
        H = max(64, min(1600, H))
        key = (photo["id"], rot, zoom, W, H, fmt)
        with self.lock:
            hit = self.frame_cache.get(key)
            if hit is not None:
                self.frame_cache.move_to_end(key)
                return hit
        if Image is None:
            return b""
        try:
            im = Image.open(photo["path"])
            try:
                im.draft("RGB", (W * 2, H * 2))  # fast JPEG DCT downscale
            except Exception:
                pass
            im = ImageOps.exif_transpose(im)
            if rot:
                im = im.rotate(-rot, expand=True)  # PIL 正角 = 逆时针，这里按顺时针转
            if zoom > 100:
                w, h = im.size
                cw, ch = max(1, w * 100 // zoom), max(1, h * 100 // zoom)
                l, t = (w - cw) // 2, (h - ch) // 2
                im = im.crop((l, t, l + cw, t + ch))
            if im.mode != "RGB":
                im = im.convert("RGB")
            im.thumbnail((W, H), Image.LANCZOS)
            canvas = Image.new("RGB", (W, H), (0, 0, 0))
            canvas.paste(im, ((W - im.width) // 2, (H - im.height) // 2))
            rgb = canvas.tobytes()
            if fmt == "565":
                data = _pack_rgb565(rgb)
            else:
                out = bytearray(W * H * 4)
                out[0::4] = rgb[2::3]
                out[1::4] = rgb[1::3]
                out[2::4] = rgb[0::3]
                data = bytes(out)
        except Exception as e:
            log("frame failed %s: %r" % (photo.get("name"), e))
            return b""
        with self.lock:
            self.frame_cache[key] = data
            while len(self.frame_cache) > 32:
                self.frame_cache.popitem(last=False)
        return data


try:
    import numpy as _np
except Exception:
    _np = None


def _pack_rgb565(rgb):
    """RGB888 bytes -> RGB565 little-endian bytes (2 bytes per pixel)."""
    if _np is not None:
        a = _np.frombuffer(rgb, dtype=_np.uint8).reshape(-1, 3).astype(_np.uint16)
        v = ((a[:, 0] >> 3) << 11) | ((a[:, 1] >> 2) << 5) | (a[:, 2] >> 3)
        return v.astype("<u2").tobytes()
    rs = rgb[0::3]; gs = rgb[1::3]; bs = rgb[2::3]
    import array as _ar
    return _ar.array("H", [((rs[i] >> 3) << 11) | ((gs[i] >> 2) << 5) | (bs[i] >> 3)
                           for i in range(len(rs))]).tobytes()


LIB = None


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "A45Bridge/" + VERSION
    timeout = 60  # drop stalled clients (half-open device WiFi) instead of leaking threads/ffmpeg

    def log_message(self, fmt, *args):
        pass

    # ---------- helpers ----------
    def _cors(self):
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Headers", "*")
        self.send_header("Access-Control-Allow-Methods", "GET,POST,OPTIONS")

    def send_json(self, obj, code=200):
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self._cors()
        self.end_headers()
        if self.command == "HEAD":
            return
        try:
            self.wfile.write(body)
        except Exception:
            pass

    def send_bytes(self, data, ctype, cache="no-store", code=200):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", cache)
        self._cors()
        self.end_headers()
        if self.command == "HEAD":
            return
        try:
            self.wfile.write(data)
        except Exception:
            pass

    def do_OPTIONS(self):
        self.send_response(204)
        self._cors()
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_HEAD(self):
        self.do_GET()

    def qs(self):
        u = urllib.parse.urlparse(self.path)
        return u.path, {k: v[0] for k, v in urllib.parse.parse_qs(u.query, keep_blank_values=True).items()}

    # ---------- routes ----------
    def do_GET(self):
        path, q = self.qs()
        try:
            if path in ("/", "/index.html"):
                return self.send_json({"ok": True, "service": "a45-bridge", "version": VERSION,
                                       "endpoints": ["/api/ping", "/api/status", "/api/songs", "/api/browse", "/api/pcm",
                                                     "/api/stream", "/api/cover", "/api/photos", "/api/photo"]})
            if path == "/api/ping":
                st = LIB.stats()
                return self.send_json({"ok": True, "service": "a45-bridge", "version": VERSION,
                                       "name": socket.gethostname(), "songs": st["songs"],
                                       "photos": st["photos"], "scanning": st["scanning"]})
            if path == "/api/status":
                d = LIB.stats()
                d.update({"ok": True, "name": socket.gethostname(), "port": LIB.cfg["port"],
                          "version": VERSION, "time": time.time()})
                return self.send_json(d)
            if path == "/api/rescan":
                LIB.start_scan(force=True)
                return self.send_json({"ok": True, "scanning": True})
            if path == "/api/songs":
                try:
                    offset = int(q.get("offset", "0"))
                    limit = int(q.get("limit", "60"))
                except Exception:
                    offset, limit = 0, 60
                total, items = LIB.song_list(q.get("q", ""), q.get("sort", "title"), offset, limit)
                return self.send_json({"ok": True, "total": total, "offset": offset, "limit": limit,
                                       "scanning": LIB.music_scanning, "songs": items})
            if path == "/api/browse":
                return self.send_json(LIB.browse(q.get("path", "")))
            if path == "/api/cover":
                s = LIB.get_song(q.get("id", ""))
                if not s:
                    return self.send_bytes(b"not found", "text/plain", code=404)
                if q.get("raw") == "1":
                    try:
                        size = int(q.get("size", "110"))
                    except Exception:
                        size = 110
                    size = max(32, min(256, size))
                    raw = LIB.cover_raw(s, size, q.get("fmt", "rgba"))
                    if not raw:
                        return self.send_bytes(b"no cover", "text/plain", code=404)
                    return self.send_bytes(raw, "application/octet-stream", cache="no-store")
                data = LIB.cover_bytes(s)
                return self.send_bytes(data, "image/jpeg", cache="public, max-age=86400")
            if path == "/api/stream":
                return self.stream_original(q.get("id", ""))
            if path == "/api/pcm":
                return self.stream_pcm(q.get("id", ""), q.get("start", "0"))
            if path == "/api/photos":
                try:
                    offset = int(q.get("offset", "0"))
                    limit = int(q.get("limit", "120"))
                except Exception:
                    offset, limit = 0, 120
                with LIB.lock:
                    items = sorted(LIB.photos.values(), key=lambda p: -p["mtime"])
                total = len(items)
                page = [{"id": p["id"], "name": p["name"], "dir": p.get("dir", ""), "size": p["size"],
                         "mtime": p["mtime"]} for p in items[offset:offset + max(1, min(500, limit))]]
                return self.send_json({"ok": True, "total": total, "offset": offset, "photos": page,
                                       "scanning": LIB.photo_scanning})
            if path == "/api/photo":
                if q.get("frame") == "1":
                    p = LIB.get_photo(q.get("id", ""))
                    if not p:
                        return self.send_bytes(b"not found", "text/plain", code=404)
                    try:
                        LIB.prefetch_neighbors(p["id"], q.get("rot", "0"), q.get("zoom", "100"),
                                               q.get("w"), q.get("h"), q.get("fmt", "bgrx"))
                    except Exception:
                        pass
                    return self.send_bytes(LIB.frame_bytes(p, q.get("rot", "0"), q.get("zoom", "100"),
                                                           q.get("w"), q.get("h"), q.get("fmt", "bgrx")),
                                           "application/octet-stream", cache="no-store")
                p = LIB.get_photo(q.get("id", ""))
                if not p:
                    return self.send_bytes(b"not found", "text/plain", code=404)
                if q.get("thumb") == "1":
                    return self.send_bytes(LIB.thumb_bytes(p), "image/jpeg", cache="public, max-age=86400")
                try:
                    data = open(p["path"], "rb").read()
                except Exception:
                    return self.send_bytes(b"read error", "text/plain", code=404)
                ctype = {".jpg": "image/jpeg", ".jpeg": "image/jpeg", ".png": "image/png", ".bmp": "image/bmp",
                         ".webp": "image/webp", ".gif": "image/gif"}.get("." + p.get("ext", "jpg"), "application/octet-stream")
                return self.send_bytes(data, ctype, cache="public, max-age=3600")
            return self.send_json({"ok": False, "error": "not found"}, 404)
        except BrokenPipeError:
            pass
        except Exception as e:
            log("GET %s error: %r" % (self.path, e))
            try:
                self.send_json({"ok": False, "error": str(e)}, 500)
            except Exception:
                pass

    def do_POST(self):
        path, q = self.qs()
        length = int(self.headers.get("Content-Length", "0") or 0)
        if length:
            try:
                self.rfile.read(min(length, 1024 * 1024))
            except Exception:
                pass
        if path == "/api/rescan":
            LIB.start_scan(force=True)
            return self.send_json({"ok": True, "scanning": True})
        return self.send_json({"ok": False, "error": "not found"}, 404)

    def stream_original(self, sid):
        s = LIB.get_song(sid)
        if not s:
            return self.send_bytes(b"not found", "text/plain", code=404)
        try:
            size = os.path.getsize(s["path"])
        except Exception:
            return self.send_bytes(b"not found", "text/plain", code=404)
        ctype = {"mp3": "audio/mpeg", "flac": "audio/flac", "wav": "audio/wav", "m4a": "audio/mp4",
                 "ogg": "audio/ogg", "opus": "audio/ogg", "aac": "audio/aac", "ape": "audio/x-ape",
                 "wma": "audio/x-ms-wma", "dsf": "audio/x-dsf"}.get(s.get("ext", ""), "application/octet-stream")
        start, end = 0, size - 1
        rng = self.headers.get("Range")
        code = 200
        if rng and rng.startswith("bytes="):
            try:
                a, b = rng[6:].split("-", 1)
                if a:
                    start = int(a)
                if b:
                    end = min(int(b), size - 1)
                if not a and b:
                    start = max(0, size - int(b))
                code = 206
            except Exception:
                start, end = 0, size - 1
        length = max(0, end - start + 1)
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(length))
        if code == 206:
            self.send_header("Content-Range", "bytes %d-%d/%d" % (start, end, size))
        self._cors()
        self.end_headers()
        try:
            with open(s["path"], "rb") as f:
                f.seek(start)
                remain = length
                while remain > 0:
                    chunk = f.read(min(65536, remain))
                    if not chunk:
                        break
                    self.wfile.write(chunk)
                    remain -= len(chunk)
        except Exception:
            pass

    def _pcm_wav_fast(self, s, start):
        """If the song is a plain PCM WAV already at 16-bit/2ch/44100, return its path; else None."""
        if (s.get("ext") or "").lower() != "wav":
            return None
        try:
            with wave.open(s["path"], "rb") as w:
                if w.getnchannels() == 2 and w.getsampwidth() == 2 and w.getframerate() == 44100 \
                        and w.getcomptype() == "NONE":
                    return w.getnframes()
        except Exception:
            pass
        return None

    def stream_pcm(self, sid, start_s):
        s = LIB.get_song(sid)
        if not s:
            return self.send_bytes(b"not found", "text/plain", code=404)
        try:
            start = max(0.0, float(start_s or "0"))
        except Exception:
            start = 0.0
        if s.get("dur") and start >= s["dur"] - 0.2:
            return self.send_bytes(b"", "application/octet-stream")
        nframes = self._pcm_wav_fast(s, start)
        if nframes is None and not LIB.ffmpeg:
            return self.send_bytes(b"ffmpeg not available", "text/plain", code=503)
        try:
            self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except Exception:
            pass
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self._cors()
        self.end_headers()
        self.close_connection = True
        proc = None
        try:
            if nframes is not None:
                # WAV pass-through: no ffmpeg at all -> first sample in a few ms
                # (use wave module so extra chunks like LIST/INFO in the header are handled)
                with wave.open(s["path"], "rb") as w:
                    w.setpos(min(int(start * 44100), max(0, nframes - 1)))
                    while True:
                        chunk = w.readframes(16384)
                        if not chunk:
                            break
                        self.wfile.write(chunk)
                return
            cmd = [LIB.ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin"] + PCM_LOWLAT
            if start > 0:
                cmd += ["-ss", ("%.3f" % start)]
            cmd += ["-i", s["path"], "-vn", "-f", "s16le", "-acodec", "pcm_s16le", "-ac", "2", "-ar", "44100", "-"]
            PCM_SEM.acquire()
            try:
                si = None
                if os.name == "nt":
                    si = subprocess.STARTUPINFO()
                    si.dwFlags |= subprocess.STARTF_USESHOWWINDOW
                proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, bufsize=0,
                                        startupinfo=si)
            except Exception:
                PCM_SEM.release()
                raise
            log("pcm start id=%s start=%.1f %s" % (sid, start, s["title"][:40]))
            while True:
                chunk = proc.stdout.read(PCM_CHUNK)
                if not chunk:
                    break
                self.wfile.write(chunk)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError, socket.timeout):
            pass
        except Exception as e:
            log("pcm stream error: %r" % (e,))
        finally:
            if proc is not None:
                try:
                    if proc.stdout is not None:
                        proc.stdout.close()
                except Exception:
                    pass
                try:
                    proc.terminate()
                except Exception:
                    pass
                try:
                    proc.wait(timeout=2)
                except Exception:
                    try:
                        proc.kill()
                    except Exception:
                        pass
                try:
                    PCM_SEM.release()
                except Exception:
                    pass


def local_ip_for(prefix):
    """Find this PC's IP on the LAN."""
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("8.8.8.8", 80))
        ip = s.getsockname()[0]
        s.close()
        if ip and not ip.startswith("127."):
            return ip
    except Exception:
        pass
    try:
        ip = socket.gethostbyname(socket.gethostname())
        if ip and not ip.startswith("127."):
            return ip
    except Exception:
        pass
    return prefix + "1"


def register_with_device(ip, port, cfg):
    prefix = cfg.get("subnet_prefix", "192.168.101.")
    a, b = cfg.get("device_scan_range", [150, 230])
    url = "http://%s:%d" % (ip, port)
    name = socket.gethostname()
    import concurrent.futures
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

    def probe(i):
        dip = "%s%d" % (prefix, i)
        try:
            r = opener.open("http://%s:8080/cgi-bin/api.sh?cmd=lan_servers" % dip, timeout=0.8)
            body = r.read(200).decode("utf-8", "replace")
            if '"servers"' in body:
                return dip
        except Exception:
            return None
        return None

    found = None
    with concurrent.futures.ThreadPoolExecutor(max_workers=48) as ex:
        for res in ex.map(probe, range(a, b + 1)):
            if res:
                found = res
                break
    if not found:
        return None
    try:
        data = urllib.parse.urlencode({"url": url, "name": name}).encode()
        req = urllib.request.Request("http://%s:8080/cgi-bin/api.sh?cmd=lan_add_server" % found, data=data,
                                     headers={"Content-Type": "application/x-www-form-urlencoded"})
        resp = opener.open(req, timeout=3).read().decode("utf-8", "replace")
        log("registered with device %s -> %s (%s)" % (found, url, resp[:80]))
        return found
    except Exception as e:
        log("register with device failed: %r" % (e,))
        return None


def beacon_loop(ip, port, cfg):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    while True:
        try:
            st = LIB.stats()
            payload = json.dumps({"service": "a45-bridge", "ip": ip, "port": port,
                                  "name": socket.gethostname(), "songs": st["songs"],
                                  "photos": st["photos"]}).encode("utf-8")
            sock.sendto(b"A45BRIDGE " + payload, ("255.255.255.255", 8766))
            try:
                sock.sendto(b"A45BRIDGE " + payload, (cfg.get("subnet_prefix", "192.168.101.") + "255", 8766))
            except Exception:
                pass
        except Exception:
            pass
        time.sleep(3)


def register_loop(ip, port, cfg):
    url = "http://%s:%d" % (ip, port)
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    last_dev = None
    while True:
        try:
            ok = False
            if last_dev:
                try:
                    r = opener.open("http://%s:8080/cgi-bin/api.sh?cmd=lan_servers" % last_dev, timeout=2)
                    body = r.read(600).decode("utf-8", "replace")
                    if url in body:
                        ok = True
                except Exception:
                    ok = False
            if not ok:
                r = register_with_device(ip, port, cfg)
                if r:
                    last_dev = r
        except Exception as e:
            log("register loop error: %r" % (e,))
        time.sleep(60)


def main():
    global LIB
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=0)
    ap.add_argument("--no-register", action="store_true")
    ap.add_argument("--no-scan", action="store_true")
    args = ap.parse_args()
    os.makedirs(THUMB_DIR, exist_ok=True)
    os.makedirs(COVER_DIR, exist_ok=True)
    cfg = load_config()
    if args.port:
        cfg["port"] = args.port
    LIB = Library(cfg)
    port = int(cfg.get("port", 8765))
    ip = local_ip_for(cfg.get("subnet_prefix", "192.168.101."))
    log("A45 Bridge %s starting on http://%s:%d (music dirs=%d, photo dirs=%d)" % (
        VERSION, ip, port, len(cfg.get("music_dirs", [])), len(cfg.get("photo_dirs", []))))
    if not args.no_scan:
        LIB.start_scan(force=False)
    if not args.no_register:
        threading.Thread(target=register_loop, args=(ip, port, cfg), daemon=True).start()
    if cfg.get("enable_beacon", False):
        threading.Thread(target=beacon_loop, args=(ip, port, cfg), daemon=True).start()
    class _Server(ThreadingHTTPServer):
        request_queue_size = 128
        daemon_threads = True
        allow_reuse_address = True

    httpd = _Server(("0.0.0.0", port), Handler)
    log("listening")
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
