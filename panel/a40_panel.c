/*
 * a40_panel.c - NW-A45 framebuffer LAN music & photo panel (CFW panel v1)
 *
 * A small standalone full-screen UI rendered straight onto /dev/graphics/fb0
 * (480x800, 32bpp, double-buffered via FBIOPAN_DISPLAY), in the same style as
 * nw-a45-mod's a40_menu.  It re-uses qsg_guard to freeze Qt's render thread
 * (audio threads keep running) and the proven framebuffer/pan logic.
 *
 * Pages:
 *   0  LAN music : now playing card, transport buttons, volume, song list (7/page)
 *   1  Photos    : full-screen 480x800 photo frames fetched from the PC bridge
 *
 * It never talks to the network itself: it forks the device's existing
 * /system/etc/cfw_web/a40_lan.sh for playback actions and busybox wget for
 * JSON lists / photo frames.  LAN state is read directly from /data/a40_lan.
 *
 * Trigger: a40_keyd (HOLD ON + PREV+NEXT) -> on_key_action.sh open_menu -> this.
 * Exit:    top-right [退出], PREV+NEXT combo, or the power key.
 *
 * Host preview:  zig cc -DPANEL_HOST_PREVIEW -target x86_64-windows-gnu \
 *                    -o panel_preview.exe a40_panel.c
 *                panel_preview.exe --preview out.bmp [--page 0|1]
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <errno.h>

#ifndef PANEL_HOST_PREVIEW
#include <dirent.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <unistd.h>
#include "qsg_guard.h"
#endif

#include "a40_panel_font.h"

#define PANEL_W 480
#define PANEL_H 800
#define PID_FILE "/tmp/a40_panel.pid"
#define LOG_FILE "/tmp/a40_panel.log"
#define IDLE_TIMEOUT_MS 600000
#define MAX_SONGS 512
#define MAX_PHOTOS 8000
#define PHOTO_PAGE 500
#define MAX_DIRS 96
#define COVER_SIZE 110
#define SONGS_PER_PAGE 4
#define PHOTO_SLIDE_MS 4000

/* Colors (0x00RRGGBB logical, same Walkman palette as a40_menu) */
#define COL_BG          0x000000u
#define COL_CARD        0x111111u
#define COL_CARD_SEL    0x212121u
#define COL_BORDER      0x2C2C2Cu
#define COL_GOLD        0xC0A565u
#define COL_GOLD_DARK   0x231E12u
#define COL_CYAN        0x00CCFFu
#define COL_CYAN_BG     0x07222Bu
#define COL_GREEN       0x2DC76Du
#define COL_GREEN_BG    0x0C2316u
#define COL_RED         0xE05555u
#define COL_RED_BG      0x2A1111u
#define COL_TEXT        0xFFFFFFu
#define COL_MUTED       0x989898u
#define COL_BTN_OFF     0x181818u

/* NW-A40 hardware keycodes (same as a40_menu) */
#define A40_KEY_VOL_UP   115
#define A40_KEY_VOL_DOWN 114
#define A40_KEY_PLAY     28
#define A40_KEY_NEXT     106
#define A40_KEY_PREV     105
#define A40_KEY_HOLD     35
#define A40_KEY_PWR      116

#ifndef ABS_MT_POSITION_X
#define ABS_MT_POSITION_X 0x35
#endif
#ifndef ABS_MT_POSITION_Y
#define ABS_MT_POSITION_Y 0x36
#endif
#ifndef ABS_MT_TRACKING_ID
#define ABS_MT_TRACKING_ID 0x39
#endif
#ifndef BTN_TOUCH
#define BTN_TOUCH 0x14a
#endif

#ifndef PANEL_HOST_PREVIEW
/* Explicit 16-byte ARMv7 EABI kernel input_event (32-bit time_t) */
typedef struct {
    uint32_t sec;
    uint32_t usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
} A40InputEvent;
#endif

/* ---------------- paths (env overridable for host preview / testing) ---------------- */
static char g_tmp_dir[256]   = "/tmp/a40_panel";
static char g_data_dir[256]  = "/data/a40_lan";
static char g_lan_tmp[128]   = "/tmp/a40_lan";
static char g_busybox[128]   = "/system/etc/cfw_web/bin/busybox";
static char g_lan_sh[128]    = "/system/etc/cfw_web/a40_lan.sh";
static char g_fb_dev[64]     = "/dev/graphics/fb0";
static char g_srv[128]       = "";

typedef struct { int x; int y; int w; int h; } Rect;

/* ---------------- small helpers ---------------- */
static uint64_t now_ms(void)
{
#ifdef PANEL_HOST_PREVIEW
    return (uint64_t)clock() * 1000ULL / (uint64_t)CLOCKS_PER_SEC;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
    }
    return 0;
#endif
}

static void panel_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
#ifdef PANEL_HOST_PREVIEW
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
#else
    {
        FILE *fp = fopen(LOG_FILE, "a");
        if (fp) {
            time_t t = time(NULL);
            struct tm tmv;
            char tbuf[24] = "00:00:00";
            if (localtime_r(&t, &tmv) != NULL) strftime(tbuf, sizeof(tbuf), "%H:%M:%S", &tmv);
            fprintf(fp, "[%s] ", tbuf);
            vfprintf(fp, fmt, ap);
            fputc('\n', fp);
            fclose(fp);
        }
    }
#endif
    va_end(ap);
}

static void set_default(char *dst, size_t n, const char *envname, const char *def)
{
    const char *v = getenv(envname);
    snprintf(dst, n, "%s", (v && *v) ? v : def);
}

static void init_paths(void)
{
    set_default(g_tmp_dir, sizeof(g_tmp_dir), "A40_PANEL_TMP", "/tmp/a40_panel");
    set_default(g_data_dir, sizeof(g_data_dir), "A40_PANEL_DATA", "/data/a40_lan");
    set_default(g_lan_tmp, sizeof(g_lan_tmp), "A40_LAN_TMP", "/tmp/a40_lan");
    set_default(g_busybox, sizeof(g_busybox), "A40_PANEL_BUSYBOX", "/system/etc/cfw_web/bin/busybox");
    set_default(g_lan_sh, sizeof(g_lan_sh), "A40_PANEL_LAN_SH", "/system/etc/cfw_web/a40_lan.sh");
    set_default(g_fb_dev, sizeof(g_fb_dev), "A40_FB_DEV", "/dev/graphics/fb0");
    set_default(g_srv, sizeof(g_srv), "A40_PANEL_SRV", "");
}

static int file_exists(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;
    fclose(fp);
    return 1;
}

/* 真正的「活着的 a40_panel」：/proc/<pid> 存在还不够——进程崩了变成僵尸(Z)或被
 * 别的进程复用，都会让旧的单实例守卫误判「面板已在运行」而直接退出，表现就是
 * 面板再也打不开。这里同时查进程状态和 cmdline。 */
static int panel_pid_alive(long pid)
{
    char path[64], buf[512];
    FILE *fp;
    size_t n;
    if (pid <= 1) return 0;
    snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
    fp = fopen(path, "r");
    if (!fp) return 0;
    n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    if (n == 0) return 0;
    buf[n] = 0;
    {
        char *rp = strrchr(buf, ')');
        if (rp && rp[1] == ' ' && (rp[2] == 'Z' || rp[2] == 'X' || rp[2] == 'T')) return 0;
    }
    snprintf(path, sizeof(path), "/proc/%ld/cmdline", pid);
    fp = fopen(path, "r");
    if (!fp) return 0;
    n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = 0;
    return strstr(buf, "a40_panel") != NULL;
}

static int read_file_line(const char *path, char *out, size_t outsz)
{
    FILE *fp = fopen(path, "r");
    size_t n;
    if (!fp) { if (outsz) out[0] = 0; return -1; }
    if (!fgets(out, (int)outsz, fp)) { fclose(fp); out[0] = 0; return -1; }
    fclose(fp);
    n = strlen(out);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ' || out[n - 1] == '\t'))
        out[--n] = 0;
    return 0;
}

static char *read_text_file(const char *path, size_t *out_len)
{
    FILE *fp = fopen(path, "rb");
    char *buf;
    size_t n = 0, cap = 65536;
    if (!fp) return NULL;
    buf = (char *)malloc(cap);
    if (!buf) { fclose(fp); return NULL; }
    for (;;) {
        if (n + 4096 + 1 > cap) {
            char *nb = (char *)realloc(buf, cap * 2);
            if (!nb) { free(buf); fclose(fp); return NULL; }
            buf = nb; cap *= 2;
        }
        {
            size_t r = fread(buf + n, 1, 4096, fp);
            n += r;
            if (r == 0) break;
        }
    }
    fclose(fp);
    buf[n] = 0;
    if (out_len) *out_len = n;
    return buf;
}

/* ---------------- font rendering (same glyph engine as a40_menu) ---------------- */
static uint32_t utf8_next(const char **p)
{
    const uint8_t *s = (const uint8_t *)*p;
    uint32_t cp = 0;
    if (*s == 0) return 0;
    if (s[0] < 0x80u) {
        cp = s[0]; *p += 1;
    } else if ((s[0] & 0xE0u) == 0xC0u && (s[1] & 0xC0u) == 0x80u) {
        cp = ((uint32_t)(s[0] & 0x1Fu) << 6) | (uint32_t)(s[1] & 0x3Fu); *p += 2;
    } else if ((s[0] & 0xF0u) == 0xE0u && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u) {
        cp = ((uint32_t)(s[0] & 0x0Fu) << 12) | ((uint32_t)(s[1] & 0x3Fu) << 6) | (uint32_t)(s[2] & 0x3Fu);
        *p += 3;
    } else if ((s[0] & 0xF8u) == 0xF0u && (s[1] & 0xC0u) == 0x80u &&
               (s[2] & 0xC0u) == 0x80u && (s[3] & 0xC0u) == 0x80u) {
        cp = ((uint32_t)(s[0] & 0x07u) << 18) | ((uint32_t)(s[1] & 0x3Fu) << 12) |
             ((uint32_t)(s[2] & 0x3Fu) << 6) | (uint32_t)(s[3] & 0x3Fu);
        *p += 4;
    } else {
        cp = '?'; *p += 1;
    }
    return cp;
}

static const A40Glyph *find_glyph(const A40Font *font, uint32_t cp)
{
    int lo = 0, hi = (int)font->count - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        uint32_t gcp = font->glyphs[mid].cp;
        if (gcp == cp) return &font->glyphs[mid];
        if (gcp < cp) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

/* Pick a glyph with fallback: bold <-> reg, then '?' */
static const A40Glyph *glyph_for(const A40Font *font, uint32_t cp, const A40Font **out_font)
{
    const A40Glyph *g = find_glyph(font, cp);
    if (g) { *out_font = font; return g; }
    if (font == &g_font_bold) {
        g = find_glyph(&g_font_reg, cp);
        if (g) { *out_font = &g_font_reg; return g; }
    } else if (font == &g_font_reg) {
        g = find_glyph(&g_font_bold, cp);
        if (g) { *out_font = &g_font_bold; return g; }
    }
    *out_font = font;
    g = find_glyph(font, '?');
    if (!g && font == &g_font_bold) { *out_font = &g_font_reg; g = find_glyph(&g_font_reg, '?'); }
    return g;
}

static inline uint32_t blend_rgb(uint32_t bg, uint32_t fg, uint32_t alpha)
{
    uint32_t inv = 255u - alpha;
    uint32_t r = (((bg >> 16) & 0xFFu) * inv + ((fg >> 16) & 0xFFu) * alpha) / 255u;
    uint32_t g = (((bg >> 8) & 0xFFu) * inv + ((fg >> 8) & 0xFFu) * alpha) / 255u;
    uint32_t b = ((bg & 0xFFu) * inv + (fg & 0xFFu) * alpha) / 255u;
    return (r << 16) | (g << 8) | b;
}

static void draw_rect(uint32_t *buf, int x, int y, int w, int h, uint32_t col)
{
    int yy;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > PANEL_W) w = PANEL_W - x;
    if (y + h > PANEL_H) h = PANEL_H - y;
    if (w <= 0 || h <= 0) return;
    for (yy = y; yy < y + h; yy++) {
        uint32_t *row = buf + (size_t)yy * PANEL_W;
        int xx;
        for (xx = x; xx < x + w; xx++) row[xx] = col;
    }
}

static void draw_card(uint32_t *buf, Rect r, uint32_t fill, uint32_t border)
{
    draw_rect(buf, r.x, r.y, r.w, r.h, border);
    draw_rect(buf, r.x + 1, r.y + 1, r.w - 2, r.h - 2, fill);
}

static int measure_text(const A40Font *font, const char *utf8)
{
    const char *p = utf8;
    int w = 0;
    uint32_t cp;
    while ((cp = utf8_next(&p)) != 0) {
        const A40Font *gf;
        const A40Glyph *g = glyph_for(font, cp, &gf);
        w += g ? (int)g->adv : 10;
    }
    return w;
}

static void draw_glyph(uint32_t *buf, int cx, int y, const A40Font *gf, const A40Glyph *g,
                       uint32_t color, int clip_y0, int clip_y1)
{
    const uint8_t *alpha = gf->bitmap + g->offset;
    int gy, gx;
    for (gy = 0; gy < g->h; gy++) {
        int dy = y + g->yoff + gy;
        if (dy < clip_y0 || dy >= clip_y1) continue;
        for (gx = 0; gx < g->w; gx++) {
            int dx = cx + g->xoff + gx;
            uint8_t a;
            if (dx < 0 || dx >= PANEL_W) continue;
            a = alpha[gy * g->w + gx];
            if (a > 0) buf[dy * PANEL_W + dx] = blend_rgb(buf[dy * PANEL_W + dx], color, a);
        }
    }
}

static void draw_text_clip(uint32_t *buf, int x, int y, const A40Font *font, uint32_t color,
                           const char *utf8, int max_x, int clip_y0, int clip_y1)
{
    const char *p = utf8;
    int cx = x;
    uint32_t cp;
    if (clip_y0 < 0) clip_y0 = 0;
    if (clip_y1 > PANEL_H) clip_y1 = PANEL_H;
    while ((cp = utf8_next(&p)) != 0) {
        const A40Font *gf;
        const A40Glyph *g = glyph_for(font, cp, &gf);
        if (!g) { cx += 10; continue; }
        if (max_x > 0 && cx + g->adv > max_x) break;
        draw_glyph(buf, cx, y, gf, g, color, clip_y0, clip_y1);
        cx += g->adv;
    }
}

static void draw_text(uint32_t *buf, int x, int y, const A40Font *font, uint32_t color,
                      const char *utf8, int max_x)
{
    draw_text_clip(buf, x, y, font, color, utf8, max_x, 0, PANEL_H);
}

static void draw_text_centered_in(uint32_t *buf, Rect r, const A40Font *font, uint32_t color,
                                  const char *utf8)
{
    int tw = measure_text(font, utf8);
    int tx = r.x + (r.w - tw) / 2;
    int ty = r.y + (r.h - (int)font->line_h) / 2 + 2;
    if (tx < r.x + 4) tx = r.x + 4;
    draw_text_clip(buf, tx, ty, font, color, utf8, r.x + r.w - 4, r.y - 4, r.y + r.h + 4);
}

