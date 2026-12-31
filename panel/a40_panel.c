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
#define COVER_SIZE 240
#define PHOTO_FRAME_W 480
#define PHOTO_FRAME_H 528
#define PHOTO_FRAME_MAX_W 960
#define PHOTO_FRAME_MAX_H 1056
#define PHOTO_FRAME_BYTES ((size_t)PHOTO_FRAME_W * PHOTO_FRAME_H * 4)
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
#define COL_PROG_TRACK  0x3A3A3Au
#define COL_PRESS_FILL  0x3A3220u
#define COL_GROUP       0x9A9A9Au

/* layout (v2 touch UI) */
#define LIST_Y0         422
#define SET_Y0          76
#define SET_ROW_H       66
#define SET_GRP_H       42
#define ROW_H           86

static int g_press_x = -1, g_press_y = -1;   /* 当前按下点（屏幕坐标），用于按下高亮 */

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
static char g_api_sh[128]    = "/system/etc/cfw_web/api.sh";
static char g_feat_file[256] = "/data/a40_feat/feat_settings.txt";
static char g_mix_bin[128]   = "/system/etc/cfw_web/bin/a40_mix";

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
    set_default(g_api_sh, sizeof(g_api_sh), "A40_PANEL_API_SH", "/system/etc/cfw_web/api.sh");
    set_default(g_feat_file, sizeof(g_feat_file), "A40_PANEL_FEAT_FILE", "/data/a40_feat/feat_settings.txt");
    set_default(g_mix_bin, sizeof(g_mix_bin), "A40_PANEL_MIX_BIN", "/system/etc/cfw_web/bin/a40_mix");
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