static const char *draw_text_ellipsis(uint32_t *buf, int x, int y, const A40Font *font,
                                      uint32_t color, const char *utf8, int max_x)
{
    /* Draw as much as fits, appending ".." if truncated. Returns tail pointer. */
    const char *p = utf8;
    const char *last_ok = utf8;
    int cx = x;
    uint32_t cp;
    while ((cp = utf8_next(&p)) != 0) {
        const A40Font *gf;
        const A40Glyph *g = glyph_for(font, cp, &gf);
        if (!g) { cx += 10; last_ok = p; continue; }
        if (cx + g->adv > x + max_x) break;
        draw_glyph(buf, cx, y, gf, g, color, 0, PANEL_H);
        cx += g->adv;
        last_ok = p;
    }
    if (*last_ok) {
        int dw = measure_text(font, "..");
        if (cx + dw > x + max_x) cx = x + max_x - dw;
        if (cx > x) draw_text(buf, cx, y, font, color, "..", x + max_x);
    }
    return last_ok;
}

/* wrap text over up to max_lines, return lines used */
static int draw_text_wrap(uint32_t *buf, int x, int y, const A40Font *font, uint32_t color,
                          const char *utf8, int max_w, int line_step, int max_lines)
{
    const char *p = utf8;
    int cx = x, lines = 1;
    uint32_t cp;
    while ((cp = utf8_next(&p)) != 0) {
        const A40Font *gf;
        const A40Glyph *g = glyph_for(font, cp, &gf);
        int adv = g ? (int)g->adv : 10;
        if (cx + adv > x + max_w && cx > x) {
            lines++;
            if (lines > max_lines) break;
            cx = x;
        }
        if (g) draw_glyph(buf, cx, y + (lines - 1) * line_step, gf, g, color, 0, PANEL_H);
        cx += adv;
    }
    return lines;
}

static void draw_btn(uint32_t *buf, Rect r, const char *label, int active, const A40Font *font)
{
    uint32_t fill = active ? COL_GOLD_DARK : COL_BTN_OFF;
    uint32_t border = active ? COL_GOLD : COL_BORDER;
    uint32_t fg = active ? COL_GOLD : COL_TEXT;
    draw_rect(buf, r.x, r.y, r.w, r.h, border);
    draw_rect(buf, r.x + 1, r.y + 1, r.w - 2, r.h - 2, fill);
    draw_text_centered_in(buf, r, font, fg, label);
}

/* ---------------- app data ---------------- */
typedef struct {
    char id[16];
    char title[150];
    char artist[110];
    int dur;
} PanelSong;

typedef struct {
    char name[160];
    char path[160];
    int count;
} PanelDir;

typedef struct {
    char state[12];
    char cur_id[16];
    char cur_title[160];
    char cur_artist[120];
    char cur_srv[128];
    int dur;
    int offset;
    long start_ts;
    int vol;
    int pos;
    int aplay_alive;
} LanState;

typedef struct {
    int page;            /* 0 = music, 1 = photos */
    int list_page;
    int photo_idx;
    int photo_loaded_idx; /* index of frame currently in g_frame_buf, -1 none */
    int photo_pending;    /* 正在后台下载的帧下标+1（0 = 无） */
    uint64_t photo_req_ms; /* 最近一次发起请求的时间（渲染「加载中」用） */
    int photo_rot;        /* 0..3 = 0/90/180/270 clockwise (current photo) */
    int photo_zoom;       /* 0=100% 1=150% 2=200%    (current photo) */
    uint64_t exit_armed_ms;  /* 退出按钮二次确认时间窗（now_ms 值，0=未待确认） */
    int slide_on;
    uint64_t slide_last;
    int running;
    int songs_loaded;
    int photos_loaded;
    int photos_total;
    int cur_song_idx;
    char browse_path[160];   /* "" = roots, "__all__" = flat all songs, "0/xx" = folder */
    char browse_parent[160];
    char browse_name[160];
    char cover_id[20];
    int cover_attempted;
    uint64_t last_action;
    char toast[160];
    uint32_t toast_col;
    uint64_t toast_until;
} PanelUI;

static PanelSong g_songs[MAX_SONGS];      /* playback / list context */
static int g_song_count = 0;
static PanelSong g_bsongs[MAX_SONGS];     /* songs shown in the current browse view */
static int g_bsong_count = 0;
static PanelDir g_dirs[MAX_DIRS];
static int g_dir_count = 0;
static int g_browse_total = 0;
static uint32_t g_cover_buf[COVER_SIZE * COVER_SIZE];
static int g_cover_loaded = 0;
static char g_photo_ids[MAX_PHOTOS][16];
static int g_photo_count = 0;
static int g_photo_fill = 0;                        /* parse base offset for photo_obj_cb */
static uint8_t g_photo_rot[MAX_PHOTOS];             /* per-photo rotation 0..3 */
static uint8_t g_photo_zoom[MAX_PHOTOS];            /* per-photo zoom level 0..2 */
/* 异步照片帧加载状态 */
static int g_ph_pid = -1;
static int g_ph_idx = -1;
static int g_ph_dir = 0;
static int g_ph_retry = 0;
static int g_ph_tries = 0;
static uint64_t g_ph_t0 = 0;
static uint64_t g_ph_deadline = 0;
/* 异步相册列表分页状态 */
static int g_pl_loading = 0;
static int g_pl_off = 0;
static int g_pl_total = 0;
static int g_pl_pid = -1;
static uint64_t g_pl_deadline = 0;
static uint32_t g_frame_buf[PANEL_W * PANEL_H];
static int g_frame_loaded = 0;
static int g_debug_log = 0;   /* 1 when A40_PANEL_DEBUG is set: per-event touch/key logging */

/* ---------------- state reading ---------------- */
static int read_vol(void)
{
    char path[300], buf[32];
    snprintf(path, sizeof(path), "%s/vol", g_data_dir);
    if (read_file_line(path, buf, sizeof(buf)) != 0 || !buf[0]) return 14;
    {
        int v = atoi(buf);
        if (v < 1) v = 1;
        if (v > 120) v = 120;
        return v;
    }
}

static void read_lan_state(LanState *st)
{
    char path[300], buf[256];
    memset(st, 0, sizeof(*st));
    snprintf(path, sizeof(path), "%s/state", g_data_dir);
    if (read_file_line(path, st->state, sizeof(st->state)) != 0) snprintf(st->state, sizeof(st->state), "stopped");
    snprintf(path, sizeof(path), "%s/cur_id", g_data_dir);
    read_file_line(path, st->cur_id, sizeof(st->cur_id));
    snprintf(path, sizeof(path), "%s/cur_title", g_data_dir);
    read_file_line(path, st->cur_title, sizeof(st->cur_title));
    snprintf(path, sizeof(path), "%s/cur_artist", g_data_dir);
    read_file_line(path, st->cur_artist, sizeof(st->cur_artist));
    snprintf(path, sizeof(path), "%s/cur_srv", g_data_dir);
    read_file_line(path, st->cur_srv, sizeof(st->cur_srv));
    snprintf(path, sizeof(path), "%s/cur_dur", g_data_dir);
    if (read_file_line(path, buf, sizeof(buf)) == 0) st->dur = atoi(buf);
    snprintf(path, sizeof(path), "%s/cur_offset", g_data_dir);
    if (read_file_line(path, buf, sizeof(buf)) == 0) st->offset = atoi(buf);
    snprintf(path, sizeof(path), "%s/cur_start", g_data_dir);
    if (read_file_line(path, buf, sizeof(buf)) == 0) st->start_ts = atol(buf);
    st->vol = read_vol();
    /* pos */
    if (strcmp(st->state, "playing") == 0 && st->start_ts > 0) {
        long now = (long)time(NULL);
        int p = st->offset + (int)(now - st->start_ts);
        if (p < 0) p = 0;
        if (st->dur > 0 && p > st->dur) p = st->dur;
        st->pos = p;
    } else {
        int p = st->offset;
        if (p < 0) p = 0;
        if (st->dur > 0 && p > st->dur) p = st->dur;
        st->pos = p;
    }
    /* is aplay alive? */
    st->aplay_alive = 0;
    {
        char ppath[256], pbuf[32];
        snprintf(ppath, sizeof(ppath), "%s/aplay.pid", g_lan_tmp);
        if (read_file_line(ppath, pbuf, sizeof(pbuf)) == 0 && pbuf[0]) {
            char pr[64];
            snprintf(pr, sizeof(pr), "/proc/%s", pbuf);
            if (file_exists(pr)) st->aplay_alive = 1;
        }
    }
}

static void load_srv(void)
{
    char path[300], line[256];
    if (g_srv[0]) return;
    snprintf(path, sizeof(path), "%s/servers.txt", g_data_dir);
    if (read_file_line(path, line, sizeof(line)) == 0 && line[0]) {
        char *tab = strchr(line, '\t');
        if (tab) *tab = 0;
        snprintf(g_srv, sizeof(g_srv), "%s", line);
        return;
    }
    snprintf(path, sizeof(path), "%s/cur_srv", g_data_dir);
    if (read_file_line(path, line, sizeof(line)) == 0 && line[0]) {
        snprintf(g_srv, sizeof(g_srv), "%s", line);
    }
}

/* g_srv from servers.txt already carries the http:// scheme; tolerate both forms */
static const char *srv_scheme(void)
{
    if (strncmp(g_srv, "http://", 7) == 0 || strncmp(g_srv, "https://", 8) == 0) return "";
    return "http://";
}

/* ---------------- tiny JSON extraction (only what the bridge emits) ---------------- */
static int jget_str(const char *obj, const char *key, char *out, size_t outsz)
{
    char pat[48];
    const char *p, *q;
    size_t n = 0;
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    p = strstr(obj, pat);
    if (!p) { if (outsz) out[0] = 0; return -1; }
    q = p + strlen(pat);
    while (*q == ' ' || *q == '\t') q++;
    if (*q != ':') { if (outsz) out[0] = 0; return -1; }
    q++;
    while (*q == ' ' || *q == '\t') q++;
    if (*q != '"') { if (outsz) out[0] = 0; return -1; }
    q++;
    while (*q && *q != '"' && n + 1 < outsz) {
        if (*q == '\\' && q[1]) {
            char c = q[1];
            if (c == 'n') out[n++] = '\n';
            else if (c == 't') out[n++] = '\t';
            else if (c == 'r') out[n++] = '\r';
            else if (c == 'u' && q[2] && q[3] && q[4] && q[5]) {
                unsigned v = 0;
                int k, ok = 1;
                for (k = 0; k < 4; k++) {
                    char h = q[2 + k];
                    v <<= 4;
                    if (h >= '0' && h <= '9') v |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') v |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') v |= (unsigned)(h - 'A' + 10);
                    else { ok = 0; break; }
                }
                if (ok) {
                    if (v < 0x80) out[n++] = (char)v;
                    else if (v < 0x800) {
                        out[n++] = (char)(0xC0 | (v >> 6));
                        out[n++] = (char)(0x80 | (v & 0x3F));
                    } else {
                        out[n++] = (char)(0xE0 | (v >> 12));
                        out[n++] = (char)(0x80 | ((v >> 6) & 0x3F));
                        out[n++] = (char)(0x80 | (v & 0x3F));
                    }
                    q += 6;
                    continue;
                }
                out[n++] = '?';
            } else out[n++] = c;
            q += 2;
            continue;
        }
        out[n++] = *q++;
    }
    out[n] = 0;
    return 0;
}

static int jget_int(const char *obj, const char *key, int *out)
{
    char pat[48];
    const char *p, *q;
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    p = strstr(obj, pat);
    if (!p) return -1;
    q = p + strlen(pat);
    while (*q == ' ' || *q == '\t') q++;
    if (*q != ':') return -1;
    q++;
    while (*q == ' ' || *q == '\t') q++;
    *out = atoi(q);
    return 0;
}

/* split a JSON array of objects; returns count of objects visited */
typedef int (*JsonObjFn)(const char *obj, int idx, void *ctx);

static int walk_json_array(const char *arr_start, JsonObjFn fn, void *ctx)
{
    const char *p = strchr(arr_start, '[');
    int count = 0;
    if (!p) return 0;
    p++;
    while (*p) {
        const char *obj, *q;
        int depth = 0, instr = 0;
        char objbuf[1024];
        size_t olen;
        while (*p && *p != '{' && *p != ']') p++;
        if (*p != '{') break;
        obj = p;
        q = p + 1;
        depth = 1;
        instr = 0;
        while (*q && depth > 0) {
            if (instr) {
                if (*q == '\\' && q[1]) q += 2;
                else { if (*q == '"') instr = 0; q++; }
            } else if (*q == '"') { instr = 1; q++; }
            else if (*q == '{') { depth++; q++; }
            else if (*q == '}') { depth--; q++; }
            else q++;
        }
        olen = (size_t)(q - obj);
        if (olen >= sizeof(objbuf)) olen = sizeof(objbuf) - 1;
        memcpy(objbuf, obj, olen);
        objbuf[olen] = 0;
        if (fn(objbuf, count, ctx) != 0) break;
        count++;
        p = q;
    }
    return count;
}

typedef struct { PanelSong *arr; int max; int count; } SongsCtx;

static int song_obj_cb(const char *obj, int idx, void *ctx)
{
    SongsCtx *sc = (SongsCtx *)ctx;
    PanelSong *s;
    if (idx >= sc->max) return 1;
    s = &sc->arr[idx];
    memset(s, 0, sizeof(*s));
    if (jget_str(obj, "id", s->id, sizeof(s->id)) != 0) return 1;
    jget_str(obj, "title", s->title, sizeof(s->title));
    jget_str(obj, "artist", s->artist, sizeof(s->artist));
    jget_int(obj, "dur", &s->dur);
    if (s->dur < 0) s->dur = 0;
    if (!s->title[0]) snprintf(s->title, sizeof(s->title), "?");
    sc->count = idx + 1;
    return 0;
}

static int parse_songs_json_into(const char *js, PanelSong *arr, int max)
{
    const char *p = strstr(js, "\"songs\"");
    SongsCtx sc;
    sc.arr = arr; sc.max = max; sc.count = 0;
    if (p) walk_json_array(p, song_obj_cb, &sc);
    return sc.count;
}

static int dir_obj_cb(const char *obj, int idx, void *ctx)
{
    (void)ctx;
    if (idx >= MAX_DIRS) return 1;
    memset(&g_dirs[idx], 0, sizeof(g_dirs[idx]));
    if (jget_str(obj, "name", g_dirs[idx].name, sizeof(g_dirs[idx].name)) != 0) return 1;
    jget_str(obj, "path", g_dirs[idx].path, sizeof(g_dirs[idx].path));
    jget_int(obj, "count", &g_dirs[idx].count);
    g_dir_count = idx + 1;
    return 0;
}

static void parse_dirs_json(const char *js)
{
    const char *p = strstr(js, "\"dirs\"");
    g_dir_count = 0;
    if (p) walk_json_array(p, dir_obj_cb, NULL);
}

typedef struct { int total; } PhotosCtx;

static int photo_obj_cb(const char *obj, int idx, void *ctx)
{
    int k = g_photo_fill + idx;
    (void)ctx;
    if (k >= MAX_PHOTOS) return 1;
    if (jget_str(obj, "id", g_photo_ids[k], sizeof(g_photo_ids[k])) != 0) return 1;
    if (k + 1 > g_photo_count) g_photo_count = k + 1;
    return 0;
}

/* parse one /api/photos page that starts at global index `base` */
static void parse_photos_page(const char *js, int base, int *out_total)
{
    const char *arr = strstr(js, "\"photos\"");
    int total = *out_total;
    jget_int(js, "total", &total);
    *out_total = total;
    if (!arr) return;
    g_photo_fill = base;
    walk_json_array(arr, photo_obj_cb, NULL);
}

/* ---------------- url encode ---------------- */
static void url_encode(const char *in, char *out, size_t outsz)
{
    static const char *hex = "0123456789ABCDEF";
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)in;
    for (; *p && n + 4 < outsz; p++) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out[n++] = (char)c;
        } else {
            out[n++] = '%';
            out[n++] = hex[c >> 4];
            out[n++] = hex[c & 15];
        }
    }
    out[n] = 0;
}

/* ---------------- process helpers (device only) ---------------- */
#ifndef PANEL_HOST_PREVIEW
static int run_child(char *const argv[], int timeout_ms)
{
    pid_t pid = fork();
    int status = 0;
    uint64_t t0;
    if (pid < 0) return -1;
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
            if (fd > 2) close(fd);
        }
        execv(argv[0], argv);
        _exit(127);
    }
    t0 = now_ms();
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (r < 0) break;
        if ((int)(now_ms() - t0) > timeout_ms) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            return -2;
        }
        usleep(30000);
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -3;
}
#endif

static int download_to_file(const char *url, const char *out, int timeout_s)
{
#ifdef PANEL_HOST_PREVIEW
    (void)url; (void)out; (void)timeout_s;
    return -1;
#else
    char ts[16];
    char *argv[9];
    snprintf(ts, sizeof(ts), "%d", timeout_s);
    argv[0] = g_busybox;
    argv[1] = "wget";
    argv[2] = "-q";
    argv[3] = "-T";
    argv[4] = ts;
    argv[5] = "-O";
    argv[6] = (char *)out;
    argv[7] = (char *)url;
    argv[8] = NULL;
    {
        int rc = run_child(argv, (timeout_s + 3) * 1000);
        panel_log("download rc=%d url=%s out=%s", rc, url, out);
        return rc;
    }
#endif
}

/* Async lan action: double-fork so the worker is reparented to init (no zombie,
 * no SIGCHLD handler needed - a global reaper would swallow our own children's
 * exit codes in run_child()/lan_action_sync()). */
static void lan_action(const char *action, const char *qs)
{
#ifdef PANEL_HOST_PREVIEW
    (void)action; (void)qs;
#else
    pid_t pid = fork();
    if (pid == 0) {
        int fd;
        pid_t g;
        setsid();
        g = fork();
        if (g != 0) _exit(0);
        fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
            if (fd > 2) close(fd);
        }
        setenv("QUERY_STRING", qs ? qs : "", 1);
        setenv("REQUEST_METHOD", "GET", 1);
        execl("/xbin/busybox", "sh", g_lan_sh, action, (char *)NULL);
        _exit(127);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
    panel_log("lan_action %s pid=%ld", action, (long)pid);
#endif
}

/* Run a40_lan.sh synchronously and wait (bounded) for it to finish.
 * Used on panel exit so the LAN stream is really stopped and the stock mixer
 * routes are restored before the stock UI takes over. */
static int lan_action_sync(const char *action, const char *qs, int timeout_ms)
{
#ifdef PANEL_HOST_PREVIEW
    (void)action; (void)qs; (void)timeout_ms;
    return 0;
#else
    pid_t pid = fork();
    int status = 0, waited = 0, rc = 0;
    if (pid < 0) { panel_log("lan_action_sync fork failed"); return -1; }
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
            if (fd > 2) close(fd);
        }
        setenv("QUERY_STRING", qs ? qs : "", 1);
        setenv("REQUEST_METHOD", "GET", 1);
        execl("/xbin/busybox", "sh", g_lan_sh, action, (char *)NULL);
        _exit(127);
    }
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            break;
        }
        if (w < 0) { rc = -1; break; }
        if (waited >= timeout_ms) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            rc = -2;
            break;
        }
        { struct timespec ts = {0, 50000000L}; nanosleep(&ts, NULL); }
        waited += 50;
    }
    panel_log("lan_action_sync %s rc=%d waited=%dms", action, rc, waited);
    return rc;
#endif
}

/* ---------------- network status (WiFi IP + bridge ping) ---------------- */
static char g_net_ip[24] = "";
static int g_net_wifi = 0;        /* 1 = wlan0 has an IPv4 address */
static int g_net_bridge = 0;      /* 0 = unknown/checking, 1 = ok, -1 = down */
static int g_net_chk_pid = -1;
static uint64_t g_net_chk_deadline = 0;
static uint64_t g_net_next_wifi = 0;
static uint64_t g_net_next_bridge = 0;

static void net_refresh_wifi(void)
{
#ifdef PANEL_HOST_PREVIEW
    g_net_wifi = 1;
    if (!g_net_ip[0]) snprintf(g_net_ip, sizeof(g_net_ip), "192.168.101.203");
#else
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq ifr;
    g_net_wifi = 0;
    g_net_ip[0] = 0;
    if (s >= 0) {
        memset(&ifr, 0, sizeof(ifr));
        strncpy(ifr.ifr_name, "wlan0", IFNAMSIZ - 1);
        if (ioctl(s, SIOCGIFADDR, &ifr) == 0) {
            struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
            if (sin->sin_addr.s_addr != 0) {
                const char *ip = inet_ntoa(sin->sin_addr);
                if (ip && ip[0]) {
                    snprintf(g_net_ip, sizeof(g_net_ip), "%s", ip);
                    g_net_wifi = 1;
                }
            }
        }
        close(s);
    }
#endif
}

static void net_poll_bridge(uint64_t tnow)
{
#ifdef PANEL_HOST_PREVIEW
    (void)tnow;
    if (!g_net_bridge) g_net_bridge = 1;
#else
    if (g_net_chk_pid > 0) {
        int status = 0;
        pid_t r = waitpid(g_net_chk_pid, &status, WNOHANG);
        if (r == g_net_chk_pid) {
            g_net_bridge = (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 1 : -1;
            g_net_chk_pid = -1;
            panel_log("net: bridge=%d ip=%s", g_net_bridge, g_net_ip);
        } else if (r < 0) {
            g_net_chk_pid = -1;
            g_net_bridge = -1;
        } else if (tnow > g_net_chk_deadline) {
            kill(g_net_chk_pid, SIGKILL);
            waitpid(g_net_chk_pid, &status, 0);
            g_net_chk_pid = -1;
            g_net_bridge = -1;
            panel_log("net: bridge=timeout ip=%s", g_net_ip);
        }
    }
    if (g_net_chk_pid < 0 && tnow >= g_net_next_bridge && g_net_wifi && g_srv[0]) {
        char url[360];
        pid_t pid;
        snprintf(url, sizeof(url), "%s%s/api/ping", srv_scheme(), g_srv);
        pid = fork();
        if (pid == 0) {
            int fd = open("/dev/null", O_RDWR);
            if (fd >= 0) {
                dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
                if (fd > 2) close(fd);
            }
            execl(g_busybox, "wget", "-q", "-T", "2", "-O", "/dev/null", url, (char *)NULL);
            _exit(127);
        }
        if (pid > 0) {
            g_net_chk_pid = pid;
            g_net_chk_deadline = tnow + 2500;
            g_net_next_bridge = tnow + 5000;
        }
    }
#endif
}

/* ---------------- loading data ---------------- */
static void load_songs(PanelUI *ui)
{
    char path[320];
    char *js;
    snprintf(path, sizeof(path), "%s/songs.json", g_tmp_dir);
    if (g_srv[0]) {
        char url[360];
        snprintf(url, sizeof(url), "%s%s/api/songs?limit=500&offset=0", srv_scheme(), g_srv);
        download_to_file(url, path, 20);
    }
    js = read_text_file(path, NULL);
    if (!js) { g_song_count = 0; ui->songs_loaded = 1; return; }
    g_song_count = parse_songs_json_into(js, g_songs, MAX_SONGS);
    free(js);
    ui->songs_loaded = 1;
    panel_log("songs loaded: %d", g_song_count);
}

static void load_photos_list(PanelUI *ui)
{
    char path[320];
    int total = 0, off = 0;
    snprintf(path, sizeof(path), "%s/photos.json", g_tmp_dir);
    g_photo_count = 0;
    ui->photos_total = 0;
    if (g_srv[0]) {
        /* 分页把整本相册都拉下来（桥 /api/photos 单页最多 500）：以前只取前 500 张，
         * 7772 张里 7000+ 张永远轮不到 → 用户看到「很多照片被跳过」。 */
        while (off < MAX_PHOTOS) {
            char url[360];
            char *js;
            int before = g_photo_count;
            snprintf(url, sizeof(url), "%s%s/api/photos?limit=%d&offset=%d", srv_scheme(), g_srv, PHOTO_PAGE, off);
            if (download_to_file(url, path, 20) != 0) break;
            js = read_text_file(path, NULL);
            if (!js) break;
            parse_photos_page(js, off, &total);
            free(js);
            if (g_photo_count <= before) break;      /* 空页 / 解析失败 */
            off = g_photo_count;
            if (total > 0 && off >= total) break;
        }
    }
    if (g_photo_count == 0) {
        /* 宿主预览 / 桥不可用：用本地缓存的 photos.json 兜底 */
        char *js = read_text_file(path, NULL);
        if (js) { parse_photos_page(js, 0, &total); free(js); }
    }
    ui->photos_total = total > 0 ? total : g_photo_count;
    ui->photos_loaded = 1;
    panel_log("photos loaded: %d (total %d)", g_photo_count, ui->photos_total);
}

static int photo_zoom_pct(const PanelUI *ui)
{
    int z = ui->photo_zoom;
    if (z < 0) z = 0;
    if (z > 2) z = 2;
    return 100 + z * 50;
}

static int load_photo_frame(PanelUI *ui, int idx)
{
    char path[320], url[360];
    FILE *fp;
    size_t want = (size_t)PANEL_W * PANEL_H * 4;
    if (idx < 0 || idx >= g_photo_count) return -1;
    snprintf(path, sizeof(path), "%s/frame.raw", g_tmp_dir);
    if (g_srv[0]) {
        snprintf(url, sizeof(url), "%s%s/api/photo?id=%s&frame=1&rot=%d&zoom=%d",
                 srv_scheme(), g_srv, g_photo_ids[idx], (ui->photo_rot & 3) * 90, photo_zoom_pct(ui));
        download_to_file(url, path, 12);
    }
    fp = fopen(path, "rb");
    if (!fp) return -1;
    {
        size_t n = fread(g_frame_buf, 1, want, fp);
        fclose(fp);
        if (n != want) return -1;
    }
    g_frame_loaded = 1;
    ui->photo_loaded_idx = idx;
    return 0;
}

/* ---------------- 异步加载：操作立刻反馈，网络下载丢给后台 wget ----------------
 * 以前 load_photo_frame 在主线程里同步 wget，点一下要等 0.3~1s 甚至超时 12s，界面卡死；
 * 现在请求只 fork 一个后台 wget 立刻返回，主循环 poll 到完成再把帧读进 g_frame_buf。 */
static void photo_step(PanelUI *ui, int d);
static void photo_step_ex(PanelUI *ui, int d, int is_retry);
static void photos_list_kick(PanelUI *ui);
static void show_toast(PanelUI *ui, uint32_t col, const char *fmt, ...);

static void frame_path_buf(char *out, size_t n)
{
    snprintf(out, n, "%s/frame.raw", g_tmp_dir);
}

static void photo_request(PanelUI *ui, int idx)
{
    if (idx < 0 || idx >= g_photo_count) return;
#ifdef PANEL_HOST_PREVIEW
    if (load_photo_frame(ui, idx) == 0) ui->photo_loaded_idx = idx;
    ui->photo_pending = 0;
#else
    if (!g_srv[0]) return;
    {
        char url[360], path[320];
        pid_t pid;
        if (g_ph_pid > 0) { kill(g_ph_pid, SIGKILL); waitpid(g_ph_pid, NULL, 0); g_ph_pid = -1; }
        frame_path_buf(path, sizeof(path));
        snprintf(url, sizeof(url), "%s%s/api/photo?id=%s&frame=1&rot=%d&zoom=%d",
                 srv_scheme(), g_srv, g_photo_ids[idx], (ui->photo_rot & 3) * 90, photo_zoom_pct(ui));
        pid = fork();
        if (pid == 0) {
            int fd = open("/dev/null", O_RDWR);
            if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
            execl(g_busybox, "wget", "-q", "-T", "12", "-O", path, url, (char *)NULL);
            _exit(127);
        }
        if (pid > 0) {
            g_ph_pid = pid; g_ph_idx = idx; g_ph_t0 = now_ms(); g_ph_deadline = g_ph_t0 + 9000;
            ui->photo_pending = idx + 1; ui->photo_req_ms = g_ph_t0;
            panel_log("frame req idx=%d rot=%d zoom=%d", idx, (ui->photo_rot & 3) * 90, photo_zoom_pct(ui));
        }
    }
#endif
}

static void photo_poll(PanelUI *ui, uint64_t tnow, int *need_redraw)
{
#ifdef PANEL_HOST_PREVIEW
    (void)ui; (void)tnow; (void)need_redraw;
#else
    int status = 0;
    pid_t r;
    if (g_ph_pid <= 0) return;
    r = waitpid(g_ph_pid, &status, WNOHANG);
    if (r == g_ph_pid) {
        int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        int idx = g_ph_idx;
        g_ph_pid = -1;
        if (ok) {
            char path[320];
            FILE *fp;
            size_t want = (size_t)PANEL_W * PANEL_H * 4, n = 0;
            frame_path_buf(path, sizeof(path));
            fp = fopen(path, "rb");
            if (fp) { n = fread(g_frame_buf, 1, want, fp); fclose(fp); }
            if (n == want) {
                g_frame_loaded = 1;
                ui->photo_loaded_idx = idx;
                ui->photo_pending = 0;
                g_ph_retry = 0;
                g_ph_tries = 0;
                panel_log("frame ok idx=%d rot=%d zoom=%d %llums", idx, (ui->photo_rot & 3) * 90,
                          photo_zoom_pct(ui), (unsigned long long)(tnow - g_ph_t0));
                *need_redraw = 1;
                return;
            }
            panel_log("frame short read idx=%d n=%zu", idx, n);
        } else {
            panel_log("frame fail idx=%d rc=%d", idx, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        }
        ui->photo_pending = 0;
        *need_redraw = 1;
        if (g_ph_retry && g_ph_tries < 16) { g_ph_tries++; photo_step_ex(ui, g_ph_dir, 1); }
        else { g_ph_retry = 0; g_ph_tries = 0; show_toast(ui, COL_RED, "加载失败"); }
        return;
    }
    if (r < 0 || tnow > g_ph_deadline) {
        kill(g_ph_pid, SIGKILL);
        waitpid(g_ph_pid, NULL, 0);
        panel_log("frame timeout idx=%d", g_ph_idx);
        g_ph_pid = -1;
        ui->photo_pending = 0;
        *need_redraw = 1;
        if (g_ph_retry && g_ph_tries < 16) { g_ph_tries++; photo_step_ex(ui, g_ph_dir, 1); }
        else { g_ph_retry = 0; g_ph_tries = 0; show_toast(ui, COL_RED, "加载超时"); }
    }
#endif
}

/* ---- 相册列表：分页后台加载（16 页 × 500），进页面立刻显示「正在加载相册 x/y」 ---- */
static void photos_list_kick(PanelUI *ui)
{
#ifdef PANEL_HOST_PREVIEW
    (void)ui;
#else
    char url[360], path[320];
    pid_t pid;
    if (g_pl_pid > 0) { kill(g_pl_pid, SIGKILL); waitpid(g_pl_pid, NULL, 0); g_pl_pid = -1; }
    snprintf(path, sizeof(path), "%s/photos.json", g_tmp_dir);
    snprintf(url, sizeof(url), "%s%s/api/photos?limit=%d&offset=%d", srv_scheme(), g_srv, PHOTO_PAGE, g_pl_off);
    pid = fork();
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
        execl(g_busybox, "wget", "-q", "-T", "12", "-O", path, url, (char *)NULL);
        _exit(127);
    }
    if (pid > 0) {
        g_pl_pid = pid;
        g_pl_deadline = now_ms() + 8000;
        panel_log("photos list req offset=%d", g_pl_off);
    }
#endif
}

static void photos_list_start(PanelUI *ui)
{
#ifdef PANEL_HOST_PREVIEW
    load_photos_list(ui);
#else
    if (!g_srv[0]) { load_photos_list(ui); return; }
    g_photo_count = 0;
    ui->photos_total = 0;
    g_pl_off = 0;
    g_pl_total = 0;
    g_pl_loading = 1;
    photos_list_kick(ui);
#endif
}

static void photos_list_poll(PanelUI *ui, uint64_t tnow, int *need_redraw)
{
#ifdef PANEL_HOST_PREVIEW
    (void)ui; (void)tnow; (void)need_redraw;
#else
    int status = 0;
    pid_t r;
    int ok = 0;
    if (!g_pl_loading || g_pl_pid <= 0) return;
    r = waitpid(g_pl_pid, &status, WNOHANG);
    if (r == 0) {
        if (tnow <= g_pl_deadline) return;
        kill(g_pl_pid, SIGKILL);
        waitpid(g_pl_pid, &status, 0);
        panel_log("photos list timeout offset=%d count=%d", g_pl_off, g_photo_count);
        g_pl_pid = -1;
        g_pl_loading = 0;
        ui->photos_loaded = 1;
        ui->photos_total = g_pl_total > 0 ? g_pl_total : g_photo_count;
        *need_redraw = 1;
        return;
    }
    if (r == g_pl_pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) ok = 1;
    g_pl_pid = -1;
    if (ok) {
        char path[320];
        char *js;
        int before = g_photo_count;
        snprintf(path, sizeof(path), "%s/photos.json", g_tmp_dir);
        js = read_text_file(path, NULL);
        if (js) { parse_photos_page(js, g_pl_off, &g_pl_total); free(js); }
        if (g_photo_count <= before || (g_pl_total > 0 && g_photo_count >= g_pl_total) || g_photo_count >= MAX_PHOTOS) {
            g_pl_loading = 0;
            ui->photos_loaded = 1;
            ui->photos_total = g_pl_total > 0 ? g_pl_total : g_photo_count;
            panel_log("photos loaded: %d (total %d)", g_photo_count, ui->photos_total);
        } else {
            g_pl_off = g_photo_count;
            photos_list_kick(ui);
        }
    } else {
        g_pl_loading = 0;
        ui->photos_loaded = 1;
        ui->photos_total = g_pl_total > 0 ? g_pl_total : g_photo_count;
        panel_log("photos list stop: rc=%d count=%d", WIFEXITED(status) ? WEXITSTATUS(status) : -1, g_photo_count);
    }
    /* 第一页到了但还没显示任何帧 → 立刻请求第一张 */
    if (ui->page == 1 && g_photo_count > 0 && ui->photo_loaded_idx < 0 && ui->photo_pending == 0) {
        ui->photo_rot = g_photo_rot[0] & 3;
        ui->photo_zoom = g_photo_zoom[0] % 3;
        photo_request(ui, 0);
    }
    *need_redraw = 1;
#endif
}

/* ---------------- folder browsing + cover art ---------------- */
static void commit_browse_songs(int force)
{
    if (g_bsong_count > 0) {
        memcpy(g_songs, g_bsongs, sizeof(PanelSong) * (size_t)g_bsong_count);
        g_song_count = g_bsong_count;
    } else if (force) {
        g_song_count = 0;
    }
}

static void load_browse(PanelUI *ui, const char *path)
{
    char fpath[320], url[480], enc[420];
    char *js;
    if (strcmp(path, "__all__") == 0) {
        snprintf(fpath, sizeof(fpath), "%s/songs.json", g_tmp_dir);
        if (g_srv[0]) {
            snprintf(url, sizeof(url), "%s%s/api/songs?limit=500&offset=0", srv_scheme(), g_srv);
            download_to_file(url, fpath, 20);
        }
        g_dir_count = 0;
        g_bsong_count = 0;
        js = read_text_file(fpath, NULL);
        if (js) {
            g_bsong_count = parse_songs_json_into(js, g_bsongs, MAX_SONGS);
            free(js);
        }
        snprintf(ui->browse_path, sizeof(ui->browse_path), "__all__");
        snprintf(ui->browse_parent, sizeof(ui->browse_parent), "");
        snprintf(ui->browse_name, sizeof(ui->browse_name), "全部歌曲");
        commit_browse_songs(1);
    } else {
        snprintf(fpath, sizeof(fpath), "%s/browse.json", g_tmp_dir);
        if (g_srv[0]) {
            url_encode(path, enc, sizeof(enc));
            snprintf(url, sizeof(url), "%s%s/api/browse?path=%s", srv_scheme(), g_srv, enc);
            download_to_file(url, fpath, 15);
        }
        g_dir_count = 0;
        g_bsong_count = 0;
        js = read_text_file(fpath, NULL);
        if (!js) {
            panel_log("browse load failed: '%s'", path);
            return;
        }
        jget_int(js, "total", &g_browse_total);
        snprintf(ui->browse_path, sizeof(ui->browse_path), "%s", path);
        jget_str(js, "parent", ui->browse_parent, sizeof(ui->browse_parent));
        jget_str(js, "name", ui->browse_name, sizeof(ui->browse_name));
        parse_dirs_json(js);
        g_bsong_count = parse_songs_json_into(js, g_bsongs, MAX_SONGS);
        free(js);
        if (path[0] == 0) {
            /* root screen: prepend a virtual "all songs" folder */
            int n = g_dir_count;
            if (n >= MAX_DIRS) n = MAX_DIRS - 1;
            memmove(&g_dirs[1], &g_dirs[0], sizeof(PanelDir) * (size_t)n);
            memset(&g_dirs[0], 0, sizeof(PanelDir));
            snprintf(g_dirs[0].name, sizeof(g_dirs[0].name), "全部歌曲");
            snprintf(g_dirs[0].path, sizeof(g_dirs[0].path), "__all__");
            g_dirs[0].count = g_browse_total;
            g_dir_count = n + 1;
        } else {
            commit_browse_songs(0);
        }
    }
    ui->list_page = 0;
    panel_log("browse %s: dirs=%d songs=%d playlist=%d", ui->browse_path, g_dir_count, g_bsong_count, g_song_count);
}

static int browse_has_up(PanelUI *ui)
{
    return ui->browse_path[0] != 0;
}

static int list_entry_count(PanelUI *ui)
{
    return (browse_has_up(ui) ? 1 : 0) + g_dir_count + g_bsong_count;
}

static void load_cover(PanelUI *ui, const char *sid)
{
    char path[320], url[480], enc_id[32];
    FILE *fp;
    size_t want = (size_t)COVER_SIZE * COVER_SIZE * 4;
    g_cover_loaded = 0;
    ui->cover_attempted = 1;
    snprintf(ui->cover_id, sizeof(ui->cover_id), "%s", sid ? sid : "");
    if (!sid || !sid[0]) return;
    snprintf(path, sizeof(path), "%s/cover.raw", g_tmp_dir);
#ifndef PANEL_HOST_PREVIEW
    if (!g_srv[0]) return;
    url_encode(sid, enc_id, sizeof(enc_id));
    snprintf(url, sizeof(url), "%s%s/api/cover?id=%s&raw=1&size=%d",
             srv_scheme(), g_srv, enc_id, COVER_SIZE);
    download_to_file(url, path, 8);
#else
    (void)url; (void)enc_id;
#endif
    fp = fopen(path, "rb");
    if (fp) {
        size_t n = fread(g_cover_buf, 1, want, fp);
        fclose(fp);
        if (n == want) g_cover_loaded = 1;
    }
    panel_log("cover %s: %s", sid, g_cover_loaded ? "ok" : "none");
}

static void cover_sync(PanelUI *ui, LanState *st)
{
    const char *sid = NULL;
    if (st->cur_id[0]) sid = st->cur_id;
    else if (ui->cur_song_idx >= 0 && ui->cur_song_idx < g_song_count) sid = g_songs[ui->cur_song_idx].id;
    if (!sid || !sid[0]) {
        if (ui->cover_attempted) {
            ui->cover_attempted = 0;
            ui->cover_id[0] = 0;
            g_cover_loaded = 0;
        }
        return;
    }
    if (ui->cover_attempted && strcmp(ui->cover_id, sid) == 0) return;
    load_cover(ui, sid);
}

/* ---------------- actions ---------------- */
static void show_toast(PanelUI *ui, uint32_t col, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ui->toast, sizeof(ui->toast), fmt, ap);
    va_end(ap);
    ui->toast_col = col;
    ui->toast_until = now_ms() + 1800;
}