/* 只画 [ymin, ymax) 可见部分（滚动列表用） */
static void draw_card_clip(uint32_t *buf, Rect r, uint32_t fill, uint32_t border, int ymin, int ymax)
{
    int y0 = r.y < ymin ? ymin : r.y;
    int y1 = r.y + r.h > ymax ? ymax : r.y + r.h;
    if (y1 <= y0) return;
    draw_rect(buf, r.x, y0, r.w, y1 - y0, border);
    if (y1 - y0 > 2) draw_rect(buf, r.x + 1, y0 + 1, r.w - 2, y1 - y0 - 2, fill);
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

static const char *draw_text_ellipsis_clip(uint32_t *buf, int x, int y, const A40Font *font,
                                           uint32_t color, const char *utf8, int max_x,
                                           int clip_y0, int clip_y1)
{
    const char *p = utf8;
    const char *last_ok = utf8;
    int cx = x;
    uint32_t cp;
    while ((cp = utf8_next(&p)) != 0) {
        const A40Font *gf;
        const A40Glyph *g = glyph_for(font, cp, &gf);
        if (!g) { cx += 10; last_ok = p; continue; }
        if (cx + g->adv > x + max_x) break;
        draw_glyph(buf, cx, y, gf, g, color, clip_y0, clip_y1);
        cx += g->adv;
        last_ok = p;
    }
    if (*last_ok) {
        int dw = measure_text(font, "..");
        if (cx + dw > x + max_x) cx = x + max_x - dw;
        if (cx > x) draw_text_clip(buf, cx, y, font, color, "..", x + max_x, clip_y0, clip_y1);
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
    if (g_press_x >= 0 && g_press_x >= r.x && g_press_x < r.x + r.w &&
        g_press_y >= r.y && g_press_y < r.y + r.h) {
        fill = COL_PRESS_FILL; border = COL_GOLD; fg = COL_GOLD;
    }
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
    int page;            /* 0 = music, 1 = photos, 2 = settings */
    int list_page;
    int scroll_y;        /* 歌曲列表滚动偏移(px) */
    float scroll_vel;    /* 惯性速度(px/s) */
    int set_scroll_y;    /* 设置页滚动偏移 */
    float set_vel;
    float scroll_f, set_f;   /* 惯性浮点累加位置 */
    int browse_loading;      /* 曲库异步加载中 */
    int pan_x, pan_y;        /* 照片放大后视口在整幅帧内的左上角（平移） */
    int seek_drag;       /* 正在拖进度条 */
    int seek_preview;    /* 拖动预览位置(秒) */
    int pressing;        /* 手指按下中（按钮高亮） */
    int press_x, press_y;
    int swipe_dx;        /* 页面横滑预览位移 */
    int slider_id;       /* 正在拖动的设置滑块 id（-1 无） */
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
static uint32_t g_frame_buf[PHOTO_FRAME_MAX_W * PHOTO_FRAME_MAX_H];
static int g_frame_loaded = 0;
static int g_frame_fw = PHOTO_FRAME_W, g_frame_fh = PHOTO_FRAME_H;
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

static int photo_frame_dims_of(int zoom_lvl, int *fw, int *fh)
{
    int z = 100 + (zoom_lvl < 0 ? 0 : zoom_lvl > 2 ? 2 : zoom_lvl) * 50;
    *fw = PHOTO_FRAME_W * z / 100;
    *fh = PHOTO_FRAME_H * z / 100;
    return z;
}

static void photo_frame_dims(const PanelUI *ui, int *fw, int *fh)
{
    photo_frame_dims_of(ui->photo_zoom, fw, fh);
}

static void photo_pan_reset(PanelUI *ui)
{
    ui->pan_x = (g_frame_fw - PHOTO_FRAME_W) / 2;
    ui->pan_y = (g_frame_fh - PHOTO_FRAME_H) / 2;
    if (ui->pan_x < 0) ui->pan_x = 0;
    if (ui->pan_y < 0) ui->pan_y = 0;
}

/* 读 RGB565 帧文件（2B/px）并逐行展开为帧缓冲像素 0x00RRGGBB；成功返回 1 */
static int photo_read_565(const char *path, int fw, int fh)
{
    FILE *fp = fopen(path, "rb");
    size_t rowbytes = (size_t)fw * 2, n;
    unsigned char *row = (unsigned char *)malloc(rowbytes);
    int y, x, ok = 1;
    if (!fp) return 0;
    if (!row) { fclose(fp); return 0; }
    for (y = 0; y < fh && ok; y++) {
        uint32_t *dst = g_frame_buf + (size_t)y * fw;
        n = fread(row, 1, rowbytes, fp);
        if (n != rowbytes) { ok = 0; break; }
        for (x = 0; x < fw; x++) {
            unsigned v = (unsigned)row[2 * x] | ((unsigned)row[2 * x + 1] << 8);
            unsigned r8 = ((v >> 11) & 31), g6 = ((v >> 5) & 63), b5 = (v & 31);
            r8 = (r8 << 3) | (r8 >> 2);
            g6 = (g6 << 2) | (g6 >> 4);
            b5 = (b5 << 3) | (b5 >> 2);
            dst[x] = (r8 << 16) | (g6 << 8) | b5;
        }
    }
    free(row);
    fclose(fp);
    return ok;
}

static int load_photo_frame(PanelUI *ui, int idx)
{
    char path[320], url[360];
    FILE *fp;
    int fw, fh;
    if (idx < 0 || idx >= g_photo_count) return -1;
    photo_frame_dims(ui, &fw, &fh);
    snprintf(path, sizeof(path), "%s/frame.raw", g_tmp_dir);
    if (g_srv[0]) {
        snprintf(url, sizeof(url), "%s%s/api/photo?id=%s&frame=1&rot=%d&zoom=100&w=%d&h=%d&fmt=565",
                 srv_scheme(), g_srv, g_photo_ids[idx], (ui->photo_rot & 3) * 90, fw, fh);
        download_to_file(url, path, 12);
    }
    if (!photo_read_565(path, fw, fh)) return -1;
    g_frame_fw = fw;
    g_frame_fh = fh;
    g_frame_loaded = 1;
    ui->photo_loaded_idx = idx;
    photo_pan_reset(ui);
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

#ifndef PANEL_HOST_PREVIEW
/* 预取双槽：看图时后台下载「下一张 + 上一张」，切换时命中则本地直读（RGB565，传输减半） */
typedef struct {
    pid_t pid;
    int idx, done, rot, zoom, fw, fh;
    char path[320];
} PfSlot;
static PfSlot g_pf[2];

static void pf_kill(PfSlot *s)
{
    if (s->pid > 0) { kill(s->pid, SIGKILL); waitpid(s->pid, NULL, 0); s->pid = -1; }
    s->done = 0;
}

static void photo_prefetch_dir(int slot, int idx)
{
    char url[360];
    pid_t pid;
    int fw, fh, zl;
    PfSlot *s = &g_pf[slot];
    if (idx < 0 || idx >= g_photo_count) return;
    pf_kill(s);
    s->idx = idx;
    s->rot = g_photo_rot[idx] & 3;
    zl = g_photo_zoom[idx] % 3;
    s->zoom = zl;
    photo_frame_dims_of(zl, &fw, &fh);
    s->fw = fw;
    s->fh = fh;
    snprintf(s->path, sizeof(s->path), "%s/frame_pf%d.raw", g_tmp_dir, slot);
    snprintf(url, sizeof(url), "%s%s/api/photo?id=%s&frame=1&rot=%d&zoom=100&w=%d&h=%d&fmt=565",
             srv_scheme(), g_srv, g_photo_ids[idx], s->rot, fw, fh);
    pid = fork();
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
        execl(g_busybox, "wget", "-q", "-T", "12", "-O", s->path, url, (char *)NULL);
        _exit(127);
    }
    if (pid > 0) {
        s->pid = pid;
        panel_log("frame prefetch %s idx=%d", slot ? "prev" : "next", idx);
    }
}

static void photo_prefetch_around(int idx)
{
    photo_prefetch_dir(0, (idx + 1 < g_photo_count) ? idx + 1 : 0);
    photo_prefetch_dir(1, (idx - 1 >= 0) ? idx - 1 : g_photo_count - 1);
}
#endif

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
        int fw, fh;
        photo_frame_dims(ui, &fw, &fh);
        /* 命中预取：目标张已在本地文件，直接读入帧缓冲（秒开，不走网络）；双槽 next/prev */
        {
            int k;
            for (k = 0; k < 2; k++) {
                PfSlot *s = &g_pf[k];
                if (!(s->done && s->idx == idx && s->rot == (ui->photo_rot & 3) && s->zoom == ui->photo_zoom)) continue;
                if (photo_read_565(s->path, s->fw, s->fh)) {
                    g_frame_fw = s->fw;
                    g_frame_fh = s->fh;
                    g_frame_loaded = 1;
                    ui->photo_loaded_idx = idx;
                    ui->photo_pending = 0;
                    photo_pan_reset(ui);
                    panel_log("frame prefetch hit (%s) idx=%d", k ? "prev" : "next", idx);
                    photo_prefetch_around(idx);
                    return;
                }
                break;
            }
        }
        if (g_ph_pid > 0) { kill(g_ph_pid, SIGKILL); waitpid(g_ph_pid, NULL, 0); g_ph_pid = -1; }
        frame_path_buf(path, sizeof(path));
        snprintf(url, sizeof(url), "%s%s/api/photo?id=%s&frame=1&rot=%d&zoom=100&w=%d&h=%d&fmt=565",
                 srv_scheme(), g_srv, g_photo_ids[idx], (ui->photo_rot & 3) * 90, fw, fh);
        pid = fork();
        if (pid == 0) {
            int fd = open("/dev/null", O_RDWR);
            if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
            execl(g_busybox, "wget", "-q", "-T", "12", "-O", path, url, (char *)NULL);
            _exit(127);
        }
        if (pid > 0) {
            g_frame_fw = fw;
            g_frame_fh = fh;
            g_ph_pid = pid; g_ph_idx = idx; g_ph_t0 = now_ms();
            /* 大帧按带宽放宽超时：慢 WiFi（~300KB/s）下 4MB 也要 ~14s */
            g_ph_deadline = g_ph_t0 + 9000 + (unsigned long long)((size_t)fw * fh * 4 / 250000);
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
    {
        int si;
        for (si = 0; si < 2; si++) {
            PfSlot *s = &g_pf[si];
            if (s->pid > 0) {
                int pst = 0;
                if (waitpid(s->pid, &pst, WNOHANG) == s->pid) {
                    s->pid = -1;
                    s->done = (WIFEXITED(pst) && WEXITSTATUS(pst) == 0);
                }
            }
        }
    }
    if (g_ph_pid <= 0) return;
    r = waitpid(g_ph_pid, &status, WNOHANG);
    if (r == g_ph_pid) {
        int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        int idx = g_ph_idx;
        g_ph_pid = -1;
        if (ok) {
            char path[320];
            frame_path_buf(path, sizeof(path));
            if (photo_read_565(path, g_frame_fw, g_frame_fh)) {
                g_frame_loaded = 1;
                ui->photo_loaded_idx = idx;
                ui->photo_pending = 0;
                g_ph_retry = 0;
                g_ph_tries = 0;
                photo_pan_reset(ui);
                panel_log("frame ok idx=%d rot=%d zoom=%d %llums", idx, (ui->photo_rot & 3) * 90,
                          photo_zoom_pct(ui), (unsigned long long)(tnow - g_ph_t0));
                *need_redraw = 1;
                /* 后台预取下一张（浏览方向 +1），点「下一张」时本地文件直读 */
                photo_prefetch_around(idx);
                return;
            }
            panel_log("frame short read idx=%d", idx);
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
/* ================= new UI kit (v4): palette, shapes, icons, battery, ui_mode ================= */
#define C_BG        0x0E1016u
#define C_CARD      0x1A1E28u
#define C_CARD_HI   0x262C3Au
#define C_LINE      0x252B38u
#define C_RED       0xF04B45u
#define C_RED_DK    0x331717u
#define C_WHITE     0xF4F5F8u
#define C_MUTED     0x9AA2B1u
#define C_GREEN     0x2ED573u
#define C_GREEN_DK  0x173524u
#define C_SW_OFF    0x3A4152u
#define C_CYAN      0x35C7E8u
#define C_CYAN_DK   0x0F2E38u
#define C_GOLD      0xC0A565u

/* layout bands */
#define STATUS_H        44
#define NAV_Y           716
#define NAV_H           84
#define LIB_TOP         108
#define LIB_BOT         (NAV_Y)
#define SET_VIEW_TOP    104
#define SET_VIEW_BOT    (NAV_Y)
#define LIB_ROW_H       84
#define SET_ROW_BASE    72
#define SET_SLIDER_ROW_H 104
#undef SET_GRP_H
#define SET_GRP_H       44

static int g_user_wants_native = 0;   /* 用户主动退出到原生界面（区别于重启/SIGKILL） */

/* ---------------- integer sqrt & primitives ---------------- */
static int isqrt_i(int v)
{
    int r = 0;
    if (v <= 0) return 0;
    while (r * r < v) r++;
    return r;
}

static void draw_rect_clip_y(uint32_t *buf, int x, int y, int w, int h, uint32_t col, int ymin, int ymax)
{
    int y0 = y < ymin ? ymin : y;
    int y1 = (y + h) > ymax ? ymax : (y + h);
    if (y1 <= y0) return;
    draw_rect(buf, x, y0, w, y1 - y0, col);
}

static void draw_circle(uint32_t *buf, int cx, int cy, int r, uint32_t col, int ymin, int ymax)
{
    int dy;
    for (dy = -r; dy <= r; dy++) {
        int yy = cy + dy;
        int hw;
        if (yy < ymin || yy >= ymax || yy < 0 || yy >= PANEL_H) continue;
        if (dy > r) continue;
        {
            int rem = r * r - dy * dy;
            /* integer sqrt via isqrt_i (small r, fine) */
            hw = isqrt_i(rem);
            while (hw > 0 && hw * hw > rem) hw--;
        }
        draw_rect(buf, cx - hw, yy, hw * 2 + 1, 1, col);
    }
}

static void draw_ring(uint32_t *buf, int cx, int cy, int r_out, int r_in, uint32_t col)
{
    int dy;
    for (dy = -r_out; dy <= r_out; dy++) {
        int yy = cy + dy;
        int w_out, w_in;
        if (yy < 0 || yy >= PANEL_H) continue;
        w_out = isqrt_i(r_out * r_out - dy * dy);
        while (w_out > 0 && w_out * w_out > r_out * r_out - dy * dy) w_out--;
        if (dy < -r_in || dy > r_in) {
            draw_rect(buf, cx - w_out, yy, w_out * 2 + 1, 1, col);
        } else {
            w_in = isqrt_i(r_in * r_in - dy * dy);
            while (w_in > 0 && w_in * w_in > r_in * r_in - dy * dy) w_in--;
            if (cx - w_out <= cx - w_in - 1) draw_rect(buf, cx - w_out, yy, w_out - w_in, 1, col);
            if (cx + w_in + 1 <= cx + w_out) draw_rect(buf, cx + w_in + 1, yy, w_out - w_in, 1, col);
        }
    }
}

/* filled rounded rect, radius r (r <= min(w,h)/2). O(w*h) worst small rects. */
static void fill_round_rect(uint32_t *buf, int x, int y, int w, int h, int r, uint32_t col, int ymin, int ymax)
{
    int yy;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r < 0) r = 0;
    for (yy = 0; yy < h; yy++) {
        int py = y + yy;
        int inset = 0;
        if (r > 0 && yy < r) {
            int dy = r - 1 - yy;
            inset = r - isqrt_i(r * r - dy * dy - 1);
            if (inset < 0) inset = 0;
        } else if (r > 0 && yy >= h - r) {
            int dy = yy - (h - r);
            inset = r - isqrt_i(r * r - dy * dy - 1);
            if (inset < 0) inset = 0;
        }
        if (py < ymin || py >= ymax) continue;
        draw_rect(buf, x + inset, py, w - inset * 2, 1, col);
    }
}

static void fill_round_outline(uint32_t *buf, int x, int y, int w, int h, int r, uint32_t fill, uint32_t border, int ymin, int ymax)
{
    fill_round_rect(buf, x, y, w, h, r, border, ymin, ymax);
    if (w > 2 && h > 2) fill_round_rect(buf, x + 1, y + 1, w - 2, h - 2, r > 0 ? r - 1 : 0, fill, ymin, ymax);
}

static int pt_in_circle(int x, int y, int cx, int cy, int r)
{
    long dx = x - cx, dy = y - cy;
    return dx * dx + dy * dy <= (long)r * r;
}

static void draw_tri_left(uint32_t *buf, int right_x, int top_y, int base_h, int w, uint32_t col)
{
    int i;
    for (i = 0; i < w; i++) {
        int frac = (i * base_h) / w;
        int y0 = top_y + (base_h - frac) / 2;
        draw_rect(buf, right_x - i, y0, 1, frac, col);
    }
}

static void draw_tri_right(uint32_t *buf, int left_x, int top_y, int base_h, int w, uint32_t col)
{
    int i;
    for (i = 0; i < w; i++) {
        int frac = (i * base_h) / w;
        int y0 = top_y + (base_h - frac) / 2;
        draw_rect(buf, left_x + i, y0, 1, frac, col);
    }
}

/* icon ids */
#define ICON_PLAY      0
#define ICON_PAUSE     1
#define ICON_PREV      2
#define ICON_NEXT      3
#define ICON_LIBRARY   4
#define ICON_PHOTO     5
#define ICON_GEAR      6
#define ICON_FOLDER    7
#define ICON_SPEAKER   8

static void draw_icon(uint32_t *buf, int id, int cx, int cy, int size, uint32_t col, int ymin, int ymax)
{
    int h = size / 2, q = size / 4;
    if (ymin < 0) ymin = 0;
    if (ymax > PANEL_H) ymax = PANEL_H;
    switch (id) {
        case ICON_PLAY: { /* filled RIGHT triangle ▶（竖边在左、尖朝右），光学居中 */
            int i, w = size * 3 / 5, bh = size * 4 / 5;
            int left = cx - w / 2 - size / 16;
            for (i = 0; i < w; i++) {
                int fh = ((w - i) * bh) / w;
                draw_rect_clip_y(buf, left + i, cy - fh / 2, 1, fh ? fh : 1, col, ymin, ymax);
            }
            break;
        }
        case ICON_PAUSE:
            draw_rect_clip_y(buf, cx - h * 3 / 5, cy - h * 4 / 5, size * 2 / 9, size * 8 / 10, col, ymin, ymax);
            draw_rect_clip_y(buf, cx + h * 3 / 5 - size * 2 / 9, cy - h * 4 / 5, size * 2 / 9, size * 8 / 10, col, ymin, ymax);
            break;
        case ICON_PREV: {   /* |◀  竖条在左 + 朝左的三角（draw_tri_right = 尖朝左） */
            int bh = size * 6 / 5, ty = cy - bh / 2;
            int bw = size / 8 + 2, gap = 3, tw = bh * 13 / 30;
            int x0 = cx - (bw + gap + tw) / 2;
            draw_rect_clip_y(buf, x0, ty, bw, bh, col, ymin, ymax);
            draw_tri_right(buf, x0 + bw + gap, ty, bh, tw, col);
            break;
        }
        case ICON_NEXT: {   /* ▶|  朝右的三角（draw_tri_left = 尖朝右）+ 竖条在右 */
            int bh = size * 6 / 5, ty = cy - bh / 2;
            int bw = size / 8 + 2, gap = 3, tw = bh * 13 / 30;
            int x0 = cx - (tw + gap + bw) / 2;
            draw_tri_left(buf, x0 + tw, ty, bh, tw, col);
            draw_rect_clip_y(buf, x0 + tw + gap, ty, bw, bh, col, ymin, ymax);
            break;
        }
        case ICON_LIBRARY:
            draw_rect_clip_y(buf, cx - h * 4 / 5, cy - h * 3 / 4, size * 4 / 5, size / 6, col, ymin, ymax);
            draw_rect_clip_y(buf, cx - h * 4 / 5, cy - size / 12, size, size / 6, col, ymin, ymax);
            draw_rect_clip_y(buf, cx - h * 4 / 5, cy + h * 2 / 5, size * 4 / 5, size / 6, col, ymin, ymax);
            break;
        case ICON_PHOTO:
            fill_round_outline(buf, cx - h * 4 / 5, cy - h * 3 / 4, size * 8 / 5, size * 3 / 2, 4, C_BG, col, ymin, ymax);
            draw_circle(buf, cx - q, cy - q, size / 10 > 2 ? size / 10 : 2, col, ymin, ymax);
            draw_tri_right(buf, cx - h / 3, cy + h / 8 - size / 6, size / 4, size / 3, col);
            break;
        case ICON_GEAR:
            draw_circle(buf, cx, cy, size * 2 / 5, col, ymin, ymax);
            draw_circle(buf, cx, cy, size / 5, C_BG, ymin, ymax);
            draw_rect_clip_y(buf, cx - size / 10, cy - size / 2, size / 5, size, col, ymin, ymax);
            draw_rect_clip_y(buf, cx - size / 2, cy - size / 10, size, size / 5, col, ymin, ymax);
            /* punch center hole again for clean look */
            draw_circle(buf, cx, cy, size / 6, C_BG, ymin, ymax);
            break;
        case ICON_FOLDER:
            fill_round_rect(buf, cx - size / 2, cy - size / 3, size * 2 / 5, size / 6, 2, col, ymin, ymax);
            fill_round_rect(buf, cx - size / 2, cy - size / 5, size, size * 3 / 5, 4, col, ymin, ymax);
            break;
        case ICON_SPEAKER:
            draw_rect_clip_y(buf, cx - size / 2, cy - size / 5, size / 4, size * 2 / 5, col, ymin, ymax);
            draw_tri_right(buf, cx - size / 4, cy - size / 3, size * 2 / 3, size * 2 / 5, col);
            draw_rect_clip_y(buf, cx + size / 6, cy - size / 4, 3, size / 2, col, ymin, ymax);
            draw_rect_clip_y(buf, cx + size / 3, cy - size / 3, 3, size * 2 / 3, col, ymin, ymax);
            break;
        default: break;
    }
}

static void draw_switch(uint32_t *buf, int x, int y, int on, int ymin, int ymax)
{
    /* iOS-like pill: 56 x 30, knob r=13 */
    uint32_t track = on ? C_GREEN : C_SW_OFF;
    fill_round_rect(buf, x, y, 56, 30, 15, track, ymin, ymax);
    {
        int kx = on ? x + 26 : x + 2;
        draw_circle(buf, kx + 14, y + 15, 13, C_WHITE, ymin, ymax);
    }
}

/* text with real ink vertical centering (uses glyph yoff metrics) */
static void ink_vmetrics(const A40Font *font, const char *s, int *top_off, int *bot_off)
{
    const char *p = s;
    uint32_t cp;
    int t0 = 1000, b0 = -1000;
    while ((cp = utf8_next(&p)) != 0) {
        const A40Font *gf;
        const A40Glyph *g = glyph_for(font, cp, &gf);
        if (g && g->w > 0 && g->h > 0) {
            if (g->yoff < t0) t0 = g->yoff;
            if (g->yoff + g->h > b0) b0 = g->yoff + g->h;
        }
    }
    if (t0 == 1000) { t0 = 5; b0 = font->line_h; }
    *top_off = t0;
    *bot_off = b0;
}

static void draw_text_centered_ink(uint32_t *buf, Rect r, const A40Font *font, uint32_t col,
                                   const char *label, int ymin, int ymax)
{
    int tw = measure_text(font, label);
    int t0, b0, th, tx, ty;
    ink_vmetrics(font, label, &t0, &b0);
    th = b0 - t0;
    tx = r.x + (r.w - tw) / 2;
    if (tx < r.x + 4) tx = r.x + 4;
    ty = r.y + (r.h - th) / 2 - t0;
    draw_text_clip(buf, tx, ty, font, col, label, r.x + r.w - 4, ymin < r.y - 6 ? ymin : r.y - 6, ymax > r.y + r.h + 6 ? ymax : r.y + r.h + 6);
}

/* centered single-line ellipsis text, exact vertical ink placement */
static void draw_center_text(uint32_t *buf, int cx, int y_top, int max_w, const A40Font *font,
                             uint32_t col, const char *label)
{
    int tw = measure_text(font, label);
    int x;
    char tmp[256];
    if (tw <= max_w) {
        x = cx - tw / 2;
        draw_text(buf, x, y_top, font, col, label, x + max_w);
        return;
    }
    snprintf(tmp, sizeof(tmp), "%s", label);
    {
        size_t n = strlen(tmp);
        while (n > 1) {
            /* trim last UTF-8 char */
            while (n > 1 && (tmp[n - 1] & 0xC0) == 0x80) tmp[--n] = 0;
            tmp[--n] = 0;
            if (n + 4 < sizeof(tmp)) { strcat(tmp, ".."); }
            if (measure_text(font, tmp) <= max_w) break;
            n = strlen(tmp) - 2;
            tmp[n] = 0;
        }
    }
    tw = measure_text(font, tmp);
    x = cx - tw / 2;
    draw_text(buf, x, y_top, font, col, tmp, x + max_w);
}

static int pressed_in(Rect r)
{
    return g_press_x >= r.x && g_press_x < r.x + r.w && g_press_y >= r.y && g_press_y < r.y + r.h;
}

static void draw_soft_btn(uint32_t *buf, Rect r, const char *label, int active, int ymin, int ymax)
{
    int on = active || (g_press_x >= 0 && pressed_in(r));
    uint32_t fill = on ? C_CARD_HI : C_CARD;
    fill_round_rect(buf, r.x, r.y, r.w, r.h, r.h / 2 > 14 ? 14 : r.h / 2, fill, ymin, ymax);
    draw_text_centered_ink(buf, r, &g_font_reg, on ? C_RED : C_WHITE, label, ymin, ymax);
}

/* ---------------- ui_mode (面板替代原生界面开关) ---------------- */
static const char *ui_mode_file(void)
{
    const char *e = getenv("A40_PANEL_UIMODE_FILE");
    return (e && e[0]) ? e : "/data/a40_feat/ui_mode";
}

static void ui_mode_read(char *out, size_t n)
{
    snprintf(out, n, "native");
    {
        char buf[32];
        if (read_file_line(ui_mode_file(), buf, sizeof(buf)) == 0) {
            if (strcmp(buf, "panel") == 0 || strcmp(buf, "native") == 0) snprintf(out, n, "%s", buf);
        }
    }
}

static void ui_mode_write(const char *m)
{
    FILE *fp = fopen(ui_mode_file(), "w");
    if (!fp) { panel_log("ui_mode write failed (%s)", ui_mode_file()); return; }
    fprintf(fp, "%s\n", m);
    fclose(fp);
    panel_log("ui_mode -> %s", m);
}

/* ---------------- 精确电量 ---------------- */
typedef struct {
    int cap;          /* 0..100 (整数百分比，电量计节点） */
    long voltage_uv;  /* 微伏 */
    char status[24];  /* Charging / Not charging / Discharging / Full */
    int usb_online;
    int dc_online;
    int valid;
} BatteryInfo;

static BatteryInfo g_bat;
static long g_bat_hist_prev_cap = -1;
static long g_bat_hist_prev_ts = 0;
static int g_bat_est_pct_x10_per_hour = -1;  /* 放电速率（0.1%/小时），<0 未知 */

static int sysfs_read_int(const char *path, int def)
{
    char b[32];
    if (read_file_line(path, b, sizeof(b)) != 0) return def;
    return atoi(b);
}

static int read_battery(BatteryInfo *b)
{
    char st[32];
#ifdef PANEL_HOST_PREVIEW
    memset(b, 0, sizeof(*b));
    b->cap = 24; b->voltage_uv = 3758862; b->valid = 1;
    b->usb_online = 0; b->dc_online = 0;
    snprintf(b->status, sizeof(b->status), "Not charging");
    { const char *f = getenv("A40_PANEL_FAKE_BAT"); if (f) b->cap = atoi(f); }
    return 1;
#endif
    int cap = sysfs_read_int("/sys/class/power_supply/battery/capacity", -1);
    if (cap < 0 || cap > 100) { memset(b, 0, sizeof(*b)); return 0; }
    memset(b, 0, sizeof(*b));
    b->cap = cap;
    b->voltage_uv = atol((read_file_line("/sys/class/power_supply/battery/voltage_now", st, sizeof(st)) == 0) ? st : "0");
    if (read_file_line("/sys/class/power_supply/battery/status", st, sizeof(st)) != 0) snprintf(st, sizeof(st), "Unknown");
    snprintf(b->status, sizeof(b->status), "%s", st);
    b->usb_online = sysfs_read_int("/sys/class/power_supply/usb/online", 0);
    b->dc_online = sysfs_read_int("/sys/class/power_supply/dc/online", 0);
    b->valid = 1;
    return 1;
}

static void battery_est_file(char *out, size_t n)
{
    snprintf(out, n, "%s/batt_est", g_data_dir);
}

/* update rolling rate estimate; called on capacity change */
static void battery_update_est(const BatteryInfo *b)
{
    long now = (long)(time(NULL));
    char path[256], line[64];
    FILE *fp;
    battery_est_file(path, sizeof(path));
    if (g_bat_hist_prev_cap < 0) {
        /* try to load previous sample from disk */
        if (read_file_line(path, line, sizeof(line)) == 0 && sscanf(line, "%ld %ld", &g_bat_hist_prev_cap, &g_bat_hist_prev_ts) == 2) {
            /* loaded */
        } else {
            g_bat_hist_prev_cap = -1;
        }
    }
    if (g_bat_hist_prev_cap < 0) {
        g_bat_hist_prev_cap = b->cap;
        g_bat_hist_prev_ts = now;
        fp = fopen(path, "w");
        if (fp) { fprintf(fp, "%ld %ld\n", (long)b->cap, now); fclose(fp); }
        return;
    }
    if (now - g_bat_hist_prev_ts >= 600) {
        long dcap = g_bat_hist_prev_cap - b->cap;
        long dt = now - g_bat_hist_prev_ts;
        if (dcap >= 1 && dt >= 600) {
            /* rate in 0.1%/hour = dcap*10*3600/dt */
            g_bat_est_pct_x10_per_hour = (int)((dcap * 36000L) / dt);
            fp = fopen(path, "w");
            if (fp) { fprintf(fp, "%ld %ld\n", (long)b->cap, now); fclose(fp); }
            g_bat_hist_prev_cap = b->cap;
            g_bat_hist_prev_ts = now;
        } else if (b->status[0] && (strcmp(b->status, "Charging") == 0 || b->cap != g_bat_hist_prev_cap)) {
            /* charging or plateau: refresh baseline, rate unknown */
            g_bat_est_pct_x10_per_hour = -1;
            g_bat_hist_prev_cap = b->cap;
            g_bat_hist_prev_ts = now;
            fp = fopen(path, "w");
            if (fp) { fprintf(fp, "%ld %ld\n", (long)b->cap, now); fclose(fp); }
        }
    }
}

static void battery_init(void)
{
    if (read_battery(&g_bat)) battery_update_est(&g_bat);
}

static void battery_poll(uint64_t tnow, int *need_redraw)
{
    static uint64_t next_ms = 0;
    BatteryInfo nb;
    if (tnow < next_ms) return;
    next_ms = tnow + 5000;
    if (!read_battery(&nb)) return;
    if (!g_bat.valid || nb.cap != g_bat.cap || nb.usb_online != g_bat.usb_online ||
        nb.dc_online != g_bat.dc_online || strcmp(nb.status, g_bat.status) != 0) {
        int cap_changed = (!g_bat.valid || nb.cap != g_bat.cap);
        g_bat = nb;
        if (cap_changed) battery_update_est(&g_bat);
        if (need_redraw) *need_redraw = 1;
    }
    g_bat = nb;
}

static const char *battery_status_cn(void)
{
    if (!g_bat.valid) return "未知";
    if (strcmp(g_bat.status, "Charging") == 0) return "充电中";
    if (strcmp(g_bat.status, "Full") == 0) return "已充满";
    if (g_bat.usb_online || g_bat.dc_online) return "未充电";
    return "放电中";
}

static void battery_source_cn(char *out, size_t n)
{
    if (!g_bat.valid) { snprintf(out, n, "未知"); return; }
    if (g_bat.usb_online) snprintf(out, n, "USB 电源");
    else if (g_bat.dc_online) snprintf(out, n, "充电器");
    else snprintf(out, n, "电池供电");
}

static void battery_voltage_text(char *out, size_t n)
{
    /* mV 级精确电压（3.759 V） */
    if (!g_bat.valid || g_bat.voltage_uv <= 0) { snprintf(out, n, "--.--- V"); return; }
    {
        long mv = (g_bat.voltage_uv + 500) / 1000;
        snprintf(out, n, "%ld.%03ld V", mv / 1000, mv % 1000);
    }
}

static void battery_est_text(char *out, size_t n)
{
    if (!g_bat.valid) { snprintf(out, n, "--"); return; }
    if (strcmp(g_bat.status, "Charging") == 0) {
        snprintf(out, n, "正在充电");
        return;
    }
    if (g_bat_est_pct_x10_per_hour > 0) {
        /* 剩余小时*10 = cap(%) * 100 / (0.1%/小时 的速率) */
        long hx10 = (long)g_bat.cap * 100L / g_bat_est_pct_x10_per_hour;
        if (hx10 > 200) snprintf(out, n, "大于 20 小时");
        else snprintf(out, n, "约 %ld.%ld 小时", hx10 / 10, hx10 % 10);
    } else {
        snprintf(out, n, "统计中…");
    }
}

static void draw_chevron_right_clip(uint32_t *buf, int cx, int cy, uint32_t col, int ymin, int ymax)
{
    /* 两段斜线画 ">": 上半段从左上到中心, 下半段从中心到右下 */
    int i;
    for (i = 0; i < 9; i++) {
        draw_rect_clip_y(buf, cx - 4 + i, cy - 9 + i, 3, 3, col, ymin, ymax);
        draw_rect_clip_y(buf, cx - 4 + (8 - i), cy + 1 + i, 3, 3, col, ymin, ymax);
    }
}

static void commit_browse_songs(int force)
{
    if (g_bsong_count > 0) {
        memcpy(g_songs, g_bsongs, sizeof(PanelSong) * (size_t)g_bsong_count);
        g_song_count = g_bsong_count;
    } else if (force) {
        g_song_count = 0;
    }
}

static void parse_browse_js(PanelUI *ui, const char *path, char *js)
{
    int is_all = (strcmp(path, "__all__") == 0);
    g_dir_count = 0;
    g_bsong_count = 0;
    if (!js) return;
    if (is_all) {
        g_bsong_count = parse_songs_json_into(js, g_bsongs, MAX_SONGS);
        snprintf(ui->browse_path, sizeof(ui->browse_path), "__all__");
        snprintf(ui->browse_parent, sizeof(ui->browse_parent), "");
        snprintf(ui->browse_name, sizeof(ui->browse_name), "全部歌曲");
        commit_browse_songs(1);
    } else {
        jget_int(js, "total", &g_browse_total);
        snprintf(ui->browse_path, sizeof(ui->browse_path), "%s", path);
        jget_str(js, "parent", ui->browse_parent, sizeof(ui->browse_parent));
        jget_str(js, "name", ui->browse_name, sizeof(ui->browse_name));
        parse_dirs_json(js);
        g_bsong_count = parse_songs_json_into(js, g_bsongs, MAX_SONGS);
        if (path[0] == 0) {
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
}

static void browse_fetch_url(const char *path, char *url, size_t un)
{
    char enc[420];
    if (strcmp(path, "__all__") == 0) {
        snprintf(url, un, "%s%s/api/songs?limit=500&offset=0", srv_scheme(), g_srv);
    } else {
        url_encode(path, enc, sizeof(enc));
        snprintf(url, un, "%s%s/api/browse?path=%s", srv_scheme(), g_srv, enc);
    }
}

/* 同步版本：仅用于开机/预览首次填充 */
static void load_browse(PanelUI *ui, const char *path)
{
    char fpath[320], url[480];
    char *js;
    snprintf(fpath, sizeof(fpath), "%s/%s", g_tmp_dir, strcmp(path, "__all__") == 0 ? "songs.json" : "browse.json");
    if (g_srv[0]) {
        browse_fetch_url(path, url, sizeof(url));
        download_to_file(url, fpath, 15);
    }
    js = read_text_file(fpath, NULL);
    if (js) {
        parse_browse_js(ui, path, js);
        free(js);
        ui->scroll_y = 0;
        ui->scroll_f = 0.0f;
        panel_log("browse %s: dirs=%d songs=%d playlist=%d", ui->browse_path, g_dir_count, g_bsong_count, g_song_count);
    } else {
        panel_log("browse load failed: '%s'", path);
    }
}

static int g_br_pid = -1;
static char g_br_path[160] = "";
static uint64_t g_br_t0 = 0, g_br_deadline = 0;

/* 异步版本：点击目录/页签立即返回，后台下载完成后主循环应用 */
static void browse_request(PanelUI *ui, const char *path)
{
    ui->browse_loading = 1;
    snprintf(g_br_path, sizeof(g_br_path), "%s", path ? path : "");
    if (g_br_pid > 0) {
#ifdef PANEL_HOST_PREVIEW
        g_br_pid = -1;
#else
        kill(g_br_pid, SIGKILL);
        waitpid(g_br_pid, NULL, 0);
        g_br_pid = -1;
#endif
    }
    panel_log("browse req '%s'", g_br_path);
    if (!g_srv[0]) { ui->browse_loading = 0; show_toast(ui, C_RED, "未找到电脑桥"); return; }
#ifdef PANEL_HOST_PREVIEW
    load_browse(ui, g_br_path);
    ui->browse_loading = 0;
#else
    {
        char fpath[320], url[480];
        pid_t pid;
        snprintf(fpath, sizeof(fpath), "%s/browse_dl.json", g_tmp_dir);
        browse_fetch_url(g_br_path, url, sizeof(url));
        pid = fork();
        if (pid == 0) {
            int fd = open("/dev/null", O_RDWR);
            if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
            execl(g_busybox, "wget", "-q", "-T", "12", "-O", fpath, url, (char *)NULL);
            _exit(127);
        }
        if (pid > 0) {
            g_br_pid = pid;
            g_br_t0 = now_ms();
            g_br_deadline = g_br_t0 + 13000;
        } else ui->browse_loading = 0;
    }
#endif
}

static void browse_poll(PanelUI *ui, uint64_t tnow, int *need_redraw)
{
#ifdef PANEL_HOST_PREVIEW
    (void)ui; (void)tnow; (void)need_redraw;
#else
    int status = 0;
    pid_t r;
    if (g_br_pid <= 0) return;
    r = waitpid(g_br_pid, &status, WNOHANG);
    if (r == g_br_pid) {
        int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        char fpath[320];
        char *js;
        g_br_pid = -1;
        snprintf(fpath, sizeof(fpath), "%s/browse_dl.json", g_tmp_dir);
        js = ok ? read_text_file(fpath, NULL) : NULL;
        if (js) {
            parse_browse_js(ui, g_br_path, js);
            free(js);
            ui->scroll_y = 0;
            ui->scroll_f = 0.0f;
            ui->browse_loading = 0;
            panel_log("browse ok '%s': dirs=%d songs=%d %llums", ui->browse_path, g_dir_count, g_bsong_count,
                      (unsigned long long)(tnow - g_br_t0));
        } else {
            ui->browse_loading = 0;
            panel_log("browse failed '%s' rc=%d", g_br_path, ok ? -1 : (WIFEXITED(status) ? WEXITSTATUS(status) : -2));
            show_toast(ui, C_RED, "曲库加载失败，请重试");
        }
        *need_redraw = 1;
        return;
    }
    if (r < 0 || tnow > g_br_deadline) {
        kill(g_br_pid, SIGKILL);
        waitpid(g_br_pid, NULL, 0);
        g_br_pid = -1;
        ui->browse_loading = 0;
        show_toast(ui, C_RED, "曲库加载超时");
        *need_redraw = 1;
    }
#endif
}

static int browse_has_up(PanelUI *ui)
{
    return ui->browse_path[0] != 0;
}

static int list_entry_count(PanelUI *ui)
{
    return g_dir_count + g_bsong_count;
}

static int g_cv_pid = -1;
static unsigned char g_cv_raw565[COVER_SIZE * COVER_SIZE * 2];

/* RGB565 封面 -> g_cover_buf 字节流（R,G,B,0，与 draw_cover_art 的读取方式一致） */
static int cover_read_565(const char *path)
{
    FILE *fp = fopen(path, "rb");
    size_t want = (size_t)COVER_SIZE * COVER_SIZE * 2, n;
    int i;
    if (!fp) return 0;
    n = fread(g_cv_raw565, 1, want, fp);
    fclose(fp);
    if (n != want) return 0;
    {
        uint8_t *dst = (uint8_t *)g_cover_buf;
        const unsigned char *p = g_cv_raw565;
        for (i = 0; i < COVER_SIZE * COVER_SIZE; i++) {
            unsigned v = (unsigned)p[2 * i] | ((unsigned)p[2 * i + 1] << 8);
            unsigned r8 = ((v >> 11) & 31), g6 = ((v >> 5) & 63), b5 = (v & 31);
            r8 = (r8 << 3) | (r8 >> 2);
            g6 = (g6 << 2) | (g6 >> 4);
            b5 = (b5 << 3) | (b5 >> 2);
            dst[4 * i] = (uint8_t)r8;
            dst[4 * i + 1] = (uint8_t)g6;
            dst[4 * i + 2] = (uint8_t)b5;
            dst[4 * i + 3] = 0;
        }
    }
    return 1;
}
static char g_cv_sid[20] = "";
static uint64_t g_cv_t0 = 0, g_cv_deadline = 0, g_cv_next_try = 0;

static void load_cover(PanelUI *ui, const char *sid)
{
    char path[320], url[480], enc_id[32];
    ui->cover_attempted = 1;
    if (!sid || !sid[0]) { g_cover_loaded = 0; ui->cover_id[0] = 0; return; }
    snprintf(path, sizeof(path), "%s/cover.raw", g_tmp_dir);
#ifdef PANEL_HOST_PREVIEW
    (void)url; (void)enc_id;
    g_cover_loaded = cover_read_565(path);
    if (g_cover_loaded) snprintf(ui->cover_id, sizeof(ui->cover_id), "%s", sid);
    ui->cover_attempted = 1;
#else
    if (!g_srv[0]) return;
    if (g_cv_pid > 0) { kill(g_cv_pid, SIGKILL); waitpid(g_cv_pid, NULL, 0); g_cv_pid = -1; }
    url_encode(sid, enc_id, sizeof(enc_id));
    snprintf(url, sizeof(url), "%s%s/api/cover?id=%s&raw=1&size=%d&fmt=565", srv_scheme(), g_srv, enc_id, COVER_SIZE);
    {
        pid_t pid = fork();
        if (pid == 0) {
            int fd = open("/dev/null", O_RDWR);
            if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
            execl(g_busybox, "wget", "-q", "-T", "8", "-O", path, url, (char *)NULL);
            _exit(127);
        }
        if (pid > 0) {
            g_cv_pid = pid;
            g_cv_t0 = now_ms();
            g_cv_deadline = g_cv_t0 + 9000;
            snprintf(g_cv_sid, sizeof(g_cv_sid), "%s", sid);
            panel_log("cover req %s size=%d", sid, COVER_SIZE);
        }
    }
#endif
}

static void cover_poll(PanelUI *ui, uint64_t tnow, int *need_redraw)
{
#ifdef PANEL_HOST_PREVIEW
    (void)ui; (void)tnow; (void)need_redraw;
#else
    int status = 0;
    pid_t r;
    if (g_cv_pid <= 0) return;
    r = waitpid(g_cv_pid, &status, WNOHANG);
    if (r == g_cv_pid) {
        int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        g_cv_pid = -1;
        if (ok) {
            char path[320];
            snprintf(path, sizeof(path), "%s/cover.raw", g_tmp_dir);
            if (cover_read_565(path)) {
                g_cover_loaded = 1;
                snprintf(ui->cover_id, sizeof(ui->cover_id), "%s", g_cv_sid);
                panel_log("cover %s: ok %llums", g_cv_sid, (unsigned long long)(tnow - g_cv_t0));
            } else {
                g_cover_loaded = 0;
                panel_log("cover short read %s", g_cv_sid);
            }
        } else {
            g_cover_loaded = 0;
            panel_log("cover fail sid=%s", g_cv_sid);
            g_cv_next_try = tnow + 3000;
        }
        *need_redraw = 1;
        return;
    }
    if (r < 0 || tnow > g_cv_deadline) {
        kill(g_cv_pid, SIGKILL);
        waitpid(g_cv_pid, NULL, 0);
        g_cv_pid = -1;
        g_cv_next_try = tnow + 3000;
        panel_log("cover timeout %s", g_cv_sid);
    }
#endif
}

static void cover_sync(PanelUI *ui, LanState *st)
{
    const char *sid = NULL;
    if (st->cur_id[0]) sid = st->cur_id;
    else if (ui->cur_song_idx >= 0 && ui->cur_song_idx < g_song_count) sid = g_songs[ui->cur_song_idx].id;
    if (!sid || !sid[0]) return;
    if (ui->cover_id[0] && strcmp(ui->cover_id, sid) == 0) return;
    if (g_cv_pid > 0) return;
    {
        uint64_t tnow = now_ms();
        if (tnow < g_cv_next_try) return;
    }
    load_cover(ui, sid);
}

/* ---------------- actions ---------------- */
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

/* ---------------- settings module (page 2, v4 grouped iOS-style) ---------------- */
#ifdef PANEL_HOST_PREVIEW
static int read_backlight(void) { return 25; }
static void write_backlight(int v) { (void)v; }
#else
static int read_backlight(void);
static void write_backlight(int v);
#endif

typedef struct {
    int loaded;
    int vol, bl;
    int nc_mode, asm_mode, gain, lowlat, dac_direct;
    int ca, fm, vpt, nc_in_dac, lineout;
    int nc_user_gain, nc_amb_gain, nc_base_l, nc_base_r, nc_hp_type;
    int cpu_max_freq, cpu_scene, perf_tune;
    int chg_guard, chg_limit, chg_dac_limit, stc_en, key_combo;
    int sysui_auto;      /* ui_mode == panel */
    int auto_bl;         /* 自动熄屏选项下标 0..4 -> 0/1/3/5/10 分钟（0=关闭） */
} PanelSettings;
static PanelSettings g_set;

/* 自动熄屏时长（分钟），选项：关闭 / 1 / 3 / 5 / 10，默认 5 分钟；存 /data/a40_feat/panel_autobl */
static const int g_autobl_mins[5] = {0, 1, 3, 5, 10};
static const char *g_autobl_names[5] = {"关闭", "1 分钟", "3 分钟", "5 分钟", "10 分钟"};

static const char *autobl_file(void)
{
    const char *e = getenv("A40_PANEL_AUTOBL_FILE");
    return (e && e[0]) ? e : "/data/a40_feat/panel_autobl";
}

static int autobl_read(void)
{
    char buf[32];
    if (read_file_line(autobl_file(), buf, sizeof(buf)) == 0) {
        int mins = atoi(buf);
        int i;
        for (i = 0; i < 5; i++) if (g_autobl_mins[i] == mins) return i;
    }
    return 3;   /* 默认 5 分钟 */
}

static void autobl_write(int idx)
{
    FILE *fp;
    if (idx < 0 || idx > 4) idx = 3;
    fp = fopen(autobl_file(), "w");
    if (!fp) { panel_log("autobl write failed (%s)", autobl_file()); return; }
    fprintf(fp, "%d\n", g_autobl_mins[idx]);
    fclose(fp);
    panel_log("autobl -> %d min", g_autobl_mins[idx]);
}

static const char *feat_path(void)
{
    if (file_exists("/contents/CFW/feat_settings.txt")) return "/contents/CFW/feat_settings.txt";
    return g_feat_file;
}

static int feat_get_int(const char *key, int def)
{
    FILE *fp = fopen(feat_path(), "r");
    char line[256];
    int v = def;
    size_t kl = strlen(key);
    if (!fp) return def;
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, key, kl) == 0 && line[kl] == '=') {
            v = atoi(line + kl + 1);
            break;
        }
    }
    fclose(fp);
    return v;
}

static int mix_get(int numid, int def)
{
#ifdef PANEL_HOST_PREVIEW
    (void)numid; return def;
#else
    int pfd[2];
    pid_t pid;
    char buf[32];
    int n, v = def, status;
    if (pipe(pfd) != 0) return def;
    pid = fork();
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) { dup2(fd, 0); if (fd > 2) close(fd); }
        dup2(pfd[1], 1); dup2(pfd[1], 2);
        close(pfd[0]); close(pfd[1]);
        {
            char id[16];
            snprintf(id, sizeof(id), "%d", numid);
            execl(g_mix_bin, "a40_mix", "get", id, (char *)NULL);
        }
        _exit(127);
    }
    close(pfd[1]);
    n = (int)read(pfd[0], buf, sizeof(buf) - 1);
    close(pfd[0]);
    waitpid(pid, &status, 0);
    if (n > 0) { buf[n] = 0; v = atoi(buf); }
    return v;
#endif
}

static void api_async(const char *qs)
{
#ifdef PANEL_HOST_PREVIEW
    (void)qs;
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
        setenv("QUERY_STRING", qs, 1);
        setenv("REQUEST_METHOD", "GET", 1);
        execl("/xbin/busybox", "sh", g_api_sh, (char *)NULL);
        _exit(127);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
    panel_log("api_async %s", qs);
#endif
}

enum {
    SI_VOL = 0, SI_GAIN, SI_LOWLAT, SI_DACDIR, SI_LINEOUT,
    SI_CA, SI_FM, SI_VPT,
    SI_NC, SI_ASM, SI_NCINDAC, SI_NCUG, SI_NCAG, SI_NCBL, SI_NCBR, SI_NCHP,
    SI_BPCT, SI_BVOLT, SI_BSTAT, SI_BSRC, SI_BEST, SI_BL, SI_CHGG, SI_CHGL, SI_CHGDL,
    SI_CPUMF, SI_CPUSC, SI_PERFT, SI_STC,
    SI_KEYC, SI_UIAUTO, SI_AUTOBL, SI_GONATIVE, SI_COUNT
};
typedef enum { SK_TOGGLE = 0, SK_ENUM, SK_SLIDER, SK_INFO, SK_ACTION } SetKind;
typedef struct {
    const char *group;
    const char *name;
    SetKind kind;
    int min, max, step;
} SetItem;

static const SetItem g_set_items[SI_COUNT] = {
    {"播放与音频", "音量",          SK_SLIDER, 1, 120, 1},
    {NULL,        "耳机增益",      SK_ENUM,   0, 1, 1},
    {NULL,        "低延迟 DAC",    SK_TOGGLE, 0, 1, 1},
    {NULL,        "DAC 直通",      SK_ENUM,   0, 3, 1},
    {NULL,        "线路输出",      SK_TOGGLE, 0, 1, 1},
    {"音效",      "CA 音效",       SK_TOGGLE, 0, 1, 1},
    {NULL,        "FM 音效",       SK_TOGGLE, 0, 1, 1},
    {NULL,        "VPT 音效",      SK_TOGGLE, 0, 1, 1},
    {"降噪与环境声", "降噪模式",   SK_ENUM,   0, 7, 1},
    {NULL,        "环境声等级",    SK_ENUM,   5, 7, 1},
    {NULL,        "NC 进 DAC",     SK_TOGGLE, 0, 1, 1},
    {NULL,        "用户降噪强度",  SK_SLIDER, 0, 30, 1},
    {NULL,        "环境声增益",    SK_SLIDER, 0, 30, 1},
    {NULL,        "降噪基准 L",    SK_SLIDER, 0, 50, 1},
    {NULL,        "降噪基准 R",    SK_SLIDER, 0, 50, 1},
    {NULL,        "耳机类型",      SK_ENUM,   0, 2, 1},
    {"电池与充电", "精确电量",     SK_INFO,   0, 0, 0},
    {NULL,        "电池电压",      SK_INFO,   0, 0, 0},
    {NULL,        "供电状态",      SK_INFO,   0, 0, 0},
    {NULL,        "电源连接",      SK_INFO,   0, 0, 0},
    {NULL,        "预估可用时间",  SK_INFO,   0, 0, 0},
    {NULL,        "背光亮度",      SK_SLIDER, 5, 255, 5},
    {NULL,        "充电保护",      SK_TOGGLE, 0, 1, 1},
    {NULL,        "充电上限",      SK_SLIDER, 50, 100, 5},
    {NULL,        "充电 DAC 上限", SK_SLIDER, 50, 100, 5},
    {"性能与调度", "CPU 最大频率", SK_ENUM,   0, 4, 1},
    {NULL,        "CPU 场景",      SK_ENUM,   0, 1, 1},
    {NULL,        "性能调优",      SK_TOGGLE, 0, 1, 1},
    {NULL,        "智能场景 STC",  SK_TOGGLE, 0, 1, 1},
    {"界面与按键", "侧键组合",     SK_TOGGLE, 0, 1, 1},
    {NULL,        "面板替代原生界面", SK_TOGGLE, 0, 1, 1},
    {NULL,        "自动熄屏",      SK_ENUM,   0, 4, 1},
    {NULL,        "切回索尼原生界面", SK_ACTION, 0, 0, 0},
};

static void load_settings(void)
{
    char m[16];
    g_set.vol = read_vol();
    g_set.bl = read_backlight();
    if (g_set.bl < 1) g_set.bl = 25;
    g_set.ca = feat_get_int("CA", 1);
    g_set.fm = feat_get_int("FM", 0);
    g_set.vpt = feat_get_int("VPT", 0);
    g_set.nc_in_dac = feat_get_int("NC_IN_DAC", 1);
    g_set.lineout = feat_get_int("LINEOUT", 0);
    g_set.asm_mode = feat_get_int("ASM_MODE", 5);
    g_set.nc_user_gain = feat_get_int("NC_USER_GAIN", 30);
    g_set.nc_amb_gain = feat_get_int("NC_AMB_GAIN", 30);
    g_set.nc_base_l = feat_get_int("NC_BASE_L", 25);
    g_set.nc_base_r = feat_get_int("NC_BASE_R", 25);
    g_set.nc_hp_type = feat_get_int("NC_HP_TYPE", 2);
    g_set.cpu_max_freq = feat_get_int("CPU_MAX_FREQ", 1300000);
    g_set.cpu_scene = feat_get_int("CPU_SCENE", 0);
    g_set.perf_tune = feat_get_int("PERF_TUNE", 1);
    g_set.chg_guard = feat_get_int("CHG_GUARD", 1);
    g_set.chg_limit = feat_get_int("CHG_LIMIT", 85);
    g_set.chg_dac_limit = feat_get_int("CHG_DAC_LIMIT", 75);
    g_set.stc_en = feat_get_int("STC_EN", 0);
    g_set.key_combo = feat_get_int("KEY_COMBO", 1);
    g_set.dac_direct = feat_get_int("DAC_DIRECT", 0);
    g_set.lowlat = feat_get_int("DAC_LOWLAT", 0);
    g_set.nc_mode = mix_get(1, 0);
    g_set.gain = mix_get(28, 0);
    g_set.lowlat = mix_get(40, g_set.lowlat);
    g_set.nc_base_l = mix_get(4, g_set.nc_base_l);
    g_set.nc_base_r = mix_get(5, g_set.nc_base_r);
    g_set.nc_hp_type = mix_get(31, g_set.nc_hp_type);
    if (g_set.nc_hp_type < 0 || g_set.nc_hp_type > 2) g_set.nc_hp_type = 2;
    ui_mode_read(m, sizeof(m));
    g_set.sysui_auto = (strcmp(m, "panel") == 0);
    g_set.auto_bl = autobl_read();
    read_battery(&g_bat);
    battery_update_est(&g_bat);
    g_set.loaded = 1;
    panel_log("settings loaded: vol=%d bl=%d nc=%d asm=%d gain=%d lowlat=%d dacdir=%d ca=%d fm=%d vpt=%d cpu=%d ui_auto=%d autobl=%d",
              g_set.vol, g_set.bl, g_set.nc_mode, g_set.asm_mode, g_set.gain, g_set.lowlat,
              g_set.dac_direct, g_set.ca, g_set.fm, g_set.vpt, g_set.cpu_max_freq, g_set.sysui_auto, g_set.auto_bl);
}

static const int g_cpu_freqs[5] = {598000, 747500, 1040000, 1196000, 1300000};

static int cpu_freq_idx(int f)
{
    int i;
    for (i = 0; i < 5; i++) if (g_cpu_freqs[i] == f) return i;
    return 4;
}

static int set_row_h(int id)
{
    return g_set_items[id].kind == SK_SLIDER ? SET_SLIDER_ROW_H : SET_ROW_BASE;
}

static int set_get_val(int id)
{
    switch (id) {
        case SI_VOL: return g_set.vol;
        case SI_BL: return g_set.bl;
        case SI_NC: return g_set.nc_mode;
        case SI_ASM: return g_set.asm_mode;
        case SI_GAIN: return g_set.gain;
        case SI_LOWLAT: return g_set.lowlat;
        case SI_DACDIR: return g_set.dac_direct;
        case SI_CA: return g_set.ca;
        case SI_FM: return g_set.fm;
        case SI_VPT: return g_set.vpt;
        case SI_NCINDAC: return g_set.nc_in_dac;
        case SI_LINEOUT: return g_set.lineout;
        case SI_NCUG: return g_set.nc_user_gain;
        case SI_NCAG: return g_set.nc_amb_gain;
        case SI_NCBL: return g_set.nc_base_l;
        case SI_NCBR: return g_set.nc_base_r;
        case SI_NCHP: return g_set.nc_hp_type;
        case SI_CPUMF: return cpu_freq_idx(g_set.cpu_max_freq);
        case SI_CPUSC: return g_set.cpu_scene;
        case SI_PERFT: return g_set.perf_tune;
        case SI_CHGG: return g_set.chg_guard;
        case SI_CHGL: return g_set.chg_limit;
        case SI_CHGDL: return g_set.chg_dac_limit;
        case SI_STC: return g_set.stc_en;
        case SI_KEYC: return g_set.key_combo;
        case SI_UIAUTO: return g_set.sysui_auto;
        case SI_AUTOBL: return g_set.auto_bl;
    }
    return 0;
}

static void set_value_text(int id, char *out, size_t n)
{
    int v = set_get_val(id);
    switch (id) {
        case SI_VOL: snprintf(out, n, "%d", v); break;
        case SI_BL: snprintf(out, n, "%d%%", v * 100 / 255); break;
        case SI_NC: {
            static const char *nc_names[8] = {"关闭", "飞机", "电车", "办公室", "AI降噪", "环境音1", "环境音2", "环境音3"};
            snprintf(out, n, "%s", (v >= 0 && v <= 7) ? nc_names[v] : "?");
            break;
        }
        case SI_ASM: snprintf(out, n, "环境音%d", v - 4); break;
        case SI_GAIN: snprintf(out, n, "%s", v ? "高增益" : "标准"); break;
        case SI_DACDIR:
            if (v == 0) snprintf(out, n, "关");
            else snprintf(out, n, "模式%d", v);
            break;
        case SI_CPUMF: snprintf(out, n, "%dMHz", g_cpu_freqs[v] / 1000); break;
        case SI_CPUSC: snprintf(out, n, "%s", v ? "性能" : "均衡"); break;
        case SI_NCUG: case SI_NCAG: case SI_NCBL: case SI_NCBR: snprintf(out, n, "%d", v); break;
        case SI_NCHP: {
            static const char *hp_names[3] = {"NW750N", "NC31", "NW500N"};
            snprintf(out, n, "%s", (v >= 0 && v <= 2) ? hp_names[v] : "?");
            break;
        }
        case SI_CHGL: case SI_CHGDL: snprintf(out, n, "%d%%", v); break;
        case SI_BPCT:
            if (g_bat.valid) snprintf(out, n, "%d%%", g_bat.cap);
            else snprintf(out, n, "--");
            break;
        case SI_BVOLT: battery_voltage_text(out, n); break;
        case SI_BSTAT: snprintf(out, n, "%s", battery_status_cn()); break;
        case SI_BSRC: battery_source_cn(out, n); break;
        case SI_BEST: battery_est_text(out, n); break;
        case SI_AUTOBL: snprintf(out, n, "%s", (v >= 0 && v <= 4) ? g_autobl_names[v] : "?"); break;
        case SI_GONATIVE: snprintf(out, n, "退出面板"); break;
        default: snprintf(out, n, "%s", v ? "开" : "关"); break;
    }
}

static int set_clamp(const SetItem *it, int v)
{
    if (v < it->min) v = it->min;
    if (v > it->max) v = it->max;
    if (it->step > 1) {
        v = it->min + ((v - it->min + it->step / 2) / it->step) * it->step;
        if (v > it->max) v = it->max;
    }
    return v;
}

static void set_local(PanelUI *ui, LanState *st, int id, int v)
{
    const SetItem *it = &g_set_items[id];
    v = set_clamp(it, v);
    switch (id) {
        case SI_VOL: g_set.vol = v; st->vol = v; break;
        case SI_BL: g_set.bl = v; write_backlight(v); break;
        case SI_NCUG: g_set.nc_user_gain = v; break;
        case SI_NCAG: g_set.nc_amb_gain = v; break;
        case SI_NCBL: g_set.nc_base_l = v; break;
        case SI_NCBR: g_set.nc_base_r = v; break;
        case SI_CHGL: g_set.chg_limit = v; break;
        case SI_CHGDL: g_set.chg_dac_limit = v; break;
        default: break;
    }
}

static void set_apply(PanelUI *ui, LanState *st, int id, int v)
{
    char qs[256];
    const SetItem *it = &g_set_items[id];
    v = set_clamp(it, v);
    switch (id) {
        case SI_VOL:
            g_set.vol = v;
            snprintf(qs, sizeof(qs), "val=%d", v);
            lan_action("lan_volume", qs);
            st->vol = v;
            ui->last_action = now_ms();
            break;
        case SI_BL: g_set.bl = v; write_backlight(v); break;
        case SI_NC:
            g_set.nc_mode = v;
            if (v >= 5) g_set.asm_mode = v;
            snprintf(qs, sizeof(qs), "cmd=live_control&act=nc_mode&val=%d", v);
            api_async(qs);
            break;
        case SI_ASM:
            g_set.asm_mode = v;
            snprintf(qs, sizeof(qs), "cmd=live_control&act=asm_mode&val=%d&apply=1", v);
            api_async(qs);
            break;
        case SI_GAIN:
            g_set.gain = v;
            snprintf(qs, sizeof(qs), "cmd=live_control&act=gain&val=%d", v);
            api_async(qs);
            break;
        case SI_LOWLAT:
            g_set.lowlat = v;
            snprintf(qs, sizeof(qs), "cmd=live_control&act=lowlat&val=%d", v);
            api_async(qs);
            break;
        case SI_DACDIR:
            g_set.dac_direct = v;
            snprintf(qs, sizeof(qs), "cmd=live_control&act=dac_direct&val=%d", v);
            api_async(qs);
            break;
        case SI_CA: g_set.ca = v; snprintf(qs, sizeof(qs), "cmd=live_control&act=set_kv&key=CA&val=%d", v); api_async(qs); break;
        case SI_FM: g_set.fm = v; snprintf(qs, sizeof(qs), "cmd=live_control&act=set_kv&key=FM&val=%d", v); api_async(qs); break;
        case SI_VPT: g_set.vpt = v; snprintf(qs, sizeof(qs), "cmd=live_control&act=set_kv&key=VPT&val=%d", v); api_async(qs); break;
        case SI_NCINDAC: g_set.nc_in_dac = v; snprintf(qs, sizeof(qs), "cmd=live_control&act=set_kv&key=NC_IN_DAC&val=%d", v); api_async(qs); break;
        case SI_LINEOUT: g_set.lineout = v; snprintf(qs, sizeof(qs), "cmd=live_control&act=set_kv&key=LINEOUT&val=%d", v); api_async(qs); break;
        case SI_NCUG:
            g_set.nc_user_gain = v;
            snprintf(qs, sizeof(qs), "cmd=live_control&act=nc_expert&user_gain=%d&save=1", v);
            api_async(qs);
            break;
        case SI_NCAG:
            g_set.nc_amb_gain = v;
            snprintf(qs, sizeof(qs), "cmd=live_control&act=nc_expert&amb_gain=%d&save=1", v);
            api_async(qs);
            break;
        case SI_NCBL:
            g_set.nc_base_l = v;
            snprintf(qs, sizeof(qs), "cmd=live_control&act=nc_expert&base_l=%d&save=1", v);
            api_async(qs);
            break;
        case SI_NCBR:
            g_set.nc_base_r = v;
            snprintf(qs, sizeof(qs), "cmd=live_control&act=nc_expert&base_r=%d&save=1", v);
            api_async(qs);
            break;
        case SI_NCHP:
            g_set.nc_hp_type = v;
            snprintf(qs, sizeof(qs), "cmd=live_control&act=nc_expert&hp_type=%d&save=1", v);
            api_async(qs);
            break;
        case SI_CPUMF:
            g_set.cpu_max_freq = g_cpu_freqs[v];
            snprintf(qs, sizeof(qs), "cmd=live_control&act=cpu_policy&max_freq=%d&scene=%d&sleep_max=%d",
                     g_set.cpu_max_freq, g_set.cpu_scene, feat_get_int("CPU_SLEEP_MAX", 1300000));
            api_async(qs);
            break;
        case SI_CPUSC:
            g_set.cpu_scene = v;
            snprintf(qs, sizeof(qs), "cmd=live_control&act=cpu_policy&max_freq=%d&scene=%d&sleep_max=%d",
                     g_set.cpu_max_freq, v, feat_get_int("CPU_SLEEP_MAX", 1300000));
            api_async(qs);
            break;
        case SI_PERFT: g_set.perf_tune = v; snprintf(qs, sizeof(qs), "cmd=live_control&act=set_kv&key=PERF_TUNE&val=%d", v); api_async(qs); break;
        case SI_CHGG: g_set.chg_guard = v; snprintf(qs, sizeof(qs), "cmd=live_control&act=set_kv&key=CHG_GUARD&val=%d", v); api_async(qs); break;
        case SI_CHGL: g_set.chg_limit = v; snprintf(qs, sizeof(qs), "cmd=live_control&act=set_kv&key=CHG_LIMIT&val=%d", v); api_async(qs); break;
        case SI_CHGDL: g_set.chg_dac_limit = v; snprintf(qs, sizeof(qs), "cmd=live_control&act=set_kv&key=CHG_DAC_LIMIT&val=%d", v); api_async(qs); break;
        case SI_STC: g_set.stc_en = v; snprintf(qs, sizeof(qs), "cmd=live_control&act=stc_toggle&val=%d", v); api_async(qs); break;
        case SI_KEYC: g_set.key_combo = v; snprintf(qs, sizeof(qs), "cmd=live_control&act=set_kv&key=KEY_COMBO&val=%d", v); api_async(qs); break;
        case SI_UIAUTO:
            g_set.sysui_auto = v;
            ui_mode_write(v ? "panel" : "native");
            show_toast(ui, C_GREEN, v ? "面板将作为开机主界面" : "退出后将回到索尼原生界面");
            break;
        case SI_AUTOBL:
            g_set.auto_bl = v;
            autobl_write(v);
            break;
        case SI_GONATIVE:
            g_set.sysui_auto = 0;
            g_user_wants_native = 1;
            ui_mode_write("native");
            panel_log("switch to native UI requested");
            show_toast(ui, C_CYAN, "正在切回索尼原生界面…");
            ui->running = 0;
            break;
        default: break;
    }
    panel_log("set id=%d -> %d", id, v);
}

/* 设置内容坐标布局：g_set_y[id] 为该行在内容坐标系中的 y，g_set_grp_y[id] 为分组头 y（仅 group 非空有效） */
static int g_set_y[SI_COUNT];
static int g_set_grp_y[SI_COUNT];
static int g_set_total = 0;
static int g_set_card_top[SI_COUNT];   /* 分组卡片顶部（内容坐标） */
static int g_set_card_bot[SI_COUNT];   /* 分组卡片底部（内容坐标） */

static int set_row_gap_after(int id)
{
    /* 同一分组内下一项紧挨着（分组卡片一体），下一项属于新分组时留卡片间距 */
    int is_last = (id + 1 >= SI_COUNT) || (g_set_items[id + 1].group != NULL);
    return is_last ? 22 : 0;
}

static void settings_layout(void)
{
    int i, y = 12, cur_card_top = -1;
    for (i = 0; i < SI_COUNT; i++) {
        if (g_set_items[i].group) {
            g_set_grp_y[i] = y;
            y += SET_GRP_H;
            cur_card_top = y;
        }
        g_set_card_top[i] = cur_card_top;
        g_set_y[i] = y;
        y += set_row_h(i) + set_row_gap_after(i);
        g_set_card_bot[i] = (i + 1 < SI_COUNT && !g_set_items[i + 1].group) ? y : (y - set_row_gap_after(i));
    }
    g_set_total = y;
}

static int set_max_scroll(void)
{
    settings_layout();
    int m = g_set_total - (SET_VIEW_BOT - SET_VIEW_TOP);
    return m < 0 ? 0 : m;
}

/* 屏幕 y（设置页可视区内）对应的设置项 id，找不到返回 -1 */
static int settings_row_at(PanelUI *ui, int y_screen)
{
    int i;
    settings_layout();
    if (y_screen < SET_VIEW_TOP || y_screen >= SET_VIEW_BOT) return -1;
    for (i = 0; i < SI_COUNT; i++) {
        int ry = SET_VIEW_TOP + g_set_y[i] - ui->set_scroll_y;
        if (y_screen >= ry && y_screen < ry + set_row_h(i)) return i;
    }
    return -1;
}

/* 滑块值轨道坐标（与 render_settings 保持一致） */
#define SET_SLIDER_X0 32
#define SET_SLIDER_X1 448
#define SET_SLIDER_W  (SET_SLIDER_X1 - SET_SLIDER_X0)

static int settings_slider_val(int id, int x)
{
    const SetItem *it = &g_set_items[id];
    int v = it->min + (x - SET_SLIDER_X0) * (it->max - it->min) / SET_SLIDER_W;
    return set_clamp(it, v);
}

/* ================= layout rects & rendering (v4 fresh design) ================= */
static int g_hold_flag = 0;   /* 由 run_panel 同步的 HOLD 开关状态（状态栏图标提示） */

/* 底部导航：index 0..3 -> 页号 0(播放) 3(曲库) 1(照片) 2(设置) */
static const int g_nav_pages[4] = {0, 3, 1, 2};
static const char *g_nav_names[4] = {"播放", "曲库", "照片", "设置"};
static const int g_nav_icons[4] = {ICON_PLAY, ICON_LIBRARY, ICON_PHOTO, ICON_GEAR};

static Rect nav_rect(int i) { Rect r = {i * 120, NAV_Y, 120, NAV_H}; return r; }

/* player controls */
static Rect R_seek_hit(void)  { Rect r = {16, 432, 448, 48}; return r; }
static Rect R_prevbtn(void)   { Rect r = {46, 522, 116, 116}; return r; }
static Rect R_playbtn(void)   { Rect r = {172, 512, 136, 136}; return r; }
static Rect R_nextbtn(void)   { Rect r = {318, 522, 116, 116}; return r; }
#define VOL_TRACK_X0  76
#define VOL_TRACK_W   300
static Rect R_vol_hit(void)   { Rect r = {64, 650, 334, 62}; return r; }

/* library header */
static Rect R_lib_back(void)  { Rect r = {16, 52, 76, 46}; return r; }
static Rect R_lib_seg_dir(void) { Rect r = {300, 54, 80, 44}; return r; }
static Rect R_lib_seg_all(void) { Rect r = {384, 54, 80, 44}; return r; }

/* photo page: 状态栏 44 | 照片视口 480x528 (44..572) | 信息行 574..608 | 两行按钮 44px (612..656 / 662..706) | 底部导航 716 */
#define PHOTO_VIEW_Y0   STATUS_H                       /* 44 */
#define PHOTO_VIEW_H    528
#define PHOTO_VIEW_Y1   (PHOTO_VIEW_Y0 + PHOTO_VIEW_H) /* 572 */
#define PHOTO_INFO_Y    574
#define PHOTO_BTN_Y1    612
#define PHOTO_BTN_Y2    662
#define PHOTO_BTN_H     44
static Rect R_p_prev(void)   { Rect r = {14,  PHOTO_BTN_Y1, 144, PHOTO_BTN_H}; return r; }
static Rect R_p_slide(void)  { Rect r = {168, PHOTO_BTN_Y1, 144, PHOTO_BTN_H}; return r; }
static Rect R_p_next(void)   { Rect r = {322, PHOTO_BTN_Y1, 144, PHOTO_BTN_H}; return r; }
static Rect R_p_rot(void)    { Rect r = {14,  PHOTO_BTN_Y2, 144, PHOTO_BTN_H}; return r; }
static Rect R_p_zoomin(void) { Rect r = {168, PHOTO_BTN_Y2, 144, PHOTO_BTN_H}; return r; }
static Rect R_p_zoomout(void){ Rect r = {322, PHOTO_BTN_Y2, 144, PHOTO_BTN_H}; return r; }

static Rect R_set_reload(void) { Rect r = {368, 48, 96, 44}; return r; }

static int pt_in_rect(int x, int y, Rect r)
{
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static void fmt_time(char *out, size_t n, int sec)
{
    if (sec < 0) sec = 0;
    snprintf(out, n, "%d:%02d", sec / 60, sec % 60);
}

static int list_entry_count_plain(PanelUI *ui) { return g_dir_count + g_bsong_count; }

static int lib_max_scroll(PanelUI *ui)
{
    int m = list_entry_count_plain(ui) * LIB_ROW_H - (LIB_BOT - LIB_TOP);
    return m < 0 ? 0 : m;
}

/* ---------------- status bar & bottom nav ---------------- */
static void draw_status_bar(uint32_t *buf, PanelUI *ui)
{
    (void)ui;
    draw_rect(buf, 0, 0, PANEL_W, STATUS_H, C_BG);
    /* WiFi signal bars */
    {
        uint32_t wc = g_net_wifi ? C_GREEN : C_RED;
        draw_rect(buf, 16, 24, 4, 7, wc);
        draw_rect(buf, 22, 20, 4, 11, wc);
        draw_rect(buf, 28, 16, 4, 15, wc);
    }
    if (g_net_wifi && g_net_ip[0]) draw_text(buf, 40, 8, &g_font_reg, C_WHITE, g_net_ip, 238);
    else draw_text(buf, 40, 8, &g_font_reg, C_RED, "WiFi未连接", 238);

    /* bridge dot + label */
    {
        uint32_t bc = g_net_bridge > 0 ? C_GREEN : (g_net_bridge < 0 ? C_RED : C_MUTED);
        const char *bt = g_net_bridge > 0 ? "桥在线" : (g_net_bridge < 0 ? "桥离线" : "检测中");
        draw_circle(buf, 252, 22, 5, bc, 0, STATUS_H);
        draw_text(buf, 264, 8, &g_font_reg, C_MUTED, bt, 350);
    }

    /* exact battery on the right: icon + "24%" */
    if (g_bat.valid) {
        char t[16];
        int tw, ix;
        snprintf(t, sizeof(t), "%d%%", g_bat.cap);
        tw = measure_text(&g_font_reg, t);
        draw_text(buf, 456 - tw, 8, &g_font_reg, C_WHITE, t, 456);
        ix = 456 - tw - 8 - 34;   /* icon body 30 + nub 4 */
        if (ix > 360) {
            uint32_t ec = (g_bat.usb_online || g_bat.dc_online) ? C_GREEN : C_WHITE;
            uint32_t fc = (g_bat.usb_online || g_bat.dc_online) ? C_GREEN : C_RED;
            /* battery outline via 4 thin rects + nub */
            draw_rect(buf, ix, 13, 30, 2, ec);
            draw_rect(buf, ix, 31, 30, 2, ec);
            draw_rect(buf, ix, 13, 2, 20, ec);
            draw_rect(buf, ix + 28, 13, 2, 20, ec);
            draw_rect(buf, ix + 30, 18, 4, 10, ec);
            {
                int fw = (26 * g_bat.cap) / 100;
                if (fw > 0) draw_rect(buf, ix + 2, 15, fw, 16, fc);
            }
        }
    }
    draw_rect(buf, 0, STATUS_H - 1, PANEL_W, 1, C_LINE);
}

static void draw_nav(uint32_t *buf, PanelUI *ui)
{
    int i;
    draw_rect(buf, 0, NAV_Y, PANEL_W, NAV_H, C_CARD);
    draw_rect(buf, 0, NAV_Y, PANEL_W, 1, C_LINE);
    for (i = 0; i < 4; i++) {
        int active = (ui->page == g_nav_pages[i]);
        uint32_t col = active ? C_RED : C_MUTED;
        Rect nr = nav_rect(i);
        int cx = nr.x + nr.w / 2;
        if (active) fill_round_rect(buf, cx - 18, NAV_Y + 6, 36, 4, 2, C_RED, NAV_Y, PANEL_H);
        draw_icon(buf, g_nav_icons[i], cx, NAV_Y + 32, 24, col, NAV_Y, PANEL_H);
        {
            Rect lr = {nr.x, NAV_Y + 50, nr.w, 32};
            draw_text_centered_ink(buf, lr, &g_font_reg, col, g_nav_names[i], NAV_Y, PANEL_H);
        }
    }
}

/* ---------------- progress widgets (shared by full & partial render) ---------------- */
static void draw_progress_widgets(uint32_t *buf, PanelUI *ui, LanState *st)
{
    const int px = 32, pw = 416;
    const int py = 452, ph = 8;
    int dur = st->dur > 0 ? st->dur : 0;
    long long pos_ms = 0;
    int w = 0;
    char tbuf[64], dbuf[64], t2[32];

    if (ui->seek_drag) pos_ms = (long long)ui->seek_preview * 1000;
    else if (dur > 0) {
        pos_ms = (long long)st->pos * 1000 + (long long)(now_ms() % 1000);
        if (pos_ms > (long long)dur * 1000) pos_ms = (long long)dur * 1000;
    }
    fill_round_rect(buf, px, py, pw, ph, 4, C_CARD_HI, 430, 512);
    if (dur > 0) {
        w = (int)(pos_ms * pw / ((long long)dur * 1000));
        if (w < 0) w = 0;
        if (w > pw) w = pw;
        if (w > 0) fill_round_rect(buf, px, py, w < 8 ? 8 : w, ph, 4, C_RED, 430, 512);
    }
    {
        int kx = px + w;
        draw_circle(buf, kx, py + ph / 2, ui->seek_drag ? 14 : 12, C_WHITE, 430, 512);
    }
    fmt_time(tbuf, sizeof(tbuf), ui->seek_drag ? ui->seek_preview : (int)(pos_ms / 1000));
    fmt_time(t2, sizeof(t2), st->dur);
    snprintf(dbuf, sizeof(dbuf), "%s", tbuf);
    draw_text(buf, px, 478, &g_font_reg, C_MUTED, dbuf, px + 110);
    {
        int tw = measure_text(&g_font_reg, t2);
        draw_text(buf, px + pw - tw, 478, &g_font_reg, C_MUTED, t2, px + pw);
    }
    {
        const char *lab = "";
        uint32_t lc = C_MUTED;
        if (ui->seek_drag) { lab = "松开跳转"; lc = C_RED; }
        else if (strcmp(st->state, "playing") == 0) { lab = "播放中"; lc = C_RED; }
        else if (strcmp(st->state, "paused") == 0) { lab = "已暂停"; lc = C_CYAN; }
        else if (strcmp(st->state, "ended") == 0) { lab = "已播完"; lc = C_MUTED; }
        else { lab = "未播放"; lc = C_MUTED; }
        {
            int tw = measure_text(&g_font_reg, lab);
            draw_text(buf, 240 - tw / 2, 478, &g_font_reg, lc, lab, 240 + tw);
        }
    }
}

/* ---------------- page 0: 正在播放 ---------------- */
static void draw_cover_art(uint32_t *buf)
{
    /* cover box: card {104,58,272,272}; inner art 240x240 at (120,74) */
    const int cx0 = 120, cy0 = 74, S = COVER_SIZE;   /* COVER_SIZE = 240 */
    fill_round_rect(buf, 104, 58, 272, 272, 20, C_CARD, 0, NAV_Y);
    if (g_cover_loaded) {
        int yy, xx;
        for (yy = 0; yy < S; yy++) {
            uint32_t *dst = buf + (size_t)(cy0 + yy) * PANEL_W + cx0;
            const uint8_t *src = (const uint8_t *)(g_cover_buf + yy * S);
            for (xx = 0; xx < S; xx++)
                dst[xx] = ((uint32_t)src[xx * 4] << 16) | ((uint32_t)src[xx * 4 + 1] << 8) | src[xx * 4 + 2];
        }
    } else {
        draw_icon(buf, ICON_PLAY, cx0 + S / 2, cy0 + S / 2, 72, C_MUTED, cy0, cy0 + S);
        draw_center_text(buf, cx0 + S / 2, cy0 + S / 2 + 34, 220, &g_font_reg, C_MUTED, "无封面");
    }
}

static void render_player(uint32_t *buf, PanelUI *ui, LanState *st)
{
    int playing = (strcmp(st->state, "playing") == 0);
    int pressed_play, pressed_prev, pressed_next;
    draw_cover_art(buf);
    if (st->cur_title[0]) {
        draw_center_text(buf, 240, 340, 440, &g_font_bold, C_WHITE, st->cur_title);
        draw_center_text(buf, 240, 382, 420, &g_font_reg, C_MUTED, st->cur_artist[0] ? st->cur_artist : "未知歌手");
    } else {
        draw_center_text(buf, 240, 340, 440, &g_font_bold, C_MUTED, "尚未选择歌曲");
        draw_center_text(buf, 240, 382, 420, &g_font_reg, C_MUTED, "点底部「曲库」挑选音乐");
    }
    draw_progress_widgets(buf, ui, st);

    pressed_prev = (g_press_x >= 0 && pt_in_circle(g_press_x, g_press_y, 104, 580, 56));
    pressed_next = (g_press_x >= 0 && pt_in_circle(g_press_x, g_press_y, 376, 580, 56));
    pressed_play = (g_press_x >= 0 && pt_in_circle(g_press_x, g_press_y, 240, 580, 70));
    (void)pressed_prev; (void)pressed_next; (void)pressed_play;

    /* prev / play-pause / next circles */
    draw_circle(buf, 104, 580, 46, C_CARD, 500, 660);
    draw_ring(buf, 104, 580, 46, 44, C_LINE);
    draw_icon(buf, ICON_PREV, 104, 580, 40, C_WHITE, 500, 660);
    draw_circle(buf, 376, 580, 46, C_CARD, 500, 660);
    draw_ring(buf, 376, 580, 46, 44, C_LINE);
    draw_icon(buf, ICON_NEXT, 376, 580, 40, C_WHITE, 500, 660);

    draw_circle(buf, 240, 580, 60, playing ? C_RED : C_CARD_HI, 500, 660);
    if (playing) draw_icon(buf, ICON_PAUSE, 240, 580, 42, C_WHITE, 500, 660);
    else draw_icon(buf, ICON_PLAY, 240, 580, 42, C_RED, 500, 660);

    /* volume slider row */
    {
        int vv = st->vol > 0 ? st->vol : read_vol();
        int w = (vv - 1) * VOL_TRACK_W / 119;
        char vb[16];
        draw_icon(buf, ICON_SPEAKER, 44, 682, 24, C_MUTED, 650, 712);
        fill_round_rect(buf, VOL_TRACK_X0, 679, VOL_TRACK_W, 6, 3, C_CARD_HI, 650, 712);
        if (w > 0) fill_round_rect(buf, VOL_TRACK_X0, 679, w < 6 ? 6 : w, 6, 3, C_WHITE, 650, 712);
        draw_circle(buf, VOL_TRACK_X0 + w, 682, 10, C_WHITE, 650, 712);
        snprintf(vb, sizeof(vb), "%d", vv);
        {
            int tw = measure_text(&g_font_reg, vb);
            draw_text(buf, 456 - tw, 667, &g_font_reg, C_WHITE, vb, 456);
        }
    }
}

/* ---------------- page 3: 曲库 ---------------- */
static void render_library(uint32_t *buf, PanelUI *ui, LanState *st)
{
    int i, n = list_entry_count_plain(ui);
    int maxs = lib_max_scroll(ui);
    int has_up = browse_has_up(ui);
    const char *title = ui->browse_name[0] ? ui->browse_name : "曲库";

    if (ui->scroll_y < 0) ui->scroll_y = 0;
    if (ui->scroll_y > maxs) ui->scroll_y = maxs;

    if (has_up) {
        Rect br = R_lib_back();
        draw_soft_btn(buf, br, "返回", 0, 44, LIB_TOP);
    }
    draw_text_ellipsis(buf, has_up ? 104 : 24, 58, &g_font_bold, C_WHITE, title, 290);
    /* segmented control: 目录 / 全部 */
    {
        int all_mode = (strcmp(ui->browse_path, "__all__") == 0);
        fill_round_rect(buf, 300, 54, 164, 44, 12, C_CARD, 44, LIB_TOP);
        fill_round_rect(buf, 302, 56, 78, 40, 10, all_mode ? C_CARD : C_CARD_HI, 44, LIB_TOP);
        fill_round_rect(buf, 382, 56, 80, 40, 10, all_mode ? C_RED : C_CARD, 44, LIB_TOP);
        draw_text_centered_ink(buf, (Rect){302, 56, 78, 40}, &g_font_reg, all_mode ? C_MUTED : C_WHITE, "目录", 44, LIB_TOP);
        draw_text_centered_ink(buf, (Rect){382, 56, 80, 40}, &g_font_reg, all_mode ? C_WHITE : C_MUTED, "全部", 44, LIB_TOP);
    }
    if (ui->browse_loading) draw_rect(buf, 0, LIB_TOP - 3, PANEL_W, 3, C_RED);
    draw_rect(buf, 0, LIB_TOP - 1, PANEL_W, 1, C_LINE);

    /* rows */
    for (i = 0; i < n; i++) {
        int ry = LIB_TOP + i * LIB_ROW_H - ui->scroll_y;
        if (ry + LIB_ROW_H <= LIB_TOP || ry >= LIB_BOT) continue;
        if (i < g_dir_count) {
            char cb[32];
            int cw, maxname;
            fill_round_rect(buf, 24, ry + 22, 34, 28, 5, C_CARD_HI, LIB_TOP, LIB_BOT);
            draw_icon(buf, ICON_FOLDER, 41, ry + 36, 22, C_MUTED, LIB_TOP, LIB_BOT);
            snprintf(cb, sizeof(cb), "%d 首", g_dirs[i].count);
            cw = measure_text(&g_font_reg, cb);
            draw_text_clip(buf, 432 - cw, ry + 26, &g_font_reg, C_MUTED, cb, 432, LIB_TOP, LIB_BOT);
            maxname = 432 - cw - 16;
            draw_text_ellipsis_clip(buf, 72, ry + 24, &g_font_bold, C_WHITE, g_dirs[i].name,
                                    maxname, LIB_TOP, LIB_BOT);
            draw_chevron_right_clip(buf, 452, ry + 42, C_MUTED, LIB_TOP, LIB_BOT);
        } else {
            int si = i - g_dir_count;
            int is_cur = (st->cur_id[0] && strcmp(g_bsongs[si].id, st->cur_id) == 0);
            char db[16];
            int dw, maxtitle;
            if (is_cur) {
                draw_rect_clip_y(buf, 0, ry, 5, LIB_ROW_H, C_RED, LIB_TOP, LIB_BOT);
                draw_rect_clip_y(buf, 5, ry, PANEL_W - 5, LIB_ROW_H, C_CARD, LIB_TOP, LIB_BOT);
            }
            fmt_time(db, sizeof(db), g_bsongs[si].dur);
            dw = measure_text(&g_font_reg, db);
            draw_text_clip(buf, 456 - dw, ry + 8, &g_font_reg, is_cur ? C_RED : C_MUTED, db, 456, LIB_TOP, LIB_BOT);
            maxtitle = 456 - dw - 16;
            draw_text_ellipsis_clip(buf, 24, ry + 6, &g_font_bold, is_cur ? C_RED : C_WHITE,
                                    g_bsongs[si].title, maxtitle, LIB_TOP, LIB_BOT);
            draw_text_ellipsis_clip(buf, 24, ry + 44, &g_font_reg, C_MUTED,
                                    g_bsongs[si].artist[0] ? g_bsongs[si].artist : "", 440, LIB_TOP, LIB_BOT);
        }
        /* hairline separator */
        draw_rect_clip_y(buf, 24, ry + LIB_ROW_H - 1, PANEL_W - 24, 1, C_LINE, LIB_TOP, LIB_BOT);
    }
    if (n == 0) {
        draw_center_text(buf, 240, 330, 400, &g_font_reg, C_MUTED,
                         ui->browse_loading ? "正在加载曲库…"
                                            : (ui->songs_loaded ? "这个目录没有内容" : "正在获取歌曲…"));
        if (ui->browse_path[0] && !ui->browse_loading)
            draw_center_text(buf, 240, 376, 400, &g_font_reg, C_MUTED, "点左上角「返回」回到上级");
    }
    if (maxs > 0) {
        int track = LIB_BOT - LIB_TOP;
        int th = track * track / (n * LIB_ROW_H);
        int ty;
        if (th < 36) th = 36;
        ty = LIB_TOP + (track - th) * ui->scroll_y / maxs;
        draw_rect(buf, PANEL_W - 4, ty, 3, th, C_MUTED);
    }
}

/* ---------------- page 1: 照片 ---------------- */
static void draw_text_right(uint32_t *buf, int x_right, int y, const A40Font *font, uint32_t col, const char *s)
{
    int tw = measure_text(font, s);
    draw_text(buf, x_right - tw, y, font, col, s, x_right + 2);
}

static void render_photos(uint32_t *buf, PanelUI *ui, LanState *st)
{
    int y;
    (void)st;
    /* 整页深色底；照片视口（44..572）纯黑 letterbox，与桥按 480x528 输出的帧一致 */
    draw_rect(buf, 0, 0, PANEL_W, PANEL_H, C_BG);
    for (y = PHOTO_VIEW_Y0; y < PHOTO_VIEW_Y1; y++) {
        uint32_t *row = buf + (size_t)y * PANEL_W;
        int x;
        for (x = 0; x < PANEL_W; x++) row[x] = 0x00000000u;
    }
    if (g_frame_loaded) {
        /* 放大后整幅帧大于视口：按 pan 平移取窗口；1x 时 pan=0 恰好整幅 */
        int sx = ui->pan_x, sy = ui->pan_y;
        if (sx > g_frame_fw - PHOTO_FRAME_W) sx = g_frame_fw - PHOTO_FRAME_W;
        if (sy > g_frame_fh - PHOTO_FRAME_H) sy = g_frame_fh - PHOTO_FRAME_H;
        if (sx < 0) sx = 0;
        if (sy < 0) sy = 0;
        for (y = 0; y < PHOTO_FRAME_H; y++) {
            memcpy(buf + (size_t)(PHOTO_VIEW_Y0 + y) * PANEL_W,
                   g_frame_buf + (size_t)(sy + y) * g_frame_fw + sx,
                   (size_t)PHOTO_FRAME_W * sizeof(uint32_t));
        }
    } else {
        char lm[64];
        if (g_pl_loading) snprintf(lm, sizeof(lm), "正在加载相册 %d/%d", g_photo_count, g_pl_total > 0 ? g_pl_total : ui->photos_total);
        else if (g_photo_count > 0) snprintf(lm, sizeof(lm), "正在加载照片…");
        else snprintf(lm, sizeof(lm), "相册为空");
        draw_center_text(buf, 240, PHOTO_VIEW_Y0 + PHOTO_VIEW_H / 2 - 12, 420, &g_font_reg, C_MUTED, lm);
    }
    draw_status_bar(buf, ui);

    /* 信息行（574..608）：左「第 N / M 张」，右状态徽标（加载中 / 幻灯片中 / 旋转·缩放） */
    {
        char hdr[48];
        if (ui->photos_total > 0) {
            int cur = (ui->photo_loaded_idx >= 0 ? ui->photo_loaded_idx : 0) + 1;
            snprintf(hdr, sizeof(hdr), "第 %d / %d 张", cur, ui->photos_total);
        } else snprintf(hdr, sizeof(hdr), "电脑相册");
        draw_text(buf, 18, PHOTO_INFO_Y, &g_font_reg, C_MUTED, hdr, 300);
        if (ui->photo_pending > 0) {
            draw_text_right(buf, 462, PHOTO_INFO_Y, &g_font_reg, C_RED, "加载中…");
        } else if (ui->slide_on) {
            draw_text_right(buf, 462, PHOTO_INFO_Y, &g_font_reg, C_RED, "幻灯片中");
        } else {
            char badge[48];
            badge[0] = 0;
            if (ui->photo_rot & 3) snprintf(badge, sizeof(badge), "旋转%d°", (ui->photo_rot & 3) * 90);
            if (ui->photo_zoom > 0) {
                size_t bl = strlen(badge);
                snprintf(badge + bl, sizeof(badge) - bl, "%s%d%%", bl ? " · " : "", photo_zoom_pct(ui));
            }
            if (badge[0]) draw_text_right(buf, 462, PHOTO_INFO_Y, &g_font_reg, C_CYAN, badge);
        }
    }
    draw_soft_btn(buf, R_p_prev(), "上一张", 0, PHOTO_VIEW_Y1, NAV_Y);
    draw_soft_btn(buf, R_p_slide(), ui->slide_on ? "停止播放" : "幻灯片", ui->slide_on, PHOTO_VIEW_Y1, NAV_Y);
    draw_soft_btn(buf, R_p_next(), "下一张", 0, PHOTO_VIEW_Y1, NAV_Y);
    {
        char lbl[32];
        if (ui->photo_rot & 3) snprintf(lbl, sizeof(lbl), "旋转%d°", (ui->photo_rot & 3) * 90);
        else snprintf(lbl, sizeof(lbl), "旋转");
        draw_soft_btn(buf, R_p_rot(), lbl, (ui->photo_rot & 3) ? 1 : 0, PHOTO_VIEW_Y1, NAV_Y);
        if (ui->photo_zoom > 0) snprintf(lbl, sizeof(lbl), "%d%%", photo_zoom_pct(ui));
        else snprintf(lbl, sizeof(lbl), "放大");
        draw_soft_btn(buf, R_p_zoomin(), lbl, ui->photo_zoom > 0 ? 1 : 0, PHOTO_VIEW_Y1, NAV_Y);
        draw_soft_btn(buf, R_p_zoomout(), "缩小", 0, PHOTO_VIEW_Y1, NAV_Y);
    }
    draw_nav(buf, ui);
}

/* ---------------- page 2: 设置 ---------------- */
static void render_settings(uint32_t *buf, PanelUI *ui)
{
    int i;
    int ymin = SET_VIEW_TOP, ymax = SET_VIEW_BOT;
    int scroll;
    draw_rect(buf, 0, STATUS_H, PANEL_W, SET_VIEW_TOP - STATUS_H, C_BG);
    draw_text(buf, 24, 52, &g_font_bold, C_WHITE, "设置", 340);
    draw_soft_btn(buf, R_set_reload(), "刷新", 0, STATUS_H, SET_VIEW_TOP);

    settings_layout();
    scroll = ui->set_scroll_y;
    {
        int m = set_max_scroll();
        if (scroll < 0) scroll = 0;
        if (scroll > m) scroll = m;
    }
    ui->set_scroll_y = scroll;

    for (i = 0; i < SI_COUNT; i++) {
        const SetItem *it = &g_set_items[i];
        int ry = ymin + g_set_y[i] - scroll;
        int rh = set_row_h(i);
        char vbuf[64];
        if (it->group) {
            int gy = ymin + g_set_grp_y[i] - scroll;
            draw_text_clip(buf, 24, gy + 7, &g_font_reg, C_MUTED, it->group, 456, ymin, ymax);
        }
        if (ry + rh <= ymin || ry >= ymax) continue;

        /* card background (contiguous within group) */
        draw_rect_clip_y(buf, 12, ry, 456, rh, C_CARD, ymin, ymax);
        /* pressed highlight on interactive rows */
        if (it->kind != SK_INFO && g_press_x >= 0 && pressed_in((Rect){12, ry, 456, rh}))
            draw_rect_clip_y(buf, 12, ry, 456, rh, C_CARD_HI, ymin, ymax);

        if (it->kind == SK_ACTION) {
            draw_text_centered_ink(buf, (Rect){12, ry, 456, rh}, &g_font_bold, C_RED, it->name, ymin, ymax);
        } else if (it->kind == SK_TOGGLE) {
            draw_text_ellipsis_clip(buf, 32, ry + 19, &g_font_reg, C_WHITE, it->name, 340, ymin, ymax);
            draw_switch(buf, 388, ry + (rh - 30) / 2, set_get_val(i), ymin, ymax);
        } else {
            set_value_text(i, vbuf, sizeof(vbuf));
            if (it->kind == SK_SLIDER) {
                int v = set_get_val(i);
                int w = (int)((long)(v - it->min) * SET_SLIDER_W / (it->max - it->min));
                int tw = measure_text(&g_font_reg, vbuf);
                int vx = SET_SLIDER_X1 - tw;
                draw_text_clip(buf, vx, ry + 10, &g_font_reg, C_RED, vbuf, SET_SLIDER_X1, ymin, ymax);
                draw_text_ellipsis_clip(buf, 32, ry + 10, &g_font_reg, C_WHITE, it->name, vx - 16, ymin, ymax);
                fill_round_rect(buf, SET_SLIDER_X0, ry + 74, SET_SLIDER_W, 6, 3, C_CARD_HI, ymin, ymax);
                if (w > 0) fill_round_rect(buf, SET_SLIDER_X0, ry + 74, w < 6 ? 6 : w, 6, 3, C_RED, ymin, ymax);
                {
                    int kx = SET_SLIDER_X0 + w;
                    if (kx < SET_SLIDER_X0) kx = SET_SLIDER_X0;
                    if (kx > SET_SLIDER_X1) kx = SET_SLIDER_X1;
                    draw_circle(buf, kx, ry + 77, 12, C_WHITE, ymin, ymax);
                }
            } else {
                /* SK_ENUM / SK_INFO */
                int tw = measure_text(&g_font_reg, vbuf);
                int vx = (it->kind == SK_ENUM ? 430 : 448) - tw;
                uint32_t vc = (it->kind == SK_INFO) ? C_CYAN : C_WHITE;
                draw_text_clip(buf, vx, ry + 19, &g_font_reg, vc, vbuf, 456, ymin, ymax);
                draw_text_ellipsis_clip(buf, 32, ry + 19, &g_font_reg, C_WHITE, it->name, vx - 14, ymin, ymax);
                if (it->kind == SK_ENUM) draw_chevron_right_clip(buf, 450, ry + rh / 2, C_MUTED, ymin, ymax);
            }
        }
        /* separator between rows inside same card */
        if (i + 1 < SI_COUNT && !g_set_items[i + 1].group)
            draw_rect_clip_y(buf, 28, ry + rh - 1, 424, 1, C_LINE, ymin, ymax);
    }

    /* top/bottom fade guard: ensure rows never draw over header or nav */
    draw_rect(buf, 0, STATUS_H - 1, PANEL_W, 1, C_LINE);
    draw_rect(buf, 0, NAV_Y - 1, PANEL_W, 1, C_LINE);
    if (set_max_scroll() > 0) {
        int track = ymax - ymin;
        int m = set_max_scroll();
        int th = track * track / (m + track);
        int ty;
        if (th < 40) th = 40;
        ty = ymin + (track - th) * scroll / m;
        draw_rect(buf, PANEL_W - 4, ty, 3, th, C_MUTED);
    }
}

/* ---------------- render_all & toast & partial bands ---------------- */
static void draw_toast_overlay(uint32_t *buf, PanelUI *ui)
{
    if (ui->toast[0] && now_ms() < ui->toast_until) {
        int tw = measure_text(&g_font_bold, ui->toast);
        int bw = tw + 56, bx, ty = NAV_Y - 66;
        Rect tr;
        if (bw > PANEL_W - 24) bw = PANEL_W - 24;
        bx = (PANEL_W - bw) / 2;
        tr = (Rect){bx, ty, bw, 54};
        fill_round_rect(buf, tr.x, tr.y, tr.w, tr.h, 27, 0x000000u, 0, PANEL_H);
        draw_rect(buf, tr.x + 20, tr.y, tr.w - 40, 2, ui->toast_col);
        draw_text_centered_ink(buf, tr, &g_font_bold, ui->toast_col, ui->toast, 0, PANEL_H);
    }
}

static void render_clean(uint32_t *buf, PanelUI *ui, LanState *st)
{
    if (ui->page == 1) {
        render_photos(buf, ui, st);
    } else {
        draw_rect(buf, 0, 0, PANEL_W, PANEL_H, C_BG);
        draw_status_bar(buf, ui);
        if (ui->page == 0) render_player(buf, ui, st);
        else if (ui->page == 3) render_library(buf, ui, st);
        else render_settings(buf, ui);
        draw_nav(buf, ui);
    }
}

static void render_all(uint32_t *buf, PanelUI *ui, LanState *st)
{
    render_clean(buf, ui, st);
    draw_toast_overlay(buf, ui);
}

static void render_status_band(uint32_t *buf, PanelUI *ui)
{
    /* 非照片页才用局部状态栏刷新（照片页重画整帧成本也不高，调用方处理） */
    draw_status_bar(buf, ui);
}

static void render_progress_band(uint32_t *buf, PanelUI *ui, LanState *st)
{
    draw_rect(buf, 0, 430, PANEL_W, 82, C_BG);
    draw_progress_widgets(buf, ui, st);
}

static void browse_request(PanelUI *ui, const char *path);

/* ---------------- touch handling (v4) ---------------- */
static void handle_exit_to_native(PanelUI *ui)
{
    ui_mode_write("native");
    panel_log("exit panel -> native UI");
    ui->running = 0;
}

static void do_seek_to(PanelUI *ui, LanState *st, int p)
{
    char qs[32];
    if (st->dur <= 0) return;
    if (p < 0) p = 0;
    if (p > st->dur) p = st->dur;
    snprintf(qs, sizeof(qs), "pos=%d", p);
    lan_action("lan_seek", qs);
    st->pos = p;
    st->offset = p;
    st->start_ts = (long)time(NULL);
    ui->last_action = now_ms();
    show_toast(ui, C_RED, "跳到 %d:%02d", p / 60, p % 60);
}

static int seek_pos_from_x(int x, int dur)
{
    int p = (x - 32) * dur / 416;
    if (p < 0) p = 0;
    if (p > dur) p = dur;
    return p;
}

static int vol_from_x(int x)
{
    int v = 1 + (x - VOL_TRACK_X0) * 119 / VOL_TRACK_W;
    if (v < 1) v = 1;
    if (v > 120) v = 120;
    return v;
}

static void do_volume_set(PanelUI *ui, LanState *st, int v)
{
    char qs[32];
    if (v < 1) v = 1;
    if (v > 120) v = 120;
    snprintf(qs, sizeof(qs), "val=%d", v);
    lan_action("lan_volume", qs);
    st->vol = v;
    g_set.vol = v;
    ui->last_action = now_ms();
}

static void switch_tab(PanelUI *ui, int new_page)
{
    if (ui->page == new_page) {
        /* 点当前页签回顶部（手机 App 惯例） */
        if (new_page == 3) ui->scroll_y = 0;
        if (new_page == 2) ui->set_scroll_y = 0;
        return;
    }
    ui->scroll_vel = 0.0f;
    ui->set_vel = 0.0f;
    ui->seek_drag = 0;
    if (new_page == 1) {
        enter_photos(ui);   /* sets ui->page = 1 */
        panel_log("tab switch -> page %d", ui->page);
        return;
    }
    ui->page = new_page;
    if (new_page == 2) { ui->set_scroll_y = 0; load_settings(); }
    if (new_page == 3) {
        if (!ui->songs_loaded) load_songs(ui);
        if (!ui->browse_path[0] && g_dir_count == 0 && g_bsong_count == 0 && !ui->browse_loading)
            browse_request(ui, "");
    }
    panel_log("tab switch -> page %d", ui->page);
}

static int handle_tap(PanelUI *ui, LanState *st, int x, int y)
{
    panel_log("tap x=%d y=%d page=%d", x, y, ui->page);
    /* bottom nav always active */
    if (y >= NAV_Y) {
        int i = x / 120;
        if (i >= 0 && i < 4) { switch_tab(ui, g_nav_pages[i]); return 1; }
        return 1;
    }
    if (ui->page == 0) {
        if (pt_in_rect(x, y, R_seek_hit()) && st->dur > 0) {
            do_seek_to(ui, st, seek_pos_from_x(x, st->dur));
            return 1;
        }
        if (pt_in_circle(x, y, 104, 580, 62)) { do_prev(ui, st); return 1; }
        if (pt_in_circle(x, y, 240, 580, 74)) { do_toggle_play(ui, st); return 1; }
        if (pt_in_circle(x, y, 376, 580, 62)) { do_next(ui, st); return 1; }
        if (pt_in_rect(x, y, R_vol_hit())) {
            int v = vol_from_x(x);
            do_volume_set(ui, st, v);
            show_toast(ui, C_WHITE, "音量 %d", v);
            return 1;
        }
        return 1;
    }
    if (ui->page == 3) {
        if (browse_has_up(ui) && pt_in_rect(x, y, R_lib_back())) {
            const char *up = (strcmp(ui->browse_path, "__all__") == 0) ? "" : ui->browse_parent;
            panel_log("browse back -> '%s'", up);
            browse_request(ui, up);
            return 1;
        }
        if (pt_in_rect(x, y, R_lib_seg_dir())) {
            browse_request(ui, "");
            return 1;
        }
        if (pt_in_rect(x, y, R_lib_seg_all())) {
            browse_request(ui, "__all__");
            return 1;
        }
        if (y >= LIB_TOP && y < LIB_BOT) {
            int e = (y - LIB_TOP + ui->scroll_y) / LIB_ROW_H;
            int n = list_entry_count_plain(ui);
            if (e >= 0 && e < n) {
                if (e < g_dir_count) {
                    panel_log("tap folder '%s'", g_dirs[e].path);
                    browse_request(ui, g_dirs[e].path);
                } else {
                    int si = e - g_dir_count;
                    if (si < g_bsong_count) do_play_song(ui, si);
                }
            }
            return 1;
        }
        return 1;
    }
    if (ui->page == 1) {
        if (pt_in_rect(x, y, R_p_prev())) { photo_step(ui, -1); return 1; }
        if (pt_in_rect(x, y, R_p_slide())) {
            ui->slide_on = !ui->slide_on;
            ui->slide_last = now_ms();
            panel_log("slide %s", ui->slide_on ? "on" : "off");
            show_toast(ui, ui->slide_on ? C_RED : C_MUTED, ui->slide_on ? "幻灯片已开" : "幻灯片已关");
            return 1;
        }
        if (pt_in_rect(x, y, R_p_next())) { photo_step(ui, +1); return 1; }
        if (pt_in_rect(x, y, R_p_rot())) { photo_rotate(ui); return 1; }
        if (pt_in_rect(x, y, R_p_zoomin())) { photo_zoom_step(ui, +1); return 1; }
        if (pt_in_rect(x, y, R_p_zoomout())) { photo_zoom_step(ui, -1); return 1; }
        if (y >= PHOTO_VIEW_Y0 && y < PHOTO_VIEW_Y1) {
            /* 点照片：在 100% / 150% / 200% 间循环缩放（手机看图习惯） */
            if (ui->photo_zoom >= 2) ui->photo_zoom = -1;
            photo_zoom_step(ui, 1);
            show_toast(ui, C_WHITE, "缩放 %d%%", photo_zoom_pct(ui));
            return 1;
        }
        return 1;
    }
    /* settings */
    if (pt_in_rect(x, y, R_set_reload())) {
        load_settings();
        show_toast(ui, C_GREEN, "设置已刷新");
        return 1;
    }
    {
        int id = settings_row_at(ui, y);
        if (id >= 0) {
            const SetItem *it = &g_set_items[id];
            if (it->kind == SK_SLIDER) {
                int v = settings_slider_val(id, x);
                char vt[40];
                set_apply(ui, st, id, v);
                set_value_text(id, vt, sizeof(vt));
                show_toast(ui, C_RED, "%s → %s", it->name, vt);
            } else if (it->kind == SK_TOGGLE) {
                set_apply(ui, st, id, set_get_val(id) ? 0 : 1);
                if (id != SI_UIAUTO) {
                    show_toast(ui, C_GREEN, "%s 已%s", it->name, set_get_val(id) ? "开启" : "关闭");
                }
            } else if (it->kind == SK_ENUM) {
                int v = set_get_val(id) + it->step;
                char vt[40];
                if (v > it->max) v = it->min;
                set_apply(ui, st, id, v);
                set_value_text(id, vt, sizeof(vt));
                show_toast(ui, C_RED, "%s → %s", it->name, vt);
            } else if (it->kind == SK_ACTION) {
                set_apply(ui, st, id, 0);
            }
        }
    }
    return 1;
}

/* ---------------- touch state machine ---------------- */
#define TM_NONE        0
#define TM_SCROLL_LIB  1
#define TM_SCROLL_SET  2
#define TM_SET_SLIDER  3
#define TM_SEEK        4
#define TM_VOL         5
#define TM_PHOTO       6

typedef struct {
    int active;
    uint64_t down_ms;
    int x0, y0, x, y;
    int lx, ly;
    uint64_t last_move_ms;
    int moved;
    int mode;
    int scroll0;
    int pan_x0, pan_y0;   /* 照片放大平移：按下时的视口起点 */
    int slider_id;
    uint64_t ht[20];
    int hy[20];
    int hn, hpos;
} TouchState;

static TouchState g_sim_ts;   /* sim_poll 的拖拽注入用 */

static void ts_push_sample(TouchState *t, uint64_t now, int y)
{
    t->ht[t->hpos] = now;
    t->hy[t->hpos] = y;
    t->hpos = (t->hpos + 1) % 20;
    if (t->hn < 20) t->hn++;
}

static int ts_release_vel_y(TouchState *t, uint64_t now)
{
    /* 取最近 ~100ms 窗口内的平均速度，避免单帧抖动 */
    int i, k = -1;
    int newest_age = (int)(now - t->ht[(t->hpos + 19) % 20]);
    for (i = 1; i <= t->hn; i++) {
        int idx = (t->hpos - i + 40) % 20;
        if (now - t->ht[idx] >= 100) { k = idx; break; }
    }
    if (k < 0) {
        /* 窗口内不足 100ms：用最早样本，但样本跨度必须 >= 24ms */
        int oldest = (t->hpos - t->hn + 40) % 20;
        if (t->hn < 2 || (int)(now - t->ht[oldest]) < 24) return 0;
        k = oldest;
    }
    {
        long long dy = t->y - t->hy[k];
        long long dt = (long long)(now - t->ht[k]);
        int age = newest_age;
        (void)age;
        if (dt <= 0) return 0;
        return (int)(dy * 1000LL / dt);
    }
}

static void touch_down(TouchState *t, PanelUI *ui, int x, int y, uint64_t now)
{
    memset(t, 0, sizeof(*t));
    t->active = 1;
    t->down_ms = now;
    t->x0 = t->x = t->lx = x;
    t->y0 = t->y = t->ly = y;
    t->last_move_ms = now;
    t->mode = TM_NONE;
    t->slider_id = -1;
    t->scroll0 = ui->scroll_y;
    ts_push_sample(t, now, y);
    ui->pressing = 1;
    ui->press_x = x;
    ui->press_y = y;
    g_press_x = x;
    g_press_y = y;
    ui->scroll_vel = 0.0f;
    ui->set_vel = 0.0f;
    if (y >= NAV_Y) { t->mode = TM_NONE; return; }   /* nav 只响应轻点 */
    if (ui->page == 0) {
        if (pt_in_rect(x, y, R_seek_hit())) { t->mode = TM_SEEK; ui->seek_drag = 0; }
        else if (pt_in_rect(x, y, R_vol_hit())) t->mode = TM_VOL;
    } else if (ui->page == 3) {
        if (y >= LIB_TOP) { t->mode = TM_SCROLL_LIB; t->scroll0 = ui->scroll_y; }
    } else if (ui->page == 1) {
        if (y >= PHOTO_VIEW_Y0 && y < PHOTO_VIEW_Y1) {
            t->mode = TM_PHOTO;
            t->pan_x0 = ui->pan_x;   /* 放大拖动平移的起点 */
            t->pan_y0 = ui->pan_y;
        }
    } else if (ui->page == 2) {
        if (y >= SET_VIEW_TOP && y < SET_VIEW_BOT) {
            int id = settings_row_at(ui, y);
            t->mode = TM_SCROLL_SET;
            t->scroll0 = ui->set_scroll_y;
            t->slider_id = (id >= 0 && g_set_items[id].kind == SK_SLIDER) ? id : -1;
        }
    }
}

static void touch_move(TouchState *t, PanelUI *ui, LanState *st, int x, int y, uint64_t now, int *need_redraw)
{
    int dx, dy, adx, ady;
    if (!t->active) return;
    t->x = x;
    t->y = y;
    t->last_move_ms = now;
    ts_push_sample(t, now, y);
    ui->press_x = x;
    ui->press_y = y;
    g_press_x = x;
    g_press_y = y;
    dx = x - t->x0;
    dy = y - t->y0;
    adx = dx < 0 ? -dx : dx;
    ady = dy < 0 ? -dy : dy;

    /* 设置页：尚未发生竖向滚动且横向位移占绝对优势 -> 从滚动切换为拖滑块 */
    if (t->mode == TM_SCROLL_SET && t->slider_id >= 0 && ui->set_scroll_y == t->scroll0 &&
        adx >= 14 && adx > ady + ady / 2) {
        t->mode = TM_SET_SLIDER;
        t->moved = 1;
    }

    switch (t->mode) {
        case TM_SCROLL_LIB: {
            int v, m;
            if (!t->moved && adx < 10 && ady < 10) return;
            t->moved = 1;
            m = lib_max_scroll(ui);
            v = t->scroll0 + (t->y0 - y);
            if (v < 0) v = 0;
            if (v > m) v = m;
            if (v != ui->scroll_y) { ui->scroll_y = v; *need_redraw = 1; }
            break;
        }
        case TM_SCROLL_SET: {
            int v, m;
            if (!t->moved && adx < 10 && ady < 10) return;
            t->moved = 1;
            m = set_max_scroll();
            v = t->scroll0 + (t->y0 - y);
            if (v < 0) v = 0;
            if (v > m) v = m;
            if (v != ui->set_scroll_y) { ui->set_scroll_y = v; *need_redraw = 1; }
            break;
        }
        case TM_SET_SLIDER:
            if (t->slider_id < 0) break;
            if (!t->moved && adx < 6 && ady < 6) break;
            t->moved = 1;
            {
                int v = settings_slider_val(t->slider_id, x);
                if (v != set_get_val(t->slider_id)) {
                    set_local(ui, st, t->slider_id, v);
                    *need_redraw = 1;
                }
            }
            break;
        case TM_SEEK:
            if (st->dur <= 0) break;
            t->moved = 1;
            ui->seek_drag = 1;
            ui->seek_preview = seek_pos_from_x(x, st->dur);
            *need_redraw = 1;
            break;
        case TM_VOL: {
            int v = vol_from_x(x);
            if (v != st->vol) { st->vol = v; g_set.vol = v; t->moved = 1; *need_redraw = 1; }
            break;
        }
        case TM_PHOTO:
            if (ui->photo_zoom > 0 && g_frame_loaded) {
                /* 放大后拖动 = 平移视口（≥6px 才算拖动，轻点仍切换缩放） */
                int mx = g_frame_fw - PHOTO_FRAME_W, my = g_frame_fh - PHOTO_FRAME_H;
                if (adx >= 6 || ady >= 6) {
                    t->moved = 1;
                    if (mx > 0 || my > 0) {
                        int vx = t->pan_x0 + (t->x0 - x);
                        int vy = t->pan_y0 + (t->y0 - y);
                        if (vx < 0 || mx <= 0) vx = 0;
                        if (vx > mx) vx = mx;
                        if (vy < 0 || my <= 0) vy = 0;
                        if (vy > my) vy = my;
                        if (vx != ui->pan_x || vy != ui->pan_y) {
                            ui->pan_x = vx;
                            ui->pan_y = vy;
                            *need_redraw = 1;
                        }
                    }
                }
            } else {
                t->moved = 1;
            }
            break;
        default:
            break;
    }
}

static void touch_up(TouchState *t, PanelUI *ui, LanState *st, uint64_t now, int *need_redraw)
{
    int dx, adx, mode, was_moved;
    if (!t->active) return;
    dx = t->x - t->x0;
    adx = dx < 0 ? -dx : dx;
    mode = t->mode;
    was_moved = t->moved;
    t->active = 0;
    ui->pressing = 0;
    ui->press_x = ui->press_y = -1;
    g_press_x = g_press_y = -1;
    *need_redraw = 1;

    if (!was_moved) {
        handle_tap(ui, st, t->x, t->y);
        return;
    }
    switch (mode) {
        case TM_SCROLL_LIB: {
            int dt_up = (int)(now - t->last_move_ms);
            int vy = ts_release_vel_y(t, now);
            ui->scroll_f = (float)ui->scroll_y;
            if (dt_up < 120 && (vy > 350 || vy < -350)) {
                ui->scroll_vel = (float)(-vy);
                panel_log("fling lib v=%d start_y=%d", -vy, ui->scroll_y);
            } else ui->scroll_vel = 0.0f;
            break;
        }
        case TM_SCROLL_SET: {
            int dt_up = (int)(now - t->last_move_ms);
            int vy = ts_release_vel_y(t, now);
            ui->set_f = (float)ui->set_scroll_y;
            if (dt_up < 120 && (vy > 350 || vy < -350)) {
                ui->set_vel = (float)(-vy);
                panel_log("fling set v=%d start_y=%d", -vy, ui->set_scroll_y);
            } else ui->set_vel = 0.0f;
            break;
        }
        case TM_SET_SLIDER:
            if (t->slider_id >= 0) {
                int id = t->slider_id;
                int v = set_get_val(id);
                char vt[40];
                set_apply(ui, st, id, v);
                set_value_text(id, vt, sizeof(vt));
                if (id != SI_UIAUTO) show_toast(ui, C_RED, "%s → %s", g_set_items[id].name, vt);
            }
            break;
        case TM_SEEK:
            if (ui->seek_drag && st->dur > 0) do_seek_to(ui, st, ui->seek_preview);
            ui->seek_drag = 0;
            break;
        case TM_VOL:
            do_volume_set(ui, st, st->vol);
            show_toast(ui, C_WHITE, "音量 %d", st->vol);
            break;
        case TM_PHOTO:
            /* 放大时拖动 = 平移（不切图）；1x 时左右滑切上一张/下一张 */
            if (ui->photo_zoom == 0) {
                if (dx <= -60) photo_step(ui, +1);
                else if (dx >= 60) photo_step(ui, -1);
            }
            break;
        default:
            break;
    }
}

/* 惯性步进（主循环与宿主自检共用同一实现），返回 1=库列表变化 2=设置列表变化 0=无变化 */
static int panel_step_fling(PanelUI *ui, int fdt_ms, int log_settle)
{
    int changed = 0;
    int fdt = fdt_ms;
    if (!ui->pressing && ui->scroll_vel != 0.0f) {
        int m = lib_max_scroll(ui);
        float step = (fdt > 0 && fdt <= 200) ? (ui->scroll_vel * (float)fdt / 1000.0f) : 0.0f;
        float np = ui->scroll_f + step;
        if (np <= 0.0f || np >= (float)m) {
            if (np < 0.0f) np = 0.0f;
            if (np > (float)m) np = (float)m;
            ui->scroll_vel = 0.0f;
        } else {
            float decay = 1.0f - 0.095f * ((float)fdt / 16.0f);
            if (decay < 0.0f) decay = 0.0f;
            ui->scroll_vel *= decay;
            if (ui->scroll_vel < 30.0f && ui->scroll_vel > -30.0f) ui->scroll_vel = 0.0f;
        }
        ui->scroll_f = np;
        if (ui->scroll_y != (int)np) { ui->scroll_y = (int)np; changed |= 1; }
        if (ui->scroll_vel == 0.0f && log_settle) panel_log("fling lib settle y=%d", ui->scroll_y);
    } else ui->scroll_f = (float)ui->scroll_y;

    if (!ui->pressing && ui->set_vel != 0.0f) {
        int m = set_max_scroll();
        float step = (fdt > 0 && fdt <= 200) ? (ui->set_vel * (float)fdt / 1000.0f) : 0.0f;
        float np = ui->set_f + step;
        if (np <= 0.0f || np >= (float)m) {
            if (np < 0.0f) np = 0.0f;
            if (np > (float)m) np = (float)m;
            ui->set_vel = 0.0f;
        } else {
            float decay = 1.0f - 0.095f * ((float)fdt / 16.0f);
            if (decay < 0.0f) decay = 0.0f;
            ui->set_vel *= decay;
            if (ui->set_vel < 30.0f && ui->set_vel > -30.0f) ui->set_vel = 0.0f;
        }
        ui->set_f = np;
        if (ui->set_scroll_y != (int)np) { ui->set_scroll_y = (int)np; changed |= 2; }
        if (ui->set_vel == 0.0f && log_settle) panel_log("fling set settle y=%d", ui->set_scroll_y);
    } else ui->set_f = (float)ui->set_scroll_y;
    return changed;
}

/* ---------------- BMP24 writer (for --preview and screenshots) ---------------- */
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
    int fast;
    uint32_t amask;
    if (!fb->mmap_ptr || !src_rgb) return;
    max_x = (fb->vinfo.xres < PANEL_W) ? fb->vinfo.xres : PANEL_W;
    max_y = (fb->vinfo.yres < PANEL_H) ? fb->vinfo.yres : PANEL_H;
    fast = (fb->vinfo.bits_per_pixel == 32 && fb->vinfo.red.offset == 16 && fb->vinfo.green.offset == 8 &&
            fb->vinfo.blue.offset == 0 && fb->vinfo.red.length == 8 && fb->vinfo.green.length == 8 &&
            fb->vinfo.blue.length == 8 && fb->vinfo.transp.length == 8);
    amask = fast ? (0xFFu << fb->vinfo.transp.offset) : 0;
    for (y = 0; y < max_y; y++) {
        uint64_t dst_off = (uint64_t)(y + target_yoff) * fb->finfo.line_length;
        uint32_t x;
        if (dst_off + (uint64_t)max_x * 4ULL > fb->map_len) break;
        {
            uint32_t *row = (uint32_t *)(fb->mmap_ptr + dst_off);
            const uint32_t *s = src_rgb + (size_t)y * PANEL_W;
            if (fast) {
                for (x = 0; x < max_x; x++) row[x] = amask | s[x];
            } else {
                for (x = 0; x < max_x; x++) row[x] = rgb_to_pixel(&fb->vinfo, s[x]);
            }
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
    int have_pos;     /* raw_x/raw_y 至少收到过一次 */
    int sx, sy;       /* 屏幕坐标（由 raw 换算） */
    int start_set;    /* 本次按下已记录起点 */
    uint64_t last_up_ms;
    int waking;       /* touch started while backlight off: swallow until release */
    int frame_down, frame_up;  /* 本帧内的按下/抬起标志（SYN_REPORT 结算） */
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
            if ((is_touch || is_pwr || is_key) && !nograb && ioctl(fd, EVIOCGRAB, 1) == 0) n->grabbed = 1;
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

/* ---------------- 自检通道（验证用，不影响正常操作） ---------------- */
static int g_sim_acted = 0;

/* 点亮屏幕时的背光值：优先用设置页当前亮度（g_set.bl），其次启动时保存值，兜底 25 */
static int wake_bl(int bl_saved)
{
    int v = g_set.bl;
    if (v < 12) v = bl_saved;
    if (v < 12) v = 25;
    return v;
}

static void sim_poll(PanelUI *ui, LanState *st, int *need_redraw, uint64_t *tap_t0, int bl_saved)
{
    char path[320], buf[160];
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
    if (buf[0]) g_sim_acted = 1;
    if (strncmp(buf, "tap ", 4) == 0) {
        int x = 0, y = 0;
        if (sscanf(buf + 4, "%d %d", &x, &y) == 2) {
            /* 熄屏时第一次点屏只负责点亮（与真实触摸路径一致：吞掉这次点击，不触发控件） */
            if (read_backlight() == 0) {
                int v = wake_bl(bl_saved);
                write_backlight(v);
                panel_log("backlight wake on touch (sim) write=%d readback=%d", v, read_backlight());
                *need_redraw = 1;
                *tap_t0 = now_ms();
                return;
            }
            read_lan_state(st);
            panel_log("sim tap x=%d y=%d", x, y);
            handle_tap(ui, st, x, y);
            *need_redraw = 1;
            *tap_t0 = now_ms();
        }
    } else if (strncmp(buf, "drag ", 5) == 0 || strncmp(buf, "swipe ", 6) == 0) {
        int x1 = 0, y1 = 0, x2 = 0, y2 = 0, ms = 300, steps, k;
        const char *p = (buf[0] == 'd') ? buf + 5 : buf + 6;
        if (sscanf(p, "%d %d %d %d %d", &x1, &y1, &x2, &y2, &ms) >= 4) {
            uint64_t t0;
            if (buf[0] == 's' && ms == 300) ms = 220;
            if (ms < 20) ms = 20;
            steps = ms / 16;
            if (steps < 2) steps = 2;
            t0 = now_ms();
            read_lan_state(st);
            panel_log("sim %s (%d,%d)->(%d,%d) %dms", buf[0] == 'd' ? "drag" : "swipe", x1, y1, x2, y2, ms);
            touch_down(&g_sim_ts, ui, x1, y1, t0);
            for (k = 1; k <= steps; k++) {
                int nx = x1 + (x2 - x1) * k / steps;
                int ny = y1 + (y2 - y1) * k / steps;
                touch_move(&g_sim_ts, ui, st, nx, ny, t0 + (uint64_t)ms * (uint64_t)k / (uint64_t)steps, need_redraw);
            }
            touch_up(&g_sim_ts, ui, st, t0 + (uint64_t)ms, need_redraw);
            *need_redraw = 1;
            *tap_t0 = now_ms();
        }
    } else if (strncmp(buf, "setscroll ", 10) == 0) {
        int y = atoi(buf + 10), m;
        settings_layout();
        m = set_max_scroll();
        if (y < 0) y = 0;
        if (y > m) y = m;
        ui->set_scroll_y = y;
        ui->set_vel = 0.0f;
        ui->set_f = (float)y;
        *need_redraw = 1;
        panel_log("sim setscroll y=%d", y);
    } else if (strncmp(buf, "libscroll ", 10) == 0) {
        int y = atoi(buf + 10), m = lib_max_scroll(ui);
        if (y < 0) y = 0;
        if (y > m) y = m;
        ui->scroll_y = y;
        ui->scroll_vel = 0.0f;
        ui->scroll_f = (float)y;
        *need_redraw = 1;
        panel_log("sim libscroll y=%d", y);
    } else if (strncmp(buf, "ensure_row ", 11) == 0) {
        int id = atoi(buf + 11);
        if (id >= 0 && id < SI_COUNT) {
            int m, ry;
            settings_layout();
            m = set_max_scroll();
            if (ui->set_scroll_y < 0) ui->set_scroll_y = 0;
            if (ui->set_scroll_y > m) ui->set_scroll_y = m;
            ry = SET_VIEW_TOP + g_set_y[id] - ui->set_scroll_y;
            if (ry < SET_VIEW_TOP + 8 || ry + set_row_h(id) > SET_VIEW_BOT - 8) {
                int target = g_set_y[id] - 180;
                if (target < 0) target = 0;
                if (target > m) target = m;
                ui->set_scroll_y = target;
                ui->set_f = (float)target;
            }
            ui->set_vel = 0.0f;
            ry = SET_VIEW_TOP + g_set_y[id] - ui->set_scroll_y;
            panel_log("rowpos id=%d y=%d h=%d scroll=%d", id, ry + set_row_h(id) / 2, set_row_h(id), ui->set_scroll_y);
            *need_redraw = 1;
        }
    } else if (strcmp(buf, "batinfo") == 0) {
        read_battery(&g_bat);
        panel_log("battery cap=%d volt_uv=%ld status=%s usb=%d dc=%d", g_bat.valid ? g_bat.cap : -1,
                  g_bat.voltage_uv, g_bat.status, g_bat.usb_online, g_bat.dc_online);
        *need_redraw = 1;
    } else if (strcmp(buf, "info") == 0) {
        settings_layout();
        panel_log("uiinfo page=%d lib_y=%d lib_max=%d set_y=%d set_max=%d rows=%d bl=%d",
                  ui->page, ui->scroll_y, lib_max_scroll(ui), ui->set_scroll_y, set_max_scroll(),
                  list_entry_count_plain(ui), read_backlight());
        *need_redraw = 1;
    } else if (strcmp(buf, "wake") == 0) {
        if (read_backlight() == 0) {
            write_backlight(wake_bl(bl_saved));
            panel_log("sim wake -> backlight on %d", read_backlight());
            *need_redraw = 1;
        }
    } else if (strcmp(buf, "pwr") == 0) {
        if (read_backlight() > 0) { write_backlight(0); panel_log("sim pwr -> backlight off"); }
        else { write_backlight(wake_bl(bl_saved)); panel_log("sim pwr -> backlight on %d", read_backlight()); }
        *need_redraw = 1;
        *tap_t0 = now_ms();
    } else if (strcmp(buf, "pwrlong") == 0) {
        panel_log("sim pwrlong -> exit");
        g_user_wants_native = 1;
        ui->running = 0;
    }
}

static void fb_blit_rows_partial(PanelFB *fb, const uint32_t *src_rgb, int y0, int y1)
{
    uint32_t y, target;
    uint32_t max_x;
    if (!fb->mmap_ptr || !src_rgb) return;
    target = fb->active_menu_yoffset;
    max_x = (fb->vinfo.xres < PANEL_W) ? fb->vinfo.xres : PANEL_W;
    if (y0 < 0) y0 = 0;
    if (y1 > PANEL_H) y1 = PANEL_H;
    {
        int fast = (fb->vinfo.bits_per_pixel == 32 && fb->vinfo.red.offset == 16 && fb->vinfo.green.offset == 8 &&
                    fb->vinfo.blue.offset == 0 && fb->vinfo.red.length == 8 && fb->vinfo.green.length == 8 &&
                    fb->vinfo.blue.length == 8 && fb->vinfo.transp.length == 8);
        uint32_t amask = fast ? (0xFFu << fb->vinfo.transp.offset) : 0;
        for (y = (uint32_t)y0; y < (uint32_t)y1; y++) {
            uint64_t dst_off = (uint64_t)(y + target) * fb->finfo.line_length;
            uint32_t x;
            if (dst_off + (uint64_t)max_x * 4ULL > fb->map_len) break;
            {
                uint32_t *row = (uint32_t *)(fb->mmap_ptr + dst_off);
                const uint32_t *s = src_rgb + (size_t)y * PANEL_W;
                if (fast) {
                    for (x = 0; x < max_x; x++) row[x] = amask | s[x];
                } else {
                    for (x = 0; x < max_x; x++) row[x] = rgb_to_pixel(&fb->vinfo, s[x]);
                }
            }
        }
    }
    if (fb->vinfo.yoffset != target) fb_pan_to(fb, target);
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
    int menu_hold_on;
    int bl_saved = 0;
    uint64_t tap_t0 = 0;
    uint64_t sim_next = 0;
    uint64_t last_fling_ms = 0, last_prog_ms = 0;
    uint64_t last_perf_log = 0;
    uint64_t perf_draw_acc = 0, perf_blit_acc = 0;
    int perf_draw_max = 0, perf_blit_max = 0, perf_n = 0;
    TouchState ts;
    uint32_t *base_buf = NULL;
    int screen_off_idle = 0;
    int i;

    memset(&ts, 0, sizeof(ts));

    g_debug_log = getenv("A40_PANEL_DEBUG") != NULL;
    memset(&ui, 0, sizeof(ui));
    ui.running = 1;
    ui.photo_loaded_idx = -1;
    ui.cur_song_idx = -1;
    base_buf = (uint32_t *)malloc((size_t)PANEL_W * PANEL_H * sizeof(uint32_t));
    if (base_buf) memcpy(base_buf, fb->draw_buf, (size_t)PANEL_W * PANEL_H * sizeof(uint32_t));

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGHUP, handle_signal);

    battery_init();
    /* 开机自启时看门狗可能早于 WiFi 就拉起面板：先等拿到 IP（最多 30s）再拉数据 */
    {
        int w = 0;
        net_refresh_wifi();
        while (!g_net_wifi && w < 60) {
            usleep(500000);
            net_refresh_wifi();
            w++;
        }
        if (w > 0) panel_log("waited for wifi %dms ip=%s", w * 500, g_net_ip);
    }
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
    /* 整个面板运行期间一直持有 wake_lock：熄屏只关背光不休眠，触摸/按键随时可点亮（WiFi 也不掉线） */
    panel_wake_lock(1);
    bl_saved = read_backlight();
    if (bl_saved < 12) { bl_saved = 25; write_backlight(bl_saved); }
    g_set.bl = bl_saved;
    g_set.auto_bl = autobl_read();
    panel_log("panel wake lock on (held for whole session), backlight=%d autobl=%dmin", bl_saved, g_autobl_mins[g_set.auto_bl]);

    menu_hold_on = is_hold_switch_on(icx_key_fd);
    g_hold_flag = menu_hold_on;
    if (menu_hold_on) show_toast(&ui, C_MUTED, "HOLD 已开启：侧键锁定");

    start_ms = now_ms();
    last_act_ms = start_ms;
    last_tick_ms = start_ms;
    last_fling_ms = start_ms;
    last_prog_ms = start_ms;
    last_perf_log = start_ms;
    menu_hold_on = is_hold_switch_on(icx_key_fd);
    panel_log("panel start songs=%d srv=%s hold=%d (v4 fresh UI)", g_song_count, g_srv, menu_hold_on);

    {
        /* initial frame */
        uint64_t t0 = now_ms();
        render_all(fb->draw_buf, &ui, &st);
        fb_blit_buf(fb, fb->draw_buf);
        if (base_buf) {
            render_clean(fb->draw_buf, &ui, &st);
            memcpy(base_buf, fb->draw_buf, (size_t)PANEL_W * PANEL_H * sizeof(uint32_t));
            draw_toast_overlay(fb->draw_buf, &ui);
        }
        panel_log("initial frame ms=%llu", (unsigned long long)(now_ms() - t0));
    }

    while (ui.running && !g_sig_exit) {
        struct pollfd pfds[4];
        int pcnt = 0;
        int idx_map[4];
        int prc, need_full = 0, need_status = 0, need_prog = 0;
        uint64_t tnow = now_ms();
        int bl_now;

        qsg_guard_poll(qsg, on_qsg_pan, fb);
        if (tnow - start_ms > 400) combo_exit_armed = 1;

        for (i = 0; i < n_in; i++) {
            pfds[pcnt].fd = inodes[i].fd;
            pfds[pcnt].events = POLLIN;
            pfds[pcnt].revents = 0;
            idx_map[pcnt++] = i;
        }
        {
            int anim = (ts.active || ui.scroll_vel != 0.0f || ui.set_vel != 0.0f || ui.seek_drag);
            int pto = anim ? 16 : 100;
            if (g_cv_pid > 0 || g_br_pid > 0 || g_ph_pid > 0) { if (pto > 50) pto = 50; }
            prc = poll(pfds, (nfds_t)pcnt, pto);
        }
        qsg_guard_poll(qsg, on_qsg_pan, fb);
        tnow = now_ms();
        bl_now = read_backlight();
        /* 注：熄屏时不再释放 wake_lock。旧版一熄屏就 unlock → 系统 early_suspend，触摸事件收不到，
         * 只能按电源键才能亮屏（用户反馈「用着用着就黑屏了」）。现在只关背光，CPU/触摸/WiFi 保持工作。 */

        /* network status: wlan0 IP every 2s, PC bridge ping every 5s */
        if (tnow >= g_net_next_wifi) {
            char pip[24];
            int pw = g_net_wifi;
            snprintf(pip, sizeof(pip), "%s", g_net_ip);
            net_refresh_wifi();
            if (pw != g_net_wifi || strcmp(pip, g_net_ip) != 0) { need_status = 1; if (ui.page == 1) need_full = 1; }
            if (!pw && g_net_wifi) {
                /* WiFi 恢复：重载电脑桥地址与曲库数据（开机早期或断线重连后） */
                panel_log("wifi up ip=%s -> reload data", g_net_ip);
                load_srv();
                if (g_song_count == 0) load_songs(&ui);
                if (g_dir_count == 0 && g_bsong_count == 0 && !ui.browse_loading) browse_request(&ui, "");
                g_net_next_bridge = 0;
                need_full = 1;
                need_status = 1;
            }
            g_net_next_wifi = tnow + 2000;
        }
        {
            int pb = g_net_bridge;
            net_poll_bridge(tnow);
            if (pb != g_net_bridge) { need_status = 1; if (ui.page == 1) need_full = 1; }
        }
        photo_poll(&ui, tnow, &need_full);
        photos_list_poll(&ui, tnow, &need_full);
        browse_poll(&ui, tnow, &need_full);
        cover_poll(&ui, tnow, &need_full);
        battery_poll(tnow, &need_status);
        if (ui.page == 1 && need_status) need_full = 1;

        if (tnow >= sim_next) {
            sim_next = tnow + 90;
            sim_poll(&ui, &st, &need_full, &tap_t0, bl_saved);
            if (g_sim_acted) { g_sim_acted = 0; last_act_ms = now_ms(); }
        }

        if (!qsg_guard_is_active(qsg)) {
            struct fb_var_screeninfo cur_v;
            if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &cur_v) == 0 && cur_v.yoffset != fb->active_menu_yoffset)
                need_full = 1;
        }

        /* 惯性滚动（与宿主自检共用 panel_step_fling） */
        {
            int fdt = (int)(tnow - last_fling_ms);
            int ch = panel_step_fling(&ui, fdt, 1);
            if (ch) need_full = 1;
            last_fling_ms = tnow;
        }

        if (prc > 0) {
            for (i = 0; i < pcnt; i++) {
                InputNode *node;
                A40InputEvent ev;
                if (!(pfds[i].revents & POLLIN)) continue;
                node = &inodes[idx_map[i]];
                while (read(node->fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                    if (node->is_touch) {
                        uint64_t et = now_ms();
                        if (et > last_act_ms) last_act_ms = et;
                        if (g_debug_log) panel_log("touch ev type=%u code=%u val=%d down=%d waking=%d",
                                                   (unsigned)ev.type, (unsigned)ev.code, (int)ev.value, node->touch_down, node->waking);
                        if (node->waking) {
                            if ((ev.type == EV_KEY && ev.code == BTN_TOUCH && ev.value == 0) ||
                                (ev.type == EV_ABS && ev.code == ABS_MT_TRACKING_ID && ev.value == -1)) {
                                node->waking = 0;
                            }
                            node->touch_down = 0;
                            node->frame_down = 0;
                            node->frame_up = 0;
                            continue;
                        }
                        if (ev.type == EV_KEY && ev.code == BTN_TOUCH && ev.value == 1 && read_backlight() == 0) {
                            int v = wake_bl(bl_saved);
                            write_backlight(v);
                            panel_log("backlight wake on touch write=%d readback=%d", v, read_backlight());
                            node->waking = 1;
                            node->touch_down = 0;
                            node->frame_down = 0;
                            node->frame_up = 0;
                            need_full = 1;
                            continue;
                        }
                        /* MT 协议：一帧内只累积状态与坐标，到 SYN_REPORT 统一结算，
                         * 杜绝“用上一帧的旧坐标 touch_down、再跳变 touch_move”的假拖动 */
                        if (ev.type == EV_ABS) {
                            if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X) {
                                node->raw_x = ev.value;
                                node->have_pos = 1;
                            } else if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y) {
                                node->raw_y = ev.value;
                                node->have_pos = 1;
                            } else if (ev.code == ABS_MT_TRACKING_ID) {
                                if (ev.value >= 0) {
                                    if (!node->touch_down) { node->touch_down = 1; node->frame_down = 1; }
                                } else {
                                    if (node->touch_down) node->frame_up = 1;
                                    node->touch_down = 0;
                                }
                            }
                        } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                            if (ev.value == 1) {
                                if (!node->touch_down) { node->touch_down = 1; node->frame_down = 1; }
                            } else if (ev.value == 0) {
                                if (node->touch_down || node->start_set) node->frame_up = 1;
                                node->touch_down = 0;
                            }
                        } else if (ev.type == EV_SYN) {
                            int just_down = 0;
                            last_act_ms = et;
                            if (node->frame_down) {
                                just_down = 1;
                                node->sx = scale_coord(node->raw_x, node->min_x, node->max_x, PANEL_W - 1);
                                node->sy = scale_coord(node->raw_y, node->min_y, node->max_y, PANEL_H - 1);
                                if (!ts.active && node->touch_down) {
                                    read_lan_state(&st);
                                    touch_down(&ts, &ui, node->sx, node->sy, et);
                                    node->start_set = 1;
                                    need_full = 1;
                                }
                                node->frame_down = 0;
                            }
                            if (!just_down && node->start_set && ts.active) {
                                node->sx = scale_coord(node->raw_x, node->min_x, node->max_x, PANEL_W - 1);
                                node->sy = scale_coord(node->raw_y, node->min_y, node->max_y, PANEL_H - 1);
                                {
                                    int *rdp = (ts.mode == TM_SEEK) ? &need_prog : &need_full;
                                    touch_move(&ts, &ui, &st, node->sx, node->sy, et, rdp);
                                }
                                if (ts.mode == TM_SEEK) need_prog = 1;
                            }
                            if (node->frame_up) {
                                if (node->start_set && ts.active) {
                                    read_lan_state(&st);
                                    touch_up(&ts, &ui, &st, et, &need_full);
                                }
                                node->start_set = 0;
                                node->frame_up = 0;
                                node->last_up_ms = et;
                                need_full = 1;
                            }
                        }
                    } else if (ev.type == EV_KEY) {
                        { uint64_t etk = now_ms(); if (etk > last_act_ms) last_act_ms = etk; }
                        screen_off_idle = 0;
                        if (ev.value == 1 && read_backlight() == 0) {
                            int v = wake_bl(bl_saved);
                            write_backlight(v);
                            panel_log("backlight wake on key code=%u write=%d readback=%d", (unsigned)ev.code, v, read_backlight());
                            pwr_down_ms = (node->is_pwr && ev.code == A40_KEY_PWR) ? tnow : 0;
                            need_full = 1;
                            continue;
                        }
                        if (ev.code == A40_KEY_HOLD) continue;
                        if (node->is_pwr && ev.code == A40_KEY_PWR) {
                            if (ev.value == 1) {
                                pwr_down_ms = now_ms();
                            } else if (ev.value == 0) {
                                uint64_t now2 = now_ms();
                                uint64_t dur = pwr_down_ms ? (now2 - pwr_down_ms) : 0;
                                pwr_down_ms = 0;
                                if (dur >= 1200) {
                                    panel_log("pwr long-press (%llu ms) -> exit to native", (unsigned long long)dur);
                                    g_user_wants_native = 1;
                                    ui.running = 0;
                                    break;
                                } else {
                                    int v = read_backlight();
                                    if (v > 0) { write_backlight(0); panel_log("pwr -> backlight off"); }
                                    else { int nv = wake_bl(bl_saved); write_backlight(nv); panel_log("pwr -> backlight on %d", read_backlight()); }
                                    need_full = 1;
                                }
                            }
                            continue;
                        }
                        if (g_debug_log) panel_log("key ev code=%u val=%d hold=%d", (unsigned)ev.code, (int)ev.value, menu_hold_on);
                        /* 侧键统一控制本面板播放器（HOLD 开 = 物理锁键） */
                        if (ev.code == A40_KEY_VOL_UP || ev.code == A40_KEY_VOL_DOWN) {
                            if (ev.value == 1 || ev.value == 2) {
                                if (!menu_hold_on) {
                                    int d = (ev.code == A40_KEY_VOL_UP) ? 4 : -4;
                                    do_vol(&ui, &st, d);
                                    need_full = 1;
                                }
                            }
                        } else if (ev.code == A40_KEY_PLAY) {
                            if (ev.value == 1 && !menu_hold_on) {
                                do_toggle_play(&ui, &st);
                                need_full = 1;
                            }
                        } else if (ev.code == A40_KEY_PREV) {
                            if (ev.value == 1) {
                                prev_down = 1;
                                if (!menu_hold_on && combo_exit_armed && next_down) { ui.running = 0; break; }
                                if (!menu_hold_on) { do_prev(&ui, &st); need_full = 1; }
                            } else if (ev.value == 0) { prev_down = 0; }
                        } else if (ev.code == A40_KEY_NEXT) {
                            if (ev.value == 1) {
                                next_down = 1;
                                if (!menu_hold_on && combo_exit_armed && prev_down) { ui.running = 0; break; }
                                if (!menu_hold_on) { do_next(&ui, &st); need_full = 1; }
                            } else if (ev.value == 0) { next_down = 0; }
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
                g_hold_flag = hnow;
                if (menu_hold_on) {
                    struct timespec ts2 = {0, 40000000L};
                    nanosleep(&ts2, NULL);
                    if (read_himax_sleep() == 1) write_himax_sleep(0);
                }
                panel_log("HOLD -> %d (side keys %s)", menu_hold_on, menu_hold_on ? "locked" : "player-control");
                show_toast(&ui, menu_hold_on ? C_MUTED : C_GREEN, menu_hold_on ? "HOLD 已锁侧键" : "侧键恢复控制播放");
                need_full = 1;
            }
        }

        /* periodic tick: state refresh, auto advance, slideshow, toast expiry, idle screen-off */
        if (tnow - last_tick_ms >= 1000) {
            LanState nt;
            read_lan_state(&nt);
            if (strcmp(nt.state, st.state) != 0 || strcmp(nt.cur_id, st.cur_id) != 0 ||
                strcmp(nt.cur_title, st.cur_title) != 0 || nt.vol != st.vol || nt.dur != st.dur) {
                need_full = 1;
            }
            st = nt;
            last_tick_ms = tnow;
            if (strcmp(st.state, "playing") == 0 && !st.aplay_alive &&
                tnow - ui.last_action > 2500 && g_song_count > 0) {
                do_next(&ui, &st);
                need_full = 1;
            }
            if (ui.page == 1 && ui.slide_on && g_photo_count > 0 && tnow - ui.slide_last >= PHOTO_SLIDE_MS) {
                ui.slide_last = tnow;
                photo_step(&ui, +1);
                need_full = 1;
            }
            if (ui.toast[0] && tnow >= ui.toast_until) { ui.toast[0] = 0; need_full = 1; }
            /* 自动熄屏（设置页「自动熄屏」可选 关闭/1/3/5/10 分钟，默认 5 分钟）：
             * 正在播放音乐、幻灯片放映、加载照片/曲库/封面时视为「在用」，不计空闲；
             * 熄屏只关背光、wake_lock 一直持有，点屏或按任意键立即点亮。
             * 用最新时间且防下溢：tnow 是循环开头取的，可能早于本帧刚更新的 last_act_ms */
            {
                uint64_t now2 = now_ms();
                int busy = (strcmp(st.state, "playing") == 0) ||
                           (ui.page == 1 && ui.slide_on) ||
                           ui.photo_pending > 0 || g_ph_pid > 0 || g_pl_loading ||
                           g_cv_pid > 0 || g_br_pid > 0;
                int mins = g_autobl_mins[(g_set.auto_bl >= 0 && g_set.auto_bl <= 4) ? g_set.auto_bl : 3];
                if (busy && now2 > last_act_ms) last_act_ms = now2;
                if (!screen_off_idle && bl_now > 0 && mins > 0 && !busy &&
                    now2 > last_act_ms && now2 - last_act_ms > (uint64_t)mins * 60000ULL) {
                    write_backlight(0);
                    screen_off_idle = 1;
                    panel_log("idle %dmin -> backlight off (stay in panel, touch/key wakes) idle_ms=%llu",
                              mins, (unsigned long long)(now2 - last_act_ms));
                }
            }
        }

        if (bl_now > 0) screen_off_idle = 0;

        /* progress bar partial refresh (250ms while playing on player page, 100ms while seeking) */
        if (ui.page == 0 && (strcmp(st.state, "playing") == 0 || ui.seek_drag)) {
            int ivl = ui.seek_drag ? 100 : 250;
            if (tnow - last_prog_ms >= (uint64_t)ivl) {
                last_prog_ms = tnow;
                need_prog = 1;
            }
        }

        /* cover art for the now-playing song (async fetch) */
        {
            int c0 = g_cover_loaded, cv_old = ui.cover_id[0];
            char cid0[20];
            snprintf(cid0, sizeof(cid0), "%s", ui.cover_id);
            cover_sync(&ui, &st);
            if (c0 != g_cover_loaded || cv_old != ui.cover_id[0] || strcmp(cid0, ui.cover_id) != 0) need_full = 1;
        }

        if (ui.running && !g_sig_exit && bl_now > 0 && (need_full || need_status || need_prog)) {
            /* merge local flags */
            if (need_full) {
                uint64_t t0 = now_ms(), t1, t2;
                render_clean(fb->draw_buf, &ui, &st);
                t1 = now_ms();
                fb_blit_buf(fb, fb->draw_buf);
                t2 = now_ms();
                if (base_buf) memcpy(base_buf, fb->draw_buf, (size_t)PANEL_W * PANEL_H * sizeof(uint32_t));
                draw_toast_overlay(fb->draw_buf, &ui);
                perf_draw_acc += (t1 - t0);
                perf_blit_acc += (t2 - t1);
                perf_n++;
                if ((int)(t1 - t0) > perf_draw_max) perf_draw_max = (int)(t1 - t0);
                if ((int)(t2 - t1) > perf_blit_max) perf_blit_max = (int)(t2 - t1);
            } else if (base_buf) {
                uint64_t t0 = now_ms(), t1, t2;
                if (need_status) {
                    memcpy(fb->draw_buf, base_buf, (size_t)STATUS_H * PANEL_W * sizeof(uint32_t));
                    render_status_band(fb->draw_buf, &ui);
                }
                if (need_prog) {
                    /* 若 toast 覆盖进度区域则跳过局部刷新直接走整帧 */
                    int toast_in = (ui.toast[0] && tnow < ui.toast_until);
                    if (toast_in) {
                        render_clean(fb->draw_buf, &ui, &st);
                        draw_toast_overlay(fb->draw_buf, &ui);
                    } else {
                        memcpy(fb->draw_buf + (size_t)430 * PANEL_W, base_buf + (size_t)430 * PANEL_W, (size_t)(512 - 430) * PANEL_W * sizeof(uint32_t));
                        render_progress_band(fb->draw_buf, &ui, &st);
                    }
                }
                t1 = now_ms();
                if (need_status) fb_blit_rows_partial(fb, fb->draw_buf, 0, STATUS_H);
                if (need_prog) fb_blit_rows_partial(fb, fb->draw_buf, 430, 512);
                t2 = now_ms();
                perf_draw_acc += (t1 - t0);
                perf_blit_acc += (t2 - t1);
                perf_n++;
            } else {
                render_all(fb->draw_buf, &ui, &st);
                fb_blit_buf(fb, fb->draw_buf);
                if (base_buf) memcpy(base_buf, fb->draw_buf, (size_t)PANEL_W * PANEL_H * sizeof(uint32_t));
            }
            if (tap_t0) {
                panel_log("ui feedback %llums (draw+blit)", (unsigned long long)(now_ms() - tap_t0));
                tap_t0 = 0;
            }
            /* periodic perf summary every 10s when activity happened */
            if (tnow - last_perf_log >= 10000 && perf_n > 0) {
                panel_log("perf n=%d draw_avg=%llums draw_max=%dms blit_avg=%llums blit_max=%dms",
                          perf_n, (unsigned long long)(perf_draw_acc / (uint64_t)perf_n), perf_draw_max,
                          (unsigned long long)(perf_blit_acc / (uint64_t)perf_n), perf_blit_max);
                perf_draw_acc = perf_blit_acc = 0;
                perf_draw_max = perf_blit_max = perf_n = 0;
                last_perf_log = tnow;
            }
        } else if (tap_t0) {
            /* nothing drawn (e.g. screen off) */
            tap_t0 = 0;
        }
    }

    /* Leaving the panel: hand the audio path back to the stock player and native UI. */
    panel_log("exit: stopping LAN stream and restoring mixer (to_native=%d)", g_user_wants_native);
    if (g_user_wants_native) ui_mode_write("native");
    lan_action_sync("lan_stop", "", 7000);
    if (read_himax_sleep() == 1) write_himax_sleep(0);
    if (read_backlight() == 0) {
        int v = wake_bl(bl_saved);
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
    if (base_buf) free(base_buf);
    return 0;
}

#endif /* !PANEL_HOST_PREVIEW */

#ifdef PANEL_HOST_PREVIEW
static int lc_fails = 0, lc_passes = 0;
static void lc_ok(int cond, const char *what)
{
    if (cond) lc_passes++;
    else { lc_fails++; printf("FAIL: %s\n", what); }
}

static void ink_rect_of(const char *s, int x, int y, const A40Font *font, int out[4])
{
    const char *p = s;
    uint32_t cp;
    int cx = x;
    int x0 = 1000000, y0 = 1000000, x1 = -1000000, y1 = -1000000;
    while ((cp = utf8_next(&p)) != 0) {
        const A40Font *gf;
        const A40Glyph *g = glyph_for(font, cp, &gf);
        if (g && g->w > 0 && g->h > 0) {
            int gx0 = cx + g->xoff, gy0 = y + g->yoff;
            if (gx0 < x0) x0 = gx0;
            if (gy0 < y0) y0 = gy0;
            if (gx0 + g->w > x1) x1 = gx0 + g->w;
            if (gy0 + g->h > y1) y1 = gy0 + g->h;
        }
        cx += g ? g->adv : 10;
    }
    out[0] = x0; out[1] = y0; out[2] = x1; out[3] = y1;
}

static int ir_overlap(const int a[4], const int b[4])
{
    return !(a[2] <= b[0] || b[2] <= a[0] || a[3] <= b[1] || b[3] <= a[1]);
}

static int rects_intersect(Rect a, Rect b)
{
    return !(a.x + a.w <= b.x || b.x + b.w <= a.x || a.y + a.h <= b.y || b.y + b.h <= a.y);
}

static void simulate_drag(PanelUI *ui, LanState *st, int x1, int y1, int x2, int y2, int ms)
{
    TouchState t;
    int steps = ms / 16, k;
    uint64_t t0 = now_ms();
    memset(&t, 0, sizeof(t));
    touch_down(&t, ui, x1, y1, t0);
    for (k = 1; k <= steps; k++) {
        int nx = x1 + (x2 - x1) * k / steps;
        int ny = y1 + (y2 - y1) * k / steps;
        int nr = 0;
        touch_move(&t, ui, st, nx, ny, t0 + (uint64_t)ms * (uint64_t)k / (uint64_t)steps, &nr);
    }
    touch_up(&t, ui, st, t0 + (uint64_t)ms, &steps);
}

static int run_layoutcheck(void)
{
    PanelUI ui;
    LanState st;
    uint32_t *buf = (uint32_t *)calloc((size_t)PANEL_W * PANEL_H, sizeof(uint32_t));
    char namebuf[256];

    memset(&ui, 0, sizeof(ui));
    memset(&st, 0, sizeof(st));
    ui.running = 1;
    ui.photo_loaded_idx = -1;
    ui.cur_song_idx = 0;
    load_srv();
    load_songs(&ui);
    load_browse(&ui, "");
    read_lan_state(&st);
    cover_sync(&ui, &st);

    /* ---- A. status bar geometry ---- */
    {
        int tw = measure_text(&g_font_reg, "24%");
        int ix = 456 - tw - 8 - 34;
        lc_ok(ix >= 360, "status bar battery icon clear of bridge label");
        {
            int b[4], c[4];
            ink_rect_of("检测中", 264, 8, &g_font_reg, b);
            ink_rect_of("192.168.101.212", 40, 8, &g_font_reg, c);
            lc_ok(c[2] + 10 < 251, "status bar IP ends before bridge dot");
            lc_ok(b[2] < ix, "bridge label ends before battery icon");
        }
    }

    /* ---- B. player page geometry ---- */
    {
        int t[4], a[4], l[4], m[4], r[4], v[4];
        const char *title = "01. Mayoiuta - 迷星叫 (Long Song Title 示例超長歌名 2026)";
        const char *artist = "MyGO!!!!! ＆ Ave Mujica";
        strcpy(st.state, "playing"); st.dur = 211; st.pos = 39; st.vol = 72;
        snprintf(st.cur_title, sizeof(st.cur_title), "%s", title);
        snprintf(st.cur_artist, sizeof(st.cur_artist), "%s", artist);
        draw_center_text(buf, 240, 340, 440, &g_font_bold, C_WHITE, title);
        draw_center_text(buf, 240, 382, 420, &g_font_reg, C_MUTED, artist);
        {
            int t0, b0;
            ink_vmetrics(&g_font_bold, "迷", &t0, &b0);
            t[0] = 20; t[1] = 340 + t0; t[2] = 460; t[3] = 340 + b0;
            ink_vmetrics(&g_font_reg, "歌", &t0, &b0);
            a[0] = 30; a[1] = 382 + t0; a[2] = 450; a[3] = 382 + b0;
        }
        lc_ok(t[1] > 330 + 4, "player title below cover card");
        lc_ok(!ir_overlap(t, a) && a[1] >= t[3] + 4, "player title/artist no overlap (>=4px gap)");
        fmt_time(namebuf, sizeof(namebuf), 39);
        ink_rect_of(namebuf, 32, 478, &g_font_reg, l);
        ink_rect_of("已暂停", 240 - measure_text(&g_font_reg, "已暂停") / 2, 478, &g_font_reg, m);
        ink_rect_of("3:31", 448 - measure_text(&g_font_reg, "3:31"), 478, &g_font_reg, r);
        lc_ok(!ir_overlap(l, m) && !ir_overlap(m, r) && l[2] + 20 < m[0] && m[2] + 20 < r[0], "progress times/label separated");
        lc_ok(m[3] < 520 && m[3] > 468 + 4, "progress times below knob and above transport");
        lc_ok(rects_intersect(R_prevbtn(), R_playbtn()) == 0 && rects_intersect(R_playbtn(), R_nextbtn()) == 0 &&
              rects_intersect(R_prevbtn(), R_nextbtn()) == 0, "transport hit rects disjoint");
        {
            int play_bottom = 640;
            lc_ok(play_bottom < R_vol_hit().y, "play circle clear of volume hit area");
        }
        ink_rect_of("120", 456 - measure_text(&g_font_reg, "120"), 667, &g_font_reg, v);
        {
            int knob_max_right = VOL_TRACK_X0 + VOL_TRACK_W + 10;
            lc_ok(knob_max_right + 6 < v[0], "volume knob max clear of volume number");
            lc_ok(v[3] < NAV_Y - 4, "volume number above bottom nav");
        }
        render_clean(buf, &ui, &st);
    }

    /* ---- C. library geometry across states ---- */
    {
        int offs[4] = {0, 1, 37, 12345};
        int k;
        ui.page = 3;
        for (k = 0; k < 4; k++) {
            ui.scroll_y = offs[k];
            {
                int maxs = lib_max_scroll(&ui);
                int n = list_entry_count_plain(&ui);
                int i, errs = 0;
                for (i = 0; i < n; i++) {
                    int ry = LIB_TOP + i * LIB_ROW_H - ui.scroll_y;
                    if (ry + LIB_ROW_H <= LIB_TOP || ry >= LIB_BOT) continue;
                    if (i < g_dir_count) {
                        char cb[32];
                        int cw = measure_text(&g_font_reg, cb);
                        int L[4], C[4];
                        snprintf(cb, sizeof(cb), "%d 首", g_dirs[i].count);
                        cw = measure_text(&g_font_reg, cb);
                        ink_rect_of(cb, 432 - cw, ry + 26, &g_font_reg, C);
                        ink_rect_of(g_dirs[i].name, 72, ry + 24, &g_font_bold, L);
                        if (L[2] > 432 - cw - 16) L[2] = 432 - cw - 16;   /* ellipsis cap */
                        if (ir_overlap(L, C)) errs++;
                        if (L[3] > ry + LIB_ROW_H - 2 || C[3] > ry + LIB_ROW_H - 2) errs++;
                    } else {
                        int si = i - g_dir_count;
                        char db[16];
                        int dw = 0, tx[4], ax[4], dx[4];
                        fmt_time(db, sizeof(db), g_bsongs[si].dur);
                        dw = measure_text(&g_font_reg, db);
                        ink_rect_of(g_bsongs[si].title, 24, ry + 6, &g_font_bold, tx);
                        if (tx[2] > 456 - dw - 16) tx[2] = 456 - dw - 16;
                        ink_rect_of(g_bsongs[si].artist, 24, ry + 44, &g_font_reg, ax);
                        ink_rect_of(db, 456 - dw, ry + 8, &g_font_reg, dx);
                        if (ir_overlap(tx, dx) || ir_overlap(tx, ax)) errs++;
                        if (ax[3] > ry + LIB_ROW_H - 2) errs++;
                    }
                }
                snprintf(namebuf, sizeof(namebuf), "library rows no overlap at scroll %d (errors=%d)", offs[k], errs);
                lc_ok(errs == 0, namebuf);
                (void)maxs;
            }
        }
        lc_ok(R_lib_seg_dir().x + R_lib_seg_dir().w <= R_lib_seg_all().x, "segmented buttons disjoint");
        lc_ok(R_lib_back().x + R_lib_back().w < 104 && 290 < R_lib_seg_dir().x, "library header title gap OK");
    }

    /* ---- D. settings geometry across many scroll offsets ---- */
    load_settings();
    settings_layout();
    lc_ok(g_set_items[SI_BPCT].kind == SK_INFO, "battery info row present");
    {
        int offs[7] = {0, 23, 173, 617, 1111, 2020, 999999};
        int k, errs_total = 0;
        for (k = 0; k < 7; k++) {
            ui.page = 2;
            ui.set_scroll_y = offs[k];
            {
                int scroll = ui.set_scroll_y;
                int m = set_max_scroll();
                int i, errs = 0;
                if (scroll > m) scroll = m;
                for (i = 0; i < SI_COUNT; i++) {
                    const SetItem *it = &g_set_items[i];
                    int ry = SET_VIEW_TOP + g_set_y[i] - scroll;
                    int rh = set_row_h(i);
                    char vb[64];
                    int L[4], V[4];
                    if (it->group) {
                        int gy = SET_VIEW_TOP + g_set_grp_y[i] - scroll, gb[4];
                        ink_rect_of(it->group, 24, gy + 7, &g_font_reg, gb);
                        if (gb[1] < gy || gb[3] > gy + SET_GRP_H) { if (gy + SET_GRP_H > SET_VIEW_TOP && gy < SET_VIEW_BOT) errs++; }
                    }
                    if (ry + rh <= SET_VIEW_TOP || ry >= SET_VIEW_BOT) continue;
                    set_value_text(i, vb, sizeof(vb));
                    if (it->kind == SK_TOGGLE) {
                        /* switch at x 388..444 */
                        ink_rect_of(it->name, 32, ry + 19, &g_font_reg, L);
                        if (L[2] > 340) L[2] = 340;
                        V[0] = 388; V[1] = ry + (rh - 30) / 2; V[2] = 444; V[3] = V[1] + 30;
                        if (ir_overlap(L, V)) errs++;
                        if (L[3] > ry + rh) errs++;
                    } else if (it->kind == SK_SLIDER) {
                        int tw = measure_text(&g_font_reg, vb);
                        int vx = SET_SLIDER_X1 - tw;
                        ink_rect_of(vb, vx, ry + 10, &g_font_reg, V);
                        ink_rect_of(it->name, 32, ry + 10, &g_font_reg, L);
                        if (L[2] > vx - 16) L[2] = vx - 16;
                        if (ir_overlap(L, V) || V[2] > SET_SLIDER_X1 + 1) errs++;
                        /* label bottom must clear slider knob top (ry+65) */
                        if (L[3] > ry + 60) errs++;
                    } else if (it->kind == SK_ENUM || it->kind == SK_INFO) {
                        int tw = measure_text(&g_font_reg, vb);
                        int vx = (it->kind == SK_ENUM ? 430 : 448) - tw;
                        ink_rect_of(vb, vx, ry + 19, &g_font_reg, V);
                        ink_rect_of(it->name, 32, ry + 19, &g_font_reg, L);
                        if (L[2] > vx - 14) L[2] = vx - 14;
                        if (ir_overlap(L, V) || V[2] > 449) errs++;
                        if (L[3] > ry + rh - 4 || V[3] > ry + rh - 4) errs++;
                        if (it->kind == SK_ENUM && V[2] > 444) errs++;   /* chevron at 446.. */
                    }
                    (void)rh;
                }
                snprintf(namebuf, sizeof(namebuf), "settings rows no overlap at scroll %d (errs=%d)", offs[k], errs);
                lc_ok(errs == 0, namebuf);
                errs_total += errs;
            }
        }
        (void)errs_total;
    }

    /* ---- D2. photo page geometry (v4.1: 视口 480x528 + 独立信息行 + 两行按钮，互不遮挡) ---- */
    {
        const char *labels[6] = {"上一张", "停止播放", "下一张", "旋转270°", "200%", "缩小"};
        Rect btns[6];
        int i, j, errs = 0;
        int L[4], R[4], I[4];
        btns[0] = R_p_prev(); btns[1] = R_p_slide(); btns[2] = R_p_next();
        btns[3] = R_p_rot(); btns[4] = R_p_zoomin(); btns[5] = R_p_zoomout();
        lc_ok(PHOTO_FRAME_W == PANEL_W && PHOTO_VIEW_Y0 + PHOTO_FRAME_H == PHOTO_VIEW_Y1,
              "photo frame 480x528 fills viewport exactly");
        lc_ok(PHOTO_VIEW_Y0 == STATUS_H && PHOTO_VIEW_Y1 <= PHOTO_INFO_Y - 2,
              "photo viewport sits between status bar and info row");
        for (i = 0; i < 6; i++) {
            int t0, b0, th, tw;
            if (btns[i].y < PHOTO_VIEW_Y1 || btns[i].y + btns[i].h > NAV_Y - 6) errs++;
            if (btns[i].x < 8 || btns[i].x + btns[i].w > PANEL_W - 8) errs++;
            for (j = i + 1; j < 6; j++) if (rects_intersect(btns[i], btns[j])) errs++;
            tw = measure_text(&g_font_reg, labels[i]);
            ink_vmetrics(&g_font_reg, labels[i], &t0, &b0);
            th = b0 - t0;
            if (tw > btns[i].w - 12 || th > btns[i].h - 8) errs++;
        }
        snprintf(namebuf, sizeof(namebuf), "photo buttons in bounds, disjoint, labels fit (errs=%d)", errs);
        lc_ok(errs == 0, namebuf);
        /* info row: left count vs right badges, and clear of buttons */
        ink_rect_of("第 6 / 7772 张", 18, PHOTO_INFO_Y, &g_font_reg, L);
        ink_rect_of("旋转90° · 150%", 462 - measure_text(&g_font_reg, "旋转90° · 150%"), PHOTO_INFO_Y, &g_font_reg, R);
        lc_ok(L[1] > PHOTO_VIEW_Y1 + 2 && L[3] < PHOTO_BTN_Y1 - 2, "photo info text between viewport and buttons");
        lc_ok(!ir_overlap(L, R) && R[2] <= 462 && R[3] < PHOTO_BTN_Y1 - 2, "photo info badges clear of count and buttons");
        ink_rect_of("幻灯片中", 462 - measure_text(&g_font_reg, "幻灯片中"), PHOTO_INFO_Y, &g_font_reg, I);
        lc_ok(!ir_overlap(L, I) && I[3] < PHOTO_BTN_Y1 - 2, "photo slide badge clear of count and buttons");
        ink_rect_of("加载中…", 462 - measure_text(&g_font_reg, "加载中…"), PHOTO_INFO_Y, &g_font_reg, I);
        lc_ok(!ir_overlap(L, I) && I[3] < PHOTO_BTN_Y1 - 2, "photo loading badge clear of count and buttons");
        /* photo page renders cleanly with placeholder + info + buttons */
        ui.page = 1;
        ui.photos_total = 7772;
        ui.photo_loaded_idx = -1;
        ui.photo_pending = 0;
        render_photos(buf, &ui, &st);
    }

    /* ---- E. touch gesture regression tests ---- */
    {
        LanState gst;
        PanelUI gui;
        uint64_t base;
        memset(&gui, 0, sizeof(gui));
        memset(&gst, 0, sizeof(gst));
        gst.dur = 200; gst.pos = 20;
        strcpy(gst.state, "stopped");
        gui.page = 2;
        load_settings();
        settings_layout();

        /* E1: vertical drag starting ON a slider row must SCROLL (not move slider) */
        {
            int row_id = SI_VOL;
            int ry = SET_VIEW_TOP + g_set_y[row_id] - 0;
            int vol_before, y_before, sy;
            TouchState t;
            uint64_t t0 = now_ms();
            gui.set_scroll_y = 0;
            vol_before = g_set.vol;
            y_before = gui.set_scroll_y;
            touch_down(&t, &gui, 150, ry + 70, t0);
            {
                int k;
                for (k = 1; k <= 15; k++) {
                    int nr = 0;
                    touch_move(&t, &gui, &gst, 152, ry + 70 - k * 16, t0 + (uint64_t)k * 16, &nr);
                }
            }
            sy = gui.set_scroll_y;
            {
                int nr = 0;
                touch_up(&t, &gui, &gst, t0 + 400, &nr);
            }
            sy = gui.set_scroll_y;
            lc_ok(sy > 150 && g_set.vol == vol_before, "E1 vertical drag on slider row scrolls without changing volume");
        }

        /* E2: horizontal drag on slider row changes slider value */
        {
            int row_id = SI_VOL;
            TouchState t;
            uint64_t t0 = now_ms();
            int vol_before, sy_dummy = 0;
            gui.set_scroll_y = 0;
            load_settings();
            vol_before = g_set.vol;
            {
                int ry = SET_VIEW_TOP + g_set_y[row_id];
                touch_down(&t, &gui, 80, ry + 70, t0);
                touch_move(&t, &gui, &gst, 200, ry + 71, t0 + 40, &sy_dummy);
                touch_move(&t, &gui, &gst, 300, ry + 72, t0 + 80, &sy_dummy);
                touch_up(&t, &gui, &gst, t0 + 90, &sy_dummy);
            }
            lc_ok(g_set.vol != vol_before, "E2 horizontal drag on slider row adjusts value");
        }

        /* E3: fling up (swipe finger up) increases scroll position with inertia */
        {
            int y_after_drag, y_settle, k;
            simulate_drag(&gui, &gst, 220, 600, 220, 320, 100);   /* 280px up in 100ms */
            y_after_drag = gui.set_scroll_y;
            lc_ok(gui.set_vel > 200.0f, "E3 upward fling sets positive scroll velocity");
            for (k = 0; k < 200 && gui.set_vel != 0.0f; k++) panel_step_fling(&gui, 16, 0);
            y_settle = gui.set_scroll_y;
            lc_ok(y_settle > y_after_drag + 60, "E3 inertia continues upward after release");
        }

        /* E4: fling down (finger down) decreases scroll position (抛回上面) */
        {
            int y_after_drag, y_settle, k;
            simulate_drag(&gui, &gst, 220, 300, 220, 620, 100);   /* down fast */
            y_after_drag = gui.set_scroll_y;
            lc_ok(gui.set_vel < -200.0f, "E4 downward fling sets negative scroll velocity");
            for (k = 0; k < 200 && gui.set_vel != 0.0f; k++) panel_step_fling(&gui, 16, 0);
            y_settle = gui.set_scroll_y;
            lc_ok(y_settle < y_after_drag - 20, "E4 downward fling scrolls toward top");
        }

        /* E5: hold finger still then release -> NO accidental fling */
        {
            TouchState t;
            uint64_t t0 = now_ms();
            int nr = 0, yb;
            gui.set_scroll_y = 600;
            touch_down(&t, &gui, 220, 500, t0);
            touch_move(&t, &gui, &gst, 220, 400, t0 + 32, &nr);
            touch_up(&t, &gui, &gst, t0 + 400, &nr);   /* finger held 300ms still before lift */
            yb = gui.set_scroll_y;
            panel_step_fling(&gui, 16, 0);
            lc_ok(gui.set_vel == 0.0f && yb == gui.set_scroll_y, "E5 pause-then-lift does not fling");
        }

        /* E6: bottom nav tabs switch pages, current-tab tap returns to top */
        {
            switch_tab(&gui, 2);   /* settings (already) -> scroll top */
            gui.set_scroll_y = 300;
            {
                TouchState t;
                memset(&t, 0, sizeof(t));
                /* simulate tap on nav item index 0 (播放) then index 3 (设置) */
            }
            handle_tap(&gui, &gst, 60, NAV_Y + 40);   /* tab 0 = 播放 */
            lc_ok(gui.page == 0, "E6 tap bottom nav 播放 switches to player page");
            handle_tap(&gui, &gst, 180, NAV_Y + 40);  /* tab 1 = 曲库 */
            lc_ok(gui.page == 3, "E6 tap bottom nav 曲库 switches to library page");
            handle_tap(&gui, &gst, 300, NAV_Y + 40);  /* tab 2 = 照片 */
            lc_ok(gui.page == 1, "E6 tap bottom nav 照片 switches to photo page");
            handle_tap(&gui, &gst, 420, NAV_Y + 40);  /* tab 3 = 设置 */
            lc_ok(gui.page == 2 && gui.set_scroll_y == 0, "E6 tap bottom nav 设置 switches & resets scroll");
        }

        /* E7: library list drag scrolls, tap on folder/song works */
        {
            switch_tab(&gui, 3);
            simulate_drag(&gui, &gst, 220, 620, 220, 300, 300);
            lc_ok(gui.page == 3, "E7 library drag stays on library page");
            handle_tap(&gui, &gst, 100, LIB_TOP + 40);
            lc_ok(gui.page == 3, "E7 library row tap handled");
        }
        base = 0; (void)base;
    }

    printf("layoutcheck: %d passed, %d failed\n", lc_passes, lc_fails);
    free(buf);
    return lc_fails == 0 ? 0 : 1;
}
#endif /* PANEL_HOST_PREVIEW */

/* =========================== main =========================== */
int main(int argc, char **argv)
{
    const char *preview_path = NULL;
    int preview_page = 0;
    int preview_scroll = 0;
    int i;

    init_paths();
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--preview") == 0 && i + 1 < argc) preview_path = argv[++i];
        else if (strcmp(argv[i], "--page") == 0 && i + 1 < argc) preview_page = atoi(argv[++i]);
        else if (strcmp(argv[i], "--scroll") == 0 && i + 1 < argc) preview_scroll = atoi(argv[++i]);
        else if (strcmp(argv[i], "--layoutcheck") == 0) {
#ifdef PANEL_HOST_PREVIEW
            return run_layoutcheck();
#else
            return 2;
#endif
        }
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: %s [--preview out.bmp [--page 0..3] [--scroll N] | --layoutcheck]\n", argv[0]);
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
        } else if (preview_page == 2) {
            load_settings();
            ui.set_scroll_y = preview_scroll;
        } else if (preview_page == 3) {
            ui.scroll_y = preview_scroll;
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