static void do_play_song(PanelUI *ui, int idx)
{
    char t[400], a[320], se[260], qs[1200];
    if (idx < 0 || idx >= g_song_count) return;
    if (!g_srv[0]) { show_toast(ui, COL_RED, "未找到电脑桥"); return; }
    url_encode(g_songs[idx].title, t, sizeof(t));
    url_encode(g_songs[idx].artist, a, sizeof(a));
    url_encode(g_srv, se, sizeof(se));
    snprintf(qs, sizeof(qs), "srv=%s&id=%s&title=%s&artist=%s&dur=%d",
             se, g_songs[idx].id, t, a, g_songs[idx].dur);
    ui->cur_song_idx = idx;
    ui->last_action = now_ms();
    lan_action("lan_play", qs);
    show_toast(ui, COL_GOLD, "正在播放: %s", g_songs[idx].title);
}

static int resolve_cur_idx(PanelUI *ui, LanState *st)
{
    int i;
    if (st->cur_id[0]) {
        for (i = 0; i < g_song_count; i++) {
            if (strcmp(g_songs[i].id, st->cur_id) == 0) return i;
        }
    }
    if (ui->cur_song_idx >= 0 && ui->cur_song_idx < g_song_count) return ui->cur_song_idx;
    return -1;
}

static void do_next(PanelUI *ui, LanState *st)
{
    int idx, nxt;
    if (!g_song_count) return;
    read_lan_state(st);   /* st 每秒才刷新一次，连点/刚起播时先用盘上最新状态 */
    idx = resolve_cur_idx(ui, st);
    nxt = (idx < 0) ? 0 : (idx + 1) % g_song_count;
    do_play_song(ui, nxt);
}

static void do_prev(PanelUI *ui, LanState *st)
{
    int idx, prv;
    if (!g_song_count) return;
    read_lan_state(st);
    idx = resolve_cur_idx(ui, st);
    prv = (idx <= 0) ? g_song_count - 1 : idx - 1;
    do_play_song(ui, prv);
}

static void do_toggle_play(PanelUI *ui, LanState *st)
{
    read_lan_state(st);   /* 起播/暂停后 1s 内的点按必须按最新状态决定 pause/resume */
    if (strcmp(st->state, "playing") == 0) {
        ui->last_action = now_ms();
        lan_action("lan_pause", "");
        show_toast(ui, COL_CYAN, "已暂停");
    } else if (strcmp(st->state, "paused") == 0 || strcmp(st->state, "ended") == 0) {
        ui->last_action = now_ms();
        lan_action("lan_resume", "");
        show_toast(ui, COL_GOLD, "继续播放");
    } else {
        if (g_song_count) {
            int idx = resolve_cur_idx(ui, st);
            if (idx < 0 || idx >= g_song_count) idx = 0;
            do_play_song(ui, idx);
        }
    }
}

static void do_vol(PanelUI *ui, LanState *st, int delta)
{
    char qs[32];
    int v = read_vol() + delta;
    if (v < 1) v = 1;
    if (v > 120) v = 120;
    snprintf(qs, sizeof(qs), "val=%d", v);
    lan_action("lan_volume", qs);
    st->vol = v;
    ui->last_action = now_ms();
}

static int photo_cur_idx(const PanelUI *ui)
{
    if (ui->photo_pending > 0) return ui->photo_pending - 1;
    return ui->photo_loaded_idx;
}

static void photo_step_ex(PanelUI *ui, int d, int is_retry)
{
    int n;
    if (g_photo_count <= 0) return;
    n = photo_cur_idx(ui);
    n += d;
    if (n < 0) n = g_photo_count - 1;
    if (n >= g_photo_count) n = 0;
    if (!is_retry) g_ph_tries = 0;
    g_ph_dir = d;
    g_ph_retry = 1;
    ui->photo_rot = g_photo_rot[n] & 3;
    ui->photo_zoom = g_photo_zoom[n] % 3;
    photo_request(ui, n);   /* 立刻返回，帧由后台 wget 拉，主循环 poll */
}

static void photo_step(PanelUI *ui, int d)
{
    photo_step_ex(ui, d, 0);
}

static void enter_photos(PanelUI *ui)
{
    ui->page = 1;
    if (!ui->photos_loaded) {
        photos_list_start(ui);   /* 异步分页；第一页到后 photos_list_poll 会请求第一张 */
        return;
    }
    if (g_photo_count > 0) {
        if (ui->photo_loaded_idx < 0 && ui->photo_pending == 0) {
            ui->photo_rot = g_photo_rot[0] & 3;
            ui->photo_zoom = g_photo_zoom[0] % 3;
            g_ph_retry = 0;
            photo_request(ui, 0);
        }
    } else {
        show_toast(ui, COL_RED, "相册为空");
    }
}

/* 旋转 90° / 放大缩小：状态按图记（换走再回来还记得），改完重新向桥要一帧（异步） */
static void photo_reload(PanelUI *ui, int idx)
{
    if (idx < 0 || idx >= g_photo_count) return;
    g_ph_retry = 0;
    photo_request(ui, idx);
}

static void photo_rotate(PanelUI *ui)
{
    int idx = photo_cur_idx(ui);
    if (idx < 0 || idx >= g_photo_count) return;
    ui->photo_rot = (ui->photo_rot + 1) & 3;
    g_photo_rot[idx] = (uint8_t)ui->photo_rot;
    photo_reload(ui, idx);
}

static void photo_zoom_step(PanelUI *ui, int d)
{
    int idx = photo_cur_idx(ui);
    if (idx < 0 || idx >= g_photo_count) return;
    ui->photo_zoom += d;
    if (ui->photo_zoom < 0) ui->photo_zoom = 0;
    if (ui->photo_zoom > 2) ui->photo_zoom = 2;
    g_photo_zoom[idx] = (uint8_t)ui->photo_zoom;
    photo_reload(ui, idx);
}

/* 「退出」按钮二次确认：3 秒内再按一次才真退（以前误触一次面板就关了，像是崩溃） */
static int tap_exit(PanelUI *ui)
{
    uint64_t now = now_ms();
    if (ui->exit_armed_ms && now - ui->exit_armed_ms < 3000) {
        panel_log("exit confirmed by user");
        ui->running = 0;
        return 1;
    }
    ui->exit_armed_ms = now;
    panel_log("exit armed: tap again within 3s");
    show_toast(ui, COL_GOLD, "再按一次「退出」确认");
    return 1;
}

/* ---------------- layout rects (big-font / big-button layout, 480x800) ---------------- */
static Rect R_btn_music(void)   { Rect r = {306, 8, 84, 54}; return r; }
static Rect R_btn_photos(void)  { Rect r = {300, 8, 92, 54}; return r; }
static Rect R_btn_exit(void)    { Rect r = {400, 8, 74, 54}; return r; }
static Rect R_p_btn_music(void) { Rect r = {306, 8, 84, 54}; return r; }
static Rect R_p_btn_exit(void)  { Rect r = {398, 8, 76, 54}; return r; }
static Rect R_prev(void)        { Rect r = {12, 214, 145, 80}; return r; }
static Rect R_toggle(void)      { Rect r = {167, 214, 146, 80}; return r; }
static Rect R_next(void)        { Rect r = {323, 214, 145, 80}; return r; }
static Rect R_volm(void)        { Rect r = {12, 304, 220, 68}; return r; }
static Rect R_volp(void)        { Rect r = {248, 304, 220, 68}; return r; }
static Rect R_prevpage(void)    { Rect r = {286, 378, 90, 60}; return r; }
static Rect R_nextpage(void)    { Rect r = {384, 378, 90, 60}; return r; }
static Rect R_song_row(int i)   { Rect r = {10, 452 + i * 86, 460, 80}; return r; }
/* 两行按钮：38px 高时 26px 字会顶出框底被屏幕边缘裁掉，改成 44px 并把整块上移 */
static Rect R_p_prev(void)      { Rect r = {8, 702, 150, 44}; return r; }
static Rect R_p_slide(void)     { Rect r = {164, 702, 152, 44}; return r; }
static Rect R_p_next(void)      { Rect r = {322, 702, 150, 44}; return r; }
static Rect R_p_rot(void)       { Rect r = {8, 750, 150, 44}; return r; }
static Rect R_p_zoomin(void)    { Rect r = {164, 750, 152, 44}; return r; }
static Rect R_p_zoomout(void)   { Rect r = {322, 750, 150, 44}; return r; }

static int pt_in_rect(int x, int y, Rect r)
{
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

/* ---------------- rendering ---------------- */
static void fmt_time(char *out, size_t n, int sec)
{
    if (sec < 0) sec = 0;
    snprintf(out, n, "%d:%02d", sec / 60, sec % 60);
}

static void draw_net_status_music(uint32_t *buf)
{
    char l1[48], l2[48];
    uint32_t c1, c2;
    if (g_net_wifi && g_net_ip[0]) {
        snprintf(l1, sizeof(l1), "%s", g_net_ip);
        c1 = COL_CYAN;
    } else {
        snprintf(l1, sizeof(l1), "WiFi 未连接");
        c1 = COL_RED;
    }
    if (!g_net_wifi) {
        snprintf(l2, sizeof(l2), "电脑桥离线");
        c2 = COL_MUTED;
    } else if (g_net_bridge > 0) {
        snprintf(l2, sizeof(l2), "电脑桥在线");
        c2 = COL_GREEN;
    } else if (g_net_bridge < 0) {
        snprintf(l2, sizeof(l2), "电脑桥离线");
        c2 = COL_RED;
    } else {
        snprintf(l2, sizeof(l2), "电脑桥检测中");
        c2 = COL_MUTED;
    }
    draw_text(buf, 96, 0, &g_font_reg, c1, l1, 294);
    draw_text(buf, 96, 32, &g_font_reg, c2, l2, 294);
}

static void render_topbar(uint32_t *buf, PanelUI *ui)
{
    draw_text(buf, 16, 13, &g_font_bold, COL_GOLD, ui->page == 0 ? "音乐" : "电脑相册", 290);
    if (ui->page == 0) {
        draw_net_status_music(buf);
        draw_btn(buf, R_btn_photos(), "照片", 0, &g_font_bold);
        draw_btn(buf, R_btn_exit(), "退出", 0, &g_font_bold);
    } else {
        draw_btn(buf, R_p_btn_music(), "音乐", 0, &g_font_bold);
        draw_btn(buf, R_p_btn_exit(), "退出", 0, &g_font_bold);
    }
    draw_rect(buf, 0, 66, PANEL_W, 1, COL_BORDER);
}

static void render_music(uint32_t *buf, PanelUI *ui, LanState *st)
{
    Rect card = {12, 76, 456, 130};
    Rect cv = {20, 86, COVER_SIZE + 2, COVER_SIZE + 2};
    const int tx = 144;        /* text column right of the cover */
    const int txw = 302;       /* text column width (144..446) */
    char tbuf[64];
    int i, base, has_up, n_entries;

    render_topbar(buf, ui);
    draw_card(buf, card, COL_CARD, COL_BORDER);

    /* cover art: 110x110 raw RGBA thumb fetched from the bridge */
    draw_rect(buf, cv.x, cv.y, cv.w, cv.h, COL_BORDER);
    if (g_cover_loaded) {
        int cy, cx;
        for (cy = 0; cy < COVER_SIZE; cy++) {
            const uint8_t *src = (const uint8_t *)(g_cover_buf + cy * COVER_SIZE);
            uint32_t *dst = buf + (size_t)(cv.y + 1 + cy) * PANEL_W + (cv.x + 1);
            for (cx = 0; cx < COVER_SIZE; cx++)
                dst[cx] = ((uint32_t)src[cx * 4] << 16) | ((uint32_t)src[cx * 4 + 1] << 8) | src[cx * 4 + 2];
        }
    } else {
        draw_rect(buf, cv.x + 1, cv.y + 1, COVER_SIZE, COVER_SIZE, COL_BTN_OFF);
        draw_text_centered_in(buf, (Rect){cv.x + 1, cv.y + 1, COVER_SIZE, COVER_SIZE},
                              &g_font_reg, COL_MUTED, "无封面");
    }

    /* now playing */
    if (st->cur_title[0]) {
        draw_text_ellipsis(buf, tx, 78, &g_font_bold, COL_TEXT, st->cur_title, txw);
        if (st->cur_artist[0])
            draw_text_ellipsis(buf, tx, 118, &g_font_reg, COL_MUTED, st->cur_artist, 184);
    } else {
        draw_text(buf, tx, 78, &g_font_bold, COL_MUTED, "未在播放", txw);
        draw_text(buf, tx, 118, &g_font_reg, COL_MUTED, "点下方歌曲开始播放", txw);
    }

    /* state label (right) */
    {
        const char *lab = "";
        uint32_t col = COL_MUTED;
        if (strcmp(st->state, "playing") == 0) { lab = "播放中"; col = COL_GOLD; }
        else if (strcmp(st->state, "paused") == 0) { lab = "已暂停"; col = COL_CYAN; }
        else if (strcmp(st->state, "ended") == 0) { lab = "已播完"; col = COL_MUTED; }
        else if (strcmp(st->state, "stopped") == 0) { lab = "已停止"; col = COL_MUTED; }
        if (lab[0]) {
            int tw = measure_text(&g_font_reg, lab);
            draw_text(buf, 456 - tw, 118, &g_font_reg, col, lab, 456);
        }
    }

    /* progress bar */
    draw_rect(buf, tx, 156, txw, 10, COL_BTN_OFF);
    if (st->dur > 0) {
        int w = (int)((long)st->pos * txw / (st->dur > 0 ? st->dur : 1));
        if (w < 0) w = 0;
        if (w > txw) w = txw;
        if (w > 0) draw_rect(buf, tx, 156, w, 10, COL_GOLD);
    }
    fmt_time(tbuf, sizeof(tbuf), st->pos);
    {
        char dbuf[64], t2[32];
        fmt_time(t2, sizeof(t2), st->dur);
        snprintf(dbuf, sizeof(dbuf), "%s / %s", tbuf, t2);
        draw_text(buf, tx, 170, &g_font_reg, COL_MUTED, dbuf, 180);
        snprintf(dbuf, sizeof(dbuf), "音量 %d", st->vol);
        {
            int tw = measure_text(&g_font_reg, dbuf);
            draw_text(buf, tx + txw - tw, 170, &g_font_reg, COL_MUTED, dbuf, 456);
        }
    }

    /* transport buttons (row 1: prev / play-pause / next) */
    draw_btn(buf, R_prev(), "上一曲", 0, &g_font_bold);
    draw_btn(buf, R_toggle(), strcmp(st->state, "playing") == 0 ? "暂停" : "播放", 0, &g_font_bold);
    draw_btn(buf, R_next(), "下一曲", 0, &g_font_bold);
    /* row 2: volume */
    draw_btn(buf, R_volm(), "音量 －", 0, &g_font_bold);
    draw_btn(buf, R_volp(), "音量 ＋", 0, &g_font_bold);

    /* list header */
    has_up = browse_has_up(ui);
    n_entries = list_entry_count(ui);
    {
        char lbuf[200];
        if (!ui->browse_path[0]) snprintf(lbuf, sizeof(lbuf), "音乐目录");
        else if (strcmp(ui->browse_path, "__all__") == 0) snprintf(lbuf, sizeof(lbuf), "全部歌曲 %d 首", g_bsong_count);
        else snprintf(lbuf, sizeof(lbuf), "%s", ui->browse_name);
        draw_text_ellipsis(buf, 16, 390, &g_font_reg, COL_TEXT, lbuf, 190);
    }
    {
        int pages = (n_entries + SONGS_PER_PAGE - 1) / SONGS_PER_PAGE;
        char pbuf[32];
        if (pages < 1) pages = 1;
        if (ui->list_page >= pages) ui->list_page = pages - 1;
        draw_btn(buf, R_prevpage(), "上页", 0, &g_font_bold);
        snprintf(pbuf, sizeof(pbuf), "%d/%d", ui->list_page + 1, pages);
        draw_text_centered_in(buf, (Rect){212, 384, 68, 48}, &g_font_reg, COL_MUTED, pbuf);
        draw_btn(buf, R_nextpage(), "下页", 0, &g_font_bold);
    }
    draw_rect(buf, 0, 446, PANEL_W, 1, COL_BORDER);

    /* rows: [.. up] + folders + songs (4 big rows) */
    base = ui->list_page * SONGS_PER_PAGE;
    for (i = 0; i < SONGS_PER_PAGE; i++) {
        int e = base + i, di, si;
        Rect rr;
        if (e >= n_entries) break;
        rr = R_song_row(i);
        if (has_up && e == 0) {
            draw_card(buf, rr, COL_CARD, COL_BORDER);
            draw_text_ellipsis(buf, 26, rr.y + 18, &g_font_bold, COL_CYAN, "↑ 返回上级", 400);
            continue;
        }
        di = e - (has_up ? 1 : 0);
        if (di < g_dir_count) {
            char cbuf[40];
            int cw;
            draw_card(buf, rr, COL_CARD, COL_BORDER);
            draw_rect(buf, rr.x, rr.y, 5, rr.h, COL_GOLD);
            snprintf(cbuf, sizeof(cbuf), "%d 首", g_dirs[di].count);
            cw = measure_text(&g_font_reg, cbuf);
            draw_text(buf, rr.x + rr.w - cw - 14, rr.y + 22, &g_font_reg, COL_GOLD, cbuf, 470);
            draw_text_ellipsis(buf, 26, rr.y + 3, &g_font_bold, COL_TEXT, g_dirs[di].name,
                               rr.w - cw - 56);
            draw_text(buf, 26, rr.y + 42, &g_font_reg, COL_MUTED,
                      strcmp(g_dirs[di].path, "__all__") == 0 ? "所有目录的歌曲" : "文件夹 · 点击进入", 420);
            continue;
        }
        si = di - g_dir_count;
        if (si < g_bsong_count) {
            int is_cur = (ui->cur_song_idx == si) ||
                         (st->cur_id[0] && strcmp(g_bsongs[si].id, st->cur_id) == 0);
            if (is_cur) {
                draw_card(buf, rr, COL_GOLD_DARK, COL_GOLD);
                draw_rect(buf, rr.x, rr.y, 5, rr.h, COL_GOLD);
            } else {
                draw_card(buf, rr, COL_CARD, COL_BORDER);
            }
            draw_text_ellipsis(buf, 26, rr.y + 3, &g_font_bold, is_cur ? COL_GOLD : COL_TEXT,
                               g_bsongs[si].title, 430);
            if (g_bsongs[si].artist[0])
                draw_text_ellipsis(buf, 26, rr.y + 42, &g_font_reg, COL_MUTED,
                                   g_bsongs[si].artist, 430);
        }
    }
    if (n_entries == 0) {
        draw_text(buf, 24, 500, &g_font_reg, COL_MUTED,
                  ui->browse_path[0] ? "此文件夹为空"
                                     : (ui->songs_loaded ? "列表为空，请在控制台选服务器" : "正在加载歌曲列表"), 440);
    }
}

#define PHOTO_TOP_H    66
#define PHOTO_BOTTOM_Y 698

static void render_photos(uint32_t *buf, PanelUI *ui)
{
    int i;
    char hdr[64];
    if (g_frame_loaded) {
        memcpy(buf, g_frame_buf, (size_t)PANEL_W * PANEL_H * 4);
    } else {
        char lm[64];
        memset(buf, 0, (size_t)PANEL_W * PANEL_H * 4);
        if (g_pl_loading) {
            snprintf(lm, sizeof(lm), "正在加载相册 %d/%d", g_photo_count,
                     g_pl_total > 0 ? g_pl_total : ui->photos_total);
        } else if (g_photo_count > 0) {
            snprintf(lm, sizeof(lm), "正在加载照片…");
        } else {
            snprintf(lm, sizeof(lm), "相册为空");
        }
        draw_text(buf, 24, 340, &g_font_reg, COL_MUTED, lm, 420);
    }

    /* top overlay */
    for (i = 0; i < PHOTO_TOP_H * PANEL_W; i++) buf[i] = blend_rgb(buf[i], 0x000000u, 150);
    if (ui->photos_total > 0) {
        int cur = (ui->photo_loaded_idx >= 0 ? ui->photo_loaded_idx : 0) + 1;
        snprintf(hdr, sizeof(hdr), "相册 %d/%d", cur, ui->photos_total);
    } else {
        snprintf(hdr, sizeof(hdr), "电脑相册");
    }
    draw_text(buf, 16, 13, &g_font_bold, COL_GOLD, hdr, 296);
    {
        const char *nt;
        uint32_t nc;
        int hw, sw, sx;
        if (!g_net_wifi) { nt = "无WiFi"; nc = COL_RED; }
        else if (g_net_bridge > 0) { nt = "桥在线"; nc = COL_GREEN; }
        else if (g_net_bridge < 0) { nt = "桥离线"; nc = COL_RED; }
        else { nt = "桥检测中"; nc = COL_MUTED; }
        hw = measure_text(&g_font_bold, hdr);
        sw = measure_text(&g_font_reg, nt);
        sx = 16 + hw + 14;
        if (sx + sw <= 300) draw_text(buf, sx, 18, &g_font_reg, nc, nt, 300);
    }
    draw_btn(buf, R_p_btn_music(), "音乐", 0, &g_font_bold);
    draw_btn(buf, R_p_btn_exit(), "退出", 0, &g_font_bold);

    /* bottom overlay：两行按钮（上：翻页/幻灯片，下：旋转/放大/缩小） */
    for (i = PHOTO_BOTTOM_Y * PANEL_W; i < PANEL_W * PANEL_H; i++) buf[i] = blend_rgb(buf[i], 0x000000u, 150);
    if (ui->photo_pending > 0) {
        draw_text(buf, 16, PHOTO_BOTTOM_Y - 34, &g_font_reg, COL_GOLD, "加载中…", 240);
    }
    draw_btn(buf, R_p_prev(), "上一张", 0, &g_font_reg);
    draw_btn(buf, R_p_slide(), ui->slide_on ? "幻灯片 开" : "幻灯片 关",
             ui->slide_on ? 1 : 0, &g_font_reg);
    draw_btn(buf, R_p_next(), "下一张", 0, &g_font_reg);
    {
        char lbl[32];
        if (ui->photo_rot & 3) snprintf(lbl, sizeof(lbl), "旋转 %d", (ui->photo_rot & 3) * 90);
        else snprintf(lbl, sizeof(lbl), "旋转");
        draw_btn(buf, R_p_rot(), lbl, (ui->photo_rot & 3) ? 1 : 0, &g_font_reg);
        if (ui->photo_zoom > 0) snprintf(lbl, sizeof(lbl), "放大 %d%%", photo_zoom_pct(ui));
        else snprintf(lbl, sizeof(lbl), "放大");
        draw_btn(buf, R_p_zoomin(), lbl, ui->photo_zoom > 0 ? 1 : 0, &g_font_reg);
        draw_btn(buf, R_p_zoomout(), "缩小", 0, &g_font_reg);
    }
}

static void render_all(uint32_t *buf, PanelUI *ui, LanState *st)
{
    memset(buf, 0, (size_t)PANEL_W * PANEL_H * 4);
    if (ui->page == 0) render_music(buf, ui, st);
    else render_photos(buf, ui);
    if (ui->toast[0] && now_ms() < ui->toast_until) {
        int tw = measure_text(&g_font_reg, ui->toast);
        int bw = tw + 36;
        int bx;
        Rect tr;
        if (bw > PANEL_W - 16) bw = PANEL_W - 16;
        bx = (PANEL_W - bw) / 2;
        tr = (Rect){bx, ui->page == 0 ? 744 : 72, bw, 50};
        draw_rect(buf, tr.x, tr.y, tr.w, tr.h, COL_GOLD_DARK);
        draw_rect(buf, tr.x, tr.y, tr.w, 1, COL_GOLD);
        draw_rect(buf, tr.x, tr.y + tr.h - 1, tr.w, 1, COL_GOLD);
        draw_text_centered_in(buf, tr, &g_font_reg, ui->toast_col, ui->toast);
    }
}

/* ---------------- touch handling ---------------- */
static int handle_tap(PanelUI *ui, LanState *st, int x, int y)
{
    panel_log("tap x=%d y=%d page=%d", x, y, ui->page);
    if (ui->page == 0) {
        int base;
        /* NOTE: no R_btn_music() here — on page 0 it overlaps R_btn_photos() (306..390 vs 300..392)
         * and used to swallow every tap on the "照片" button except its 6px left edge. */
        if (pt_in_rect(x, y, R_btn_photos())) { enter_photos(ui); return 1; }
        if (pt_in_rect(x, y, R_btn_exit())) { return tap_exit(ui); }
        if (pt_in_rect(x, y, R_prev())) { if (now_ms() - ui->last_action > 400) do_prev(ui, st); return 1; }
        if (pt_in_rect(x, y, R_toggle())) { if (now_ms() - ui->last_action > 400) do_toggle_play(ui, st); return 1; }
        if (pt_in_rect(x, y, R_next())) { if (now_ms() - ui->last_action > 400) do_next(ui, st); return 1; }
        if (pt_in_rect(x, y, R_volm())) { do_vol(ui, st, -4); return 1; }
        if (pt_in_rect(x, y, R_volp())) { do_vol(ui, st, +4); return 1; }
        if (pt_in_rect(x, y, R_prevpage())) { if (ui->list_page > 0) ui->list_page--; return 1; }
        if (pt_in_rect(x, y, R_nextpage())) {
            if ((ui->list_page + 1) * SONGS_PER_PAGE < list_entry_count(ui)) ui->list_page++;
            return 1;
        }
        base = ui->list_page * SONGS_PER_PAGE;
        for (int i = 0; i < SONGS_PER_PAGE; i++) {
            int e = base + i, di, si;
            if (e >= list_entry_count(ui)) break;
            if (!pt_in_rect(x, y, R_song_row(i))) continue;
            if (browse_has_up(ui) && e == 0) {
                char up[160];
                if (strcmp(ui->browse_path, "__all__") == 0) up[0] = 0;
                else snprintf(up, sizeof(up), "%s", ui->browse_parent);
                panel_log("tap up -> '%s'", up);
                load_browse(ui, up);
                return 1;
            }
            di = e - (browse_has_up(ui) ? 1 : 0);
            if (di < g_dir_count) {
                panel_log("tap dir %s", g_dirs[di].path);
                load_browse(ui, g_dirs[di].path);
                return 1;
            }
            si = di - g_dir_count;
            if (si < g_bsong_count && now_ms() - ui->last_action > 400) do_play_song(ui, si);
            return 1;
        }
        return 0;
    } else {
        if (pt_in_rect(x, y, R_p_btn_exit())) { return tap_exit(ui); }
        if (pt_in_rect(x, y, R_p_btn_music())) { ui->page = 0; return 1; }
        if (pt_in_rect(x, y, R_p_prev())) { photo_step(ui, -1); return 1; }
        if (pt_in_rect(x, y, R_p_slide())) {
            ui->slide_on = !ui->slide_on;
            ui->slide_last = now_ms();
            panel_log("slide %s", ui->slide_on ? "on" : "off");
            show_toast(ui, ui->slide_on ? COL_GOLD : COL_MUTED, ui->slide_on ? "幻灯片已开" : "幻灯片已关");
            return 1;
        }
        if (pt_in_rect(x, y, R_p_next())) { photo_step(ui, +1); return 1; }
        if (pt_in_rect(x, y, R_p_rot())) { photo_rotate(ui); return 1; }
        if (pt_in_rect(x, y, R_p_zoomin())) { photo_zoom_step(ui, +1); return 1; }
        if (pt_in_rect(x, y, R_p_zoomout())) { photo_zoom_step(ui, -1); return 1; }
        /* 画面中间不再点一下翻一张（以前想放大/看细节一碰就跳，照片被「跳过」）；翻页用按钮或侧键 */
        return 1;
    }
}

/* ---------------- BMP24 writer (for --preview and screenshots) ---------------- */
static void wr32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF); p[3] = (uint8_t)((v >> 24) & 0xFF);
}
static void wr16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static int write_bmp24(const char *path, const uint32_t *rgb, int w, int h)
{
    uint32_t row_bytes = (uint32_t)((w * 3 + 3) & ~3);
    uint32_t img_bytes = row_bytes * (uint32_t)h;
    uint8_t hdr[54];
    uint8_t *row;
    FILE *fp = fopen(path, "wb");
    int y;
    if (!fp) return -1;
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    wr32le(hdr + 2, 54u + img_bytes);
    wr32le(hdr + 10, 54u);
    wr32le(hdr + 14, 40u);
    wr32le(hdr + 18, (uint32_t)w);
    wr32le(hdr + 22, (uint32_t)h);
    wr16le(hdr + 26, 1);
    wr16le(hdr + 28, 24);
    wr32le(hdr + 34, img_bytes);
    if (fwrite(hdr, 1, 54, fp) != 54) { fclose(fp); return -1; }
    row = (uint8_t *)calloc(1, row_bytes);
    if (!row) { fclose(fp); return -1; }
    for (y = h - 1; y >= 0; y--) {
        int x;
        const uint32_t *src = rgb + (size_t)y * w;
        for (x = 0; x < w; x++) {
            uint32_t c = src[x];
            row[x * 3 + 0] = (uint8_t)(c & 0xFF);
            row[x * 3 + 1] = (uint8_t)((c >> 8) & 0xFF);
            row[x * 3 + 2] = (uint8_t)((c >> 16) & 0xFF);
        }
        if (fwrite(row, 1, row_bytes, fp) != row_bytes) break;
    }
    free(row);
    fclose(fp);
    return 0;
}

/* =========================== device runtime =========================== */
#ifndef PANEL_HOST_PREVIEW

typedef struct {
    int fd;
    uint8_t *mmap_ptr;
    size_t map_len;
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    uint32_t *draw_buf;
    uint32_t *saved_buf;
    int has_saved;
    uint32_t orig_yoffset;
    uint32_t menu_pages[2];
    int page_toggle;
    uint32_t active_menu_yoffset;
    int pan_ok;
} PanelFB;

static volatile sig_atomic_t g_sig_exit = 0;

static void handle_signal(int sig) { (void)sig; g_sig_exit = 1; }
static inline uint32_t pixel_to_rgb(const struct fb_var_screeninfo *v, uint32_t raw)
{
    uint32_t r = (raw >> v->red.offset) & 0xFFu;
    uint32_t g = (raw >> v->green.offset) & 0xFFu;
    uint32_t b = (raw >> v->blue.offset) & 0xFFu;
    return (r << 16) | (g << 8) | b;
}

static inline uint32_t rgb_to_pixel(const struct fb_var_screeninfo *v, uint32_t rgb)
{
    uint32_t r = (rgb >> 16) & 0xFFu;
    uint32_t g = (rgb >> 8) & 0xFFu;
    uint32_t b = rgb & 0xFFu;
    uint32_t a;
    if (v->transp.length > 0) {
        a = 0xFFu << v->transp.offset;
    } else {
        uint32_t used = (0xFFu << v->red.offset) | (0xFFu << v->green.offset) | (0xFFu << v->blue.offset);
        a = (~used) & 0xFFFFFFFFu;
    }
    return a | (r << v->red.offset) | (g << v->green.offset) | (b << v->blue.offset);
}

static void fb_capture_active(PanelFB *fb)
{
    struct fb_var_screeninfo cur;
    uint32_t y;
    uint32_t max_y, max_x;
    if (!fb->mmap_ptr || !fb->saved_buf) return;
    if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &cur) == 0) fb->vinfo = cur;
    max_x = (fb->vinfo.xres < PANEL_W) ? fb->vinfo.xres : PANEL_W;
    max_y = (fb->vinfo.yres < PANEL_H) ? fb->vinfo.yres : PANEL_H;
    memset(fb->saved_buf, 0, (size_t)PANEL_W * PANEL_H * sizeof(uint32_t));
    for (y = 0; y < max_y; y++) {
        uint64_t src_off = (uint64_t)(y + fb->vinfo.yoffset) * fb->finfo.line_length +
                           (uint64_t)fb->vinfo.xoffset * 4ULL;
        uint32_t x;
        if (src_off + (uint64_t)max_x * 4ULL > fb->map_len) break;
        {
            const uint32_t *row = (const uint32_t *)(fb->mmap_ptr + src_off);
            for (x = 0; x < max_x; x++) fb->saved_buf[y * PANEL_W + x] = pixel_to_rgb(&fb->vinfo, row[x]);
        }
    }
    fb->has_saved = 1;
}

static void fb_write_page(PanelFB *fb, uint32_t target_yoff, const uint32_t *src_rgb)
{
    uint32_t y;
    uint32_t max_y, max_x;
    if (!fb->mmap_ptr || !src_rgb) return;
    max_x = (fb->vinfo.xres < PANEL_W) ? fb->vinfo.xres : PANEL_W;
    max_y = (fb->vinfo.yres < PANEL_H) ? fb->vinfo.yres : PANEL_H;
    for (y = 0; y < max_y; y++) {
        uint64_t dst_off = (uint64_t)(y + target_yoff) * fb->finfo.line_length;
        uint32_t x;
        if (dst_off + (uint64_t)max_x * 4ULL > fb->map_len) break;
        {
            uint32_t *row = (uint32_t *)(fb->mmap_ptr + dst_off);
            for (x = 0; x < max_x; x++) row[x] = rgb_to_pixel(&fb->vinfo, src_rgb[y * PANEL_W + x]);
        }
    }
}

static int fb_pan_to(PanelFB *fb, uint32_t target_yoff)
{
    struct fb_var_screeninfo v = fb->vinfo;
    uint32_t act_flags = FB_ACTIVATE_NOW;
#ifdef FB_ACTIVATE_FORCE
    act_flags |= FB_ACTIVATE_FORCE;
#endif
    v.xoffset = 0;
    v.yoffset = target_yoff;
    v.activate = act_flags;
    if (ioctl(fb->fd, FBIOPAN_DISPLAY, &v) == 0) { fb->vinfo = v; fb->pan_ok = 1; return 0; }
    panel_log("FBIOPAN failed yoff=%u errno=%d", (unsigned)target_yoff, errno);
    if (ioctl(fb->fd, FBIOPUT_VSCREENINFO, &v) == 0) { fb->vinfo = v; fb->pan_ok = 1; return 0; }
    return -1;
}

static void fb_blit_buf(PanelFB *fb, const uint32_t *src_rgb)
{
    uint32_t target;
    if (!fb->mmap_ptr || !src_rgb) return;
    target = fb->active_menu_yoffset;
    fb_write_page(fb, target, src_rgb);
    fb_pan_to(fb, target);
}

static void on_qsg_pan(void *ctx, uint32_t yoff)
{
    PanelFB *fb = (PanelFB *)ctx;
    uint32_t yr;
    if (!fb || !fb->mmap_ptr) return;
    yr = fb->vinfo.yres;
    if (yr == 0 || yoff + yr > fb->vinfo.yres_virtual || (yoff % yr) != 0) return;
    fb_write_page(fb, yoff, fb->draw_buf);
    fb_pan_to(fb, yoff);
    fb->active_menu_yoffset = yoff;
    fb->orig_yoffset = yoff;
    fb->menu_pages[0] = yoff;
    fb->menu_pages[1] = yoff;
    fb->page_toggle = 0;
}

static int fb_open_and_save(PanelFB *fb, const char *fb_dev)
{
    memset(fb, 0, sizeof(*fb));
    fb->fd = -1;
    fb->draw_buf = (uint32_t *)calloc((size_t)PANEL_W * PANEL_H, sizeof(uint32_t));
    fb->saved_buf = (uint32_t *)calloc((size_t)PANEL_W * PANEL_H, sizeof(uint32_t));
    if (!fb->draw_buf || !fb->saved_buf) return -1;
    fb->fd = open(fb_dev, O_RDWR);
    if (fb->fd < 0) {
        /* fallback to the classic node */
        fb->fd = open("/dev/fb0", O_RDWR);
    }
    if (fb->fd < 0) return -1;
    if (ioctl(fb->fd, FBIOGET_FSCREENINFO, &fb->finfo) < 0 ||
        ioctl(fb->fd, FBIOGET_VSCREENINFO, &fb->vinfo) < 0) {
        close(fb->fd); fb->fd = -1; return -1;
    }
    if (fb->vinfo.bits_per_pixel != 32 || fb->finfo.smem_len == 0) {
        close(fb->fd); fb->fd = -1; return -1;
    }
    fb->map_len = fb->finfo.smem_len;
    fb->mmap_ptr = (uint8_t *)mmap(NULL, fb->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
    if (fb->mmap_ptr == MAP_FAILED) {
        fb->mmap_ptr = NULL; close(fb->fd); fb->fd = -1; return -1;
    }
    fb_capture_active(fb);
    fb->orig_yoffset = fb->vinfo.yoffset;
    fb->menu_pages[0] = fb->orig_yoffset;
    fb->menu_pages[1] = fb->orig_yoffset;
    fb->page_toggle = 0;
    fb->active_menu_yoffset = fb->orig_yoffset;
    panel_log("fb open: %ux%u virt %ux%u bpp=%u stride=%u smem=%u orig_y=%u",
              (unsigned)fb->vinfo.xres, (unsigned)fb->vinfo.yres,
              (unsigned)fb->vinfo.xres_virtual, (unsigned)fb->vinfo.yres_virtual,
              (unsigned)fb->vinfo.bits_per_pixel, (unsigned)fb->finfo.line_length,
              (unsigned)fb->finfo.smem_len, (unsigned)fb->orig_yoffset);
    return 0;
}

static void fb_close_and_restore(PanelFB *fb)
{
    if (fb->mmap_ptr) {
        if (fb->has_saved) {
            fb_write_page(fb, fb->orig_yoffset, fb->saved_buf);
            fb_pan_to(fb, fb->orig_yoffset);
        }
        munmap(fb->mmap_ptr, fb->map_len);
        fb->mmap_ptr = NULL;
    }
    if (fb->fd >= 0) { close(fb->fd); fb->fd = -1; }
    free(fb->draw_buf); fb->draw_buf = NULL;
    free(fb->saved_buf); fb->saved_buf = NULL;
}

/* ---- input helpers (same as a40_menu) ---- */
typedef struct {
    int fd;
    int is_touch;
    int is_pwr;
    int grabbed;
    int min_x, max_x, min_y, max_y;
    int raw_x, raw_y;
    int touch_down;
    int has_start;
    int waking;       /* touch started while backlight off: swallow until release */
} InputNode;

static int is_hold_switch_on(int fd)
{
    FILE *fp = fopen("/sys/module/wm_key/parameters/hold_key_value", "r");
    if (fp) {
        int v = 1;
        if (fscanf(fp, "%d", &v) == 1) { fclose(fp); return v == 0; }
        fclose(fp);
    }
    {
        unsigned char bits[(KEY_MAX + 7) / 8];
        if (fd < 0) return 0;
        memset(bits, 0, sizeof(bits));
        if (ioctl(fd, EVIOCGKEY(sizeof(bits)), bits) < 0) return 0;
        if ((size_t)(A40_KEY_HOLD / 8) < sizeof(bits) &&
            (bits[A40_KEY_HOLD / 8] & (1u << (A40_KEY_HOLD % 8)))) return 1;
    }
    return 0;
}

static int read_sys_event_name(int idx, char *out, size_t out_sz)
{
    char path[128];
    FILE *fp;
    snprintf(path, sizeof(path), "/sys/class/input/event%d/device/name", idx);
    out[0] = 0;
    fp = fopen(path, "r");
    if (!fp) return -1;
    if (!fgets(out, (int)out_sz, fp)) { fclose(fp); out[0] = 0; return -1; }
    fclose(fp);
    {
        size_t n = strlen(out);
        while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) out[--n] = 0;
    }
    return 0;
}

static void init_touch_abs(InputNode *n)
{
    struct input_absinfo abs_x, abs_y;
    memset(&abs_x, 0, sizeof(abs_x));
    memset(&abs_y, 0, sizeof(abs_y));
    n->min_x = 0; n->max_x = PANEL_W - 1;
    n->min_y = 0; n->max_y = PANEL_H - 1;
    if (ioctl(n->fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x) == 0 && abs_x.maximum > abs_x.minimum) {
        n->min_x = abs_x.minimum; n->max_x = abs_x.maximum;
    } else if (ioctl(n->fd, EVIOCGABS(ABS_X), &abs_x) == 0 && abs_x.maximum > abs_x.minimum) {
        n->min_x = abs_x.minimum; n->max_x = abs_x.maximum;
    }
    if (ioctl(n->fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y) == 0 && abs_y.maximum > abs_y.minimum) {
        n->min_y = abs_y.minimum; n->max_y = abs_y.maximum;
    } else if (ioctl(n->fd, EVIOCGABS(ABS_Y), &abs_y) == 0 && abs_y.maximum > abs_y.minimum) {
        n->min_y = abs_y.minimum; n->max_y = abs_y.maximum;
    }
}

static int scale_coord(int raw, int lo, int hi, int dst_max)
{
    long v;
    if (hi <= lo) return 0;
    v = (long)(raw - lo) * dst_max / (long)(hi - lo);
    if (v < 0) v = 0;
    if (v > dst_max) v = dst_max;
    return (int)v;
}

static int open_input_nodes(InputNode *nodes, int max_nodes)
{
    int i, count = 0;
    int nograb = getenv("A40_PANEL_NOGRAB") != NULL;
    for (i = 0; i < 16 && count < max_nodes; i++) {
        char name[128], dev[64];
        int is_touch = 0, is_key = 0, is_pwr = 0, fd;
        if (read_sys_event_name(i, name, sizeof(name)) != 0) continue;
        if (strstr(name, "himax") != NULL || strstr(name, "touch") != NULL) is_touch = 1;
        else if (strcmp(name, "icx_key") == 0) is_key = 1;
        else if (strcmp(name, "mtk-kpd") == 0) is_pwr = 1;
        else continue;
        snprintf(dev, sizeof(dev), "/dev/input/event%d", i);
        fd = open(dev, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        {
            InputNode *n = &nodes[count++];
            memset(n, 0, sizeof(*n));
            n->fd = fd;
            n->is_touch = is_touch;
            n->is_pwr = is_pwr;
            if (is_touch) {
                init_touch_abs(n);
            }
            /* grab touch (and the power-key node, so the stock firmware does not
             * also see the press that closes the panel) while the panel is up */
            if ((is_touch || is_pwr) && !nograb && ioctl(fd, EVIOCGRAB, 1) == 0) n->grabbed = 1;
            (void)is_key;
        }
    }
    return count;
}

static void close_input_nodes(InputNode *nodes, int count)
{
    int i;
    for (i = 0; i < count; i++) {
        if (nodes[i].fd >= 0) {
            if (nodes[i].grabbed) ioctl(nodes[i].fd, EVIOCGRAB, 0);
            close(nodes[i].fd);
            nodes[i].fd = -1;
        }
    }
}

#define HIMAX_SLEEP_PATH "/sys/devices/platform/mt-i2c.1/i2c-1/1-0048/sleep"

static int read_himax_sleep(void)
{
    int v = -1;
    FILE *fp = fopen(HIMAX_SLEEP_PATH, "r");
    if (!fp) return -1;
    if (fscanf(fp, "%d", &v) != 1) v = -1;
    fclose(fp);
    return v;
}

static void write_himax_sleep(int val)
{
    int fd = open(HIMAX_SLEEP_PATH, O_WRONLY);
    if (fd >= 0) {
        const char *s = val ? "1\n" : "0\n";
        ssize_t w = write(fd, s, 2);
        (void)w;
        close(fd);
    }
}

static int backlight_on(void)
{
    FILE *fp = fopen("/sys/class/leds/lcd-backlight/brightness", "r");
    int v = 1;
    if (!fp) return 1;
    if (fscanf(fp, "%d", &v) != 1) v = 1;
    fclose(fp);
    return v > 0;
}

#define BL_PATH "/sys/class/leds/lcd-backlight/brightness"
static int read_backlight(void)
{
    FILE *fp = fopen(BL_PATH, "r");
    int v = -1;
    if (!fp) return -1;
    if (fscanf(fp, "%d", &v) != 1) v = -1;
    fclose(fp);
    return v;
}
static void write_backlight(int v)
{
    FILE *fp = fopen(BL_PATH, "w");
    if (fp) { fprintf(fp, "%d\n", v); fclose(fp); }
}

/* Android sysfs wake lock: keeps CPU + WiFi alive while the panel is open */
static void panel_wake_lock(int on)
{
    int fd = open(on ? "/sys/power/wake_lock" : "/sys/power/wake_unlock", O_WRONLY);
    if (fd >= 0) {
        ssize_t w = write(fd, "a40_panel", 9);
        (void)w;
        close(fd);
    }
}

/* ---------------- 自检通道（验证用，不影响正常操作） ----------------
 * 往 /tmp/a40_panel/cmd 写一行命令，面板在 ~100ms 内执行并删除该文件：
 *   tap <x> <y>   模拟一次屏幕点击（走与真实触摸完全相同的 handle_tap 路径）
 *   pwr           模拟电源键短按（背光开关）
 *   pwrlong       模拟电源键长按（正常退出面板）
 * 执行后日志会打 "sim ..." 与 "ui feedback Nms"（点按→画面刷新完成耗时）。 */
static void sim_poll(PanelUI *ui, LanState *st, int *need_redraw, uint64_t *tap_t0, int bl_saved)
{
#ifdef PANEL_HOST_PREVIEW
    (void)ui; (void)st; (void)need_redraw; (void)tap_t0; (void)bl_saved;
#else
    char path[320], buf[128];
    FILE *fp;
    size_t n;
    snprintf(path, sizeof(path), "%s/cmd", g_tmp_dir);
    fp = fopen(path, "r");
    if (!fp) return;
    n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    unlink(path);
    buf[n] = 0;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) buf[--n] = 0;
    if (strncmp(buf, "tap ", 4) == 0) {
        int x = 0, y = 0;
        if (sscanf(buf + 4, "%d %d", &x, &y) == 2) {
            read_lan_state(st);
            panel_log("sim tap x=%d y=%d", x, y);
            handle_tap(ui, st, x, y);
            *need_redraw = 1;
            *tap_t0 = now_ms();
        }
    } else if (strcmp(buf, "pwr") == 0) {
        if (read_backlight() > 0) { write_backlight(0); panel_log("sim pwr -> backlight off"); }
        else { write_backlight(bl_saved >= 12 ? bl_saved : 25); panel_log("sim pwr -> backlight on %d", read_backlight()); }
        *need_redraw = 1;
        *tap_t0 = now_ms();
    } else if (strcmp(buf, "pwrlong") == 0) {
        panel_log("sim pwrlong -> exit");
        ui->running = 0;
    }
#endif
}

static int run_panel(PanelFB *fb, QsgGuard *qsg)
{
    PanelUI ui;
    LanState st;
    InputNode inodes[4];
    int n_in = 0, icx_key_fd = -1;
    uint64_t start_ms, last_act_ms, last_tick_ms;
    int prev_down = 0, next_down = 0, combo_exit_armed = 0;
    uint64_t pwr_down_ms = 0;
    uint64_t prev_rel_ms = 0, next_rel_ms = 0, prev_press_ms = 0, next_press_ms = 0;
    int menu_hold_on;
    int bl_saved = 0;
    uint64_t tap_t0 = 0;
    uint64_t sim_next = 0;
    int i;

    g_debug_log = getenv("A40_PANEL_DEBUG") != NULL;
    memset(&ui, 0, sizeof(ui));
    ui.running = 1;
    ui.photo_loaded_idx = -1;
    ui.cur_song_idx = -1;

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGHUP, handle_signal);

    load_srv();
    load_songs(&ui);
    load_browse(&ui, "");
    read_lan_state(&st);
    cover_sync(&ui, &st);
    net_refresh_wifi();
    g_net_next_bridge = 0;

    n_in = open_input_nodes(inodes, 4);
    for (i = 0; i < n_in; i++) {
        if (!inodes[i].is_touch && !inodes[i].is_pwr) { icx_key_fd = inodes[i].fd; break; }
    }
    for (i = 0; i < n_in; i++) {
        panel_log("input[%d] fd=%d touch=%d pwr=%d grabbed=%d abs=%d..%d,%d..%d",
                  i, inodes[i].fd, inodes[i].is_touch, inodes[i].is_pwr, inodes[i].grabbed,
                  inodes[i].min_x, inodes[i].max_x, inodes[i].min_y, inodes[i].max_y);
    }
    if (read_himax_sleep() == 1) write_himax_sleep(0);
    /* keep CPU + WiFi alive while the panel is on screen, and make sure the
     * display is actually lit when the panel opens */
    panel_wake_lock(1);
    bl_saved = read_backlight();
    if (bl_saved < 12) { bl_saved = 25; write_backlight(bl_saved); }  /* 系统把背光压到 2 这种极暗值也算「没亮」 */
    panel_log("panel wake lock on, backlight=%d", bl_saved);

    render_all(fb->draw_buf, &ui, &st);
    fb_blit_buf(fb, fb->draw_buf);

    start_ms = now_ms();
    last_act_ms = start_ms;
    last_tick_ms = start_ms;
    menu_hold_on = is_hold_switch_on(icx_key_fd);
    panel_log("panel start songs=%d srv=%s hold=%d", g_song_count, g_srv, menu_hold_on);

    while (ui.running && !g_sig_exit) {
        struct pollfd pfds[4];
        int pcnt = 0;
        int idx_map[4];
        int prc, need_redraw = 0;
        uint64_t tnow = now_ms();

        qsg_guard_poll(qsg, on_qsg_pan, fb);
        if (tnow - start_ms > 400) combo_exit_armed = 1;
        if (tnow - last_act_ms > IDLE_TIMEOUT_MS && strcmp(st.state, "playing") != 0) {
            panel_log("idle timeout (%llu ms) -> exit", (unsigned long long)(tnow - last_act_ms));
            break;
        }

        for (i = 0; i < n_in; i++) {
            pfds[pcnt].fd = inodes[i].fd;
            pfds[pcnt].events = POLLIN;
            pfds[pcnt].revents = 0;
            idx_map[pcnt++] = i;
        }
        prc = poll(pfds, (nfds_t)pcnt, 150);
        qsg_guard_poll(qsg, on_qsg_pan, fb);
        tnow = now_ms();

        /* network status: wlan0 IP every 2s, PC bridge ping every 5s */
        if (tnow >= g_net_next_wifi) {
            int pw = g_net_wifi;
            char pip[24];
            snprintf(pip, sizeof(pip), "%s", g_net_ip);
            net_refresh_wifi();
            if (pw != g_net_wifi || strcmp(pip, g_net_ip) != 0) need_redraw = 1;
            g_net_next_wifi = tnow + 2000;
        }
        {
            int pb = g_net_bridge;
            net_poll_bridge(tnow);
            if (pb != g_net_bridge) need_redraw = 1;
        }
        photo_poll(&ui, tnow, &need_redraw);
        photos_list_poll(&ui, tnow, &need_redraw);
        if (tnow >= sim_next) {
            sim_next = tnow + 100;
            sim_poll(&ui, &st, &need_redraw, &tap_t0, bl_saved);
        }

        if (!qsg_guard_is_active(qsg)) {
            struct fb_var_screeninfo cur_v;
            if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &cur_v) == 0 &&
                cur_v.yoffset != fb->active_menu_yoffset) {
                need_redraw = 1;
            }
        }

        if (prc > 0) {
            for (i = 0; i < pcnt; i++) {
                InputNode *node;
                A40InputEvent ev;
                if (!(pfds[i].revents & POLLIN)) continue;
                node = &inodes[idx_map[i]];
                while (read(node->fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                    last_act_ms = tnow;
                    if (node->is_touch) {
                        if (g_debug_log) panel_log("touch ev type=%u code=%u val=%d down=%d waking=%d", (unsigned)ev.type, (unsigned)ev.code, (int)ev.value, node->touch_down, node->waking);
                        if (node->waking) {
                            /* touch that only woke the screen: swallow until release */
                            if ((ev.type == EV_KEY && ev.code == BTN_TOUCH && ev.value == 0) ||
                                (ev.type == EV_ABS && ev.code == ABS_MT_TRACKING_ID && ev.value == -1)) {
                                node->waking = 0;
                            }
                            node->touch_down = 0;
                            node->has_start = 0;
                            continue;
                        }
                        if (ev.type == EV_KEY && ev.code == BTN_TOUCH && ev.value == 1 &&
                            read_backlight() == 0) {
                            int v = bl_saved >= 12 ? bl_saved : 25;
                            write_backlight(v);
                            panel_log("backlight wake on touch write=%d readback=%d", v, read_backlight());
                            node->waking = 1;
                            node->touch_down = 0;
                            node->has_start = 0;
                            continue;
                        }
                        if (ev.type == EV_ABS) {
                            if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X) {
                                node->raw_x = ev.value;
                                if (!node->touch_down) { node->touch_down = 1; node->has_start = 0; }
                            } else if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y) {
                                node->raw_y = ev.value;
                                if (!node->touch_down || !node->has_start) {
                                    node->touch_down = 1;
                                    node->has_start = 1;
                                }
                            } else if (ev.code == ABS_MT_TRACKING_ID) {
                                if (ev.value == -1 && node->touch_down) {
                                    int tx = scale_coord(node->raw_x, node->min_x, node->max_x, PANEL_W - 1);
                                    int ty = scale_coord(node->raw_y, node->min_y, node->max_y, PANEL_H - 1);
                                    LanState fst;
                                    read_lan_state(&fst);
                                    st = fst;
                                    handle_tap(&ui, &st, tx, ty);
                                    need_redraw = 1;
                                    node->touch_down = 0;
                                    node->has_start = 0;
                                } else if (ev.value >= 0) {
                                    node->touch_down = 1;
                                    node->has_start = 0;
                                }
                            }
                        } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                            if (ev.value == 0 && node->touch_down) {
                                int tx = scale_coord(node->raw_x, node->min_x, node->max_x, PANEL_W - 1);
                                int ty = scale_coord(node->raw_y, node->min_y, node->max_y, PANEL_H - 1);
                                LanState fst;
                                read_lan_state(&fst);
                                st = fst;
                                handle_tap(&ui, &st, tx, ty);
                                need_redraw = 1;
                                node->touch_down = 0;
                                node->has_start = 0;
                            } else if (ev.value == 1) {
                                node->touch_down = 1;
                                node->has_start = 0;
                            }
                        }
                    } else if (ev.type == EV_KEY) {
                        if (ev.value == 1 && read_backlight() == 0) {
                            int v = bl_saved >= 12 ? bl_saved : 25;
                            write_backlight(v);
                            pwr_down_ms = (node->is_pwr && ev.code == A40_KEY_PWR) ? tnow : 0;
                            panel_log("backlight wake on key code=%u write=%d readback=%d", (unsigned)ev.code, v, read_backlight());
                            continue;
                        }
                        if (g_debug_log) panel_log("key ev code=%u val=%d pwr=%d holdmode=%d", (unsigned)ev.code, (int)ev.value, node->is_pwr, menu_hold_on);
                        if (ev.code == A40_KEY_HOLD) continue;
                        if (node->is_pwr && ev.code == A40_KEY_PWR) {
                            /* 短按 = 熄屏/亮屏切换（背光 0 ↔ 之前亮度）；
                               长按 ≥1.2s = 正常退出面板（走完整清理：停 LAN 流、还原混音、恢复背光）。
                               退出也可以点右上角「退出」（需再按一次确认）。 */
                            if (ev.value == 1) {
                                pwr_down_ms = tnow;
                                if (read_backlight() > 0) {
                                    write_backlight(0);
                                    panel_log("pwr -> backlight off");
                                } else {
                                    write_backlight(bl_saved >= 12 ? bl_saved : 25);
                                    panel_log("pwr -> backlight on %d", read_backlight());
                                }
                            } else if (ev.value == 0) {
                                if (pwr_down_ms && tnow - pwr_down_ms >= 1200) {
                                    panel_log("pwr long-press (%llu ms) -> exit", (unsigned long long)(tnow - pwr_down_ms));
                                    ui.running = 0;
                                    break;
                                }
                                pwr_down_ms = 0;
                            }
                            continue;
                        }
                        if (!menu_hold_on) {
                            if (ev.code == A40_KEY_PREV) {
                                if (ev.value == 1) {
                                    prev_down = 1; prev_press_ms = tnow;
                                    if (combo_exit_armed && (next_down || (next_rel_ms > 0 && tnow - next_rel_ms <= 80 && tnow - next_press_ms <= 500))) {
                                        ui.running = 0; break;
                                    }
                                } else if (ev.value == 0) { prev_rel_ms = tnow; prev_down = 0; }
                            } else if (ev.code == A40_KEY_NEXT) {
                                if (ev.value == 1) {
                                    next_down = 1; next_press_ms = tnow;
                                    if (combo_exit_armed && (prev_down || (prev_rel_ms > 0 && tnow - prev_rel_ms <= 80 && tnow - next_press_ms <= 500))) {
                                        ui.running = 0; break;
                                    }
                                } else if (ev.value == 0) { next_rel_ms = tnow; next_down = 0; }
                            }
                            continue;
                        }
                        if (ev.code == A40_KEY_PREV) {
                            if (ev.value == 1) {
                                prev_down = 1; prev_press_ms = tnow;
                                if (combo_exit_armed && (next_down || (next_rel_ms > 0 && tnow - next_rel_ms <= 60 && tnow - next_press_ms <= 500))) {
                                    ui.running = 0; break;
                                }
                            } else if (ev.value == 0) {
                                prev_rel_ms = tnow;
                                if (prev_down && !next_down && combo_exit_armed) {
                                    if (ui.page == 0) { if (ui.list_page > 0) ui.list_page--; }
                                    else photo_step(&ui, -1);
                                    need_redraw = 1;
                                }
                                prev_down = 0;
                            }
                        } else if (ev.code == A40_KEY_NEXT) {
                            if (ev.value == 1) {
                                next_down = 1; next_press_ms = tnow;
                                if (combo_exit_armed && (prev_down || (prev_rel_ms > 0 && tnow - prev_rel_ms <= 60 && tnow - next_press_ms <= 500))) {
                                    ui.running = 0; break;
                                }
                            } else if (ev.value == 0) {
                                next_rel_ms = tnow;
                                if (next_down && !prev_down && combo_exit_armed) {
                                    if (ui.page == 0) {
                                        if ((ui.list_page + 1) * SONGS_PER_PAGE < list_entry_count(&ui)) ui.list_page++;
                                    } else photo_step(&ui, +1);
                                    need_redraw = 1;
                                }
                                next_down = 0;
                            }
                        } else if (ev.code == A40_KEY_PLAY) {
                            if (ev.value == 1) {
                                if (combo_exit_armed && (prev_down || next_down)) { ui.running = 0; break; }
                                if (now_ms() - ui.last_action > 400) do_toggle_play(&ui, &st);
                                need_redraw = 1;
                            }
                        } else if (ev.code == A40_KEY_VOL_UP) {
                            if (ev.value == 1) do_vol(&ui, &st, +4);
                            if (ev.value == 1) need_redraw = 1;
                        } else if (ev.code == A40_KEY_VOL_DOWN) {
                            if (ev.value == 1) do_vol(&ui, &st, -4);
                            if (ev.value == 1) need_redraw = 1;
                        }
                    }
                }
            }
        }

        /* HOLD toggle */
        {
            int hnow = is_hold_switch_on(icx_key_fd);
            if (hnow != menu_hold_on) {
                menu_hold_on = hnow;
                if (menu_hold_on) {
                    struct timespec ts = {0, 40000000L};
                    nanosleep(&ts, NULL);
                    if (read_himax_sleep() == 1) write_himax_sleep(0);
                }
                panel_log("HOLD -> %d", menu_hold_on);
                show_toast(&ui, menu_hold_on ? COL_GOLD : COL_CYAN,
                           menu_hold_on ? "侧键控制面板" : "侧键回到原机");
                need_redraw = 1;
            }
        }

        /* periodic tick: state refresh, auto advance, slideshow, toast expiry */
        if (tnow - last_tick_ms >= 1000 || need_redraw) {
            LanState nt;
            read_lan_state(&nt);
            if (strcmp(nt.state, st.state) != 0 || strcmp(nt.cur_id, st.cur_id) != 0 ||
                strcmp(nt.cur_title, st.cur_title) != 0 || nt.vol != st.vol) {
                need_redraw = 1;
            }
            st = nt;
            if (tnow - last_tick_ms >= 1000) {
                last_tick_ms = tnow;
                /* auto advance when a track ends (aplay is gone while state still says playing) */
                if (strcmp(st.state, "playing") == 0 && !st.aplay_alive &&
                    tnow - ui.last_action > 2500 && g_song_count > 0) {
                    do_next(&ui, &st);
                    need_redraw = 1;
                }
                if (strcmp(st.state, "playing") == 0) need_redraw = 1; /* progress bar */
                if (ui.page == 1 && ui.slide_on && g_photo_count > 0 &&
                    tnow - ui.slide_last >= PHOTO_SLIDE_MS) {
                    ui.slide_last = tnow;
                    photo_step(&ui, +1);
                    need_redraw = 1;
                }
                if (ui.toast[0] && tnow >= ui.toast_until) { ui.toast[0] = 0; need_redraw = 1; }
            }
        }

        /* cover art for the now-playing song (fetched once per song id) */
        {
            int c0 = g_cover_loaded;
            cover_sync(&ui, &st);
            if (c0 != g_cover_loaded) need_redraw = 1;
        }

        if (ui.running && !g_sig_exit && need_redraw) {
            render_all(fb->draw_buf, &ui, &st);
            fb_blit_buf(fb, fb->draw_buf);
            if (tap_t0) {
                panel_log("ui feedback %llums", (unsigned long long)(now_ms() - tap_t0));
                tap_t0 = 0;
            }
            last_act_ms = tnow;
        }
    }

    /* Leaving the panel: hand the audio path back to the stock player.
     *  - stop the LAN stream (aplay on hw:0,1) and restore the stock mixer routes
     *  - wake the touch IC (HOLD ON exit used to leave it asleep)
     *  - turn the backlight back on if it was off, release the wake lock */
    panel_log("exit: stopping LAN stream and restoring mixer");
    lan_action_sync("lan_stop", "", 7000);
    if (read_himax_sleep() == 1) write_himax_sleep(0);
    if (read_backlight() == 0) {
        int v = bl_saved >= 12 ? bl_saved : 25;
        write_backlight(v);
    }
    panel_wake_lock(0);
    {
        LanState est;
        read_lan_state(&est);
        panel_log("exit cleanup done: himax_sleep=%d bl=%d lan_state=%s",
                  read_himax_sleep(), read_backlight(), est.state);
    }
    close_input_nodes(inodes, n_in);
    return 0;
}

#endif /* !PANEL_HOST_PREVIEW */

/* =========================== main =========================== */
int main(int argc, char **argv)
{
    const char *preview_path = NULL;
    int preview_page = 0;
    int i;

    init_paths();
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--preview") == 0 && i + 1 < argc) preview_path = argv[++i];
        else if (strcmp(argv[i], "--page") == 0 && i + 1 < argc) preview_page = atoi(argv[++i]);
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: %s [--preview out.bmp [--page 0|1]]\n", argv[0]);
            return 0;
        }
    }

    if (preview_path) {
        uint32_t *buf = (uint32_t *)calloc((size_t)PANEL_W * PANEL_H, sizeof(uint32_t));
        PanelUI ui;
        LanState st;
        int rc;
        if (!buf) return 1;
        memset(&ui, 0, sizeof(ui));
        memset(&st, 0, sizeof(st));
        ui.running = 1;
        ui.photo_loaded_idx = -1;
        ui.cur_song_idx = -1;
        ui.page = preview_page;
        load_srv();
        load_songs(&ui);
        {
            const char *pv_b = getenv("A40_PANEL_PREVIEW_BROWSE");
            load_browse(&ui, pv_b ? pv_b : "");
        }
        read_lan_state(&st);
        cover_sync(&ui, &st);
        net_refresh_wifi();
        net_poll_bridge(now_ms());
        if (preview_page == 1) {
            load_photos_list(&ui);
            if (g_photo_count > 0) load_photo_frame(&ui, 0);
        }
        render_all(buf, &ui, &st);
        rc = write_bmp24(preview_path, buf, PANEL_W, PANEL_H);
        printf("preview written: %s (%s, songs=%d srv=%s)\n", preview_path,
               rc == 0 ? "ok" : "FAIL", g_song_count, g_srv);
        free(buf);
        return rc == 0 ? 0 : 1;
    }

#ifndef PANEL_HOST_PREVIEW
    {
        PanelFB fb;
        QsgGuard qsg;
        panel_log("main: enter pid=%ld", (long)getpid());
        /* singleton guard */
        {
            FILE *pf = fopen(PID_FILE, "r");
            if (pf) {
                long old_pid = 0;
                if (fscanf(pf, "%ld", &old_pid) == 1 && old_pid > 1) {
                    if (panel_pid_alive(old_pid)) {
                        /* 旧面板可能正在退出清理（刚被 open_menu 关掉又立刻重开）：
                         * 等它最多 2s，还活着才认为真的已有实例在跑 */
                        int k, still = 1;
                        fclose(pf);
                        for (k = 0; k < 10 && still; k++) {
                            struct timespec ts = {0, 200000000L};
                            nanosleep(&ts, NULL);
                            still = panel_pid_alive(old_pid);
                        }
                        if (still) {
                            panel_log("singleton: pid=%ld already running, exit", old_pid);
                            return 0;
                        }
                        panel_log("singleton: old pid=%ld was exiting, taking over", old_pid);
                        pf = NULL;
                    } else {
                        fclose(pf);
                        pf = NULL;
                    }
                }
                if (pf) fclose(pf);
            }
            pf = fopen(PID_FILE, "w");
            if (pf) { fprintf(pf, "%ld\n", (long)getpid()); fclose(pf); }
        }
        mkdir(g_tmp_dir, 0755);
        qsg_guard_attach(&qsg, panel_log);
        if (fb_open_and_save(&fb, g_fb_dev) != 0) {
            panel_log("failed to open framebuffer %s", g_fb_dev);
            qsg_guard_detach(&qsg);
            unlink(PID_FILE);
            return 1;
        }
        run_panel(&fb, &qsg);
        qsg_guard_detach(&qsg);
        fb_close_and_restore(&fb);
        unlink(PID_FILE);
    }
    return 0;
#else
    fprintf(stderr, "host preview build: use --preview out.bmp\n");
    return 1;
#endif
}
