/* gpu_overlay.c — Menu overlay composited into MVFG's frame pipeline.
 * Renders premultiplied-alpha RGBA8 to a local canvas, converts to 64KB_R_X
 * tile order, writes to MVFG-allocated buffers via kernel_proc_copyin, and
 * updates the fm_bridge descriptor so MVFG's md_copy_frame picks it up. */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include "gpu_overlay.h"
#include "fm_bridge.h"
#include "cover_art.h"
#include "../third_party/stb_image.h"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"
#include "font_roboto.h"
#include "social_icons.h"
#include "category_icons.h"

extern int kernel_proc_copyout(int pid, intptr_t src, void *dst, size_t len);
extern int kernel_proc_copyin(int pid, void *src, intptr_t dst, size_t len);

static void (*g_ov_log)(const char *, ...);
void ov_set_log(void (*fn)(const char *, ...)) { g_ov_log = fn; }

/* ---- logging ---- */
static int g_ov_fd = -1;
static void ov_flog(const char *fmt, ...) {
    if (g_ov_fd < 0) return;
    char buf[256]; va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 1, fmt, ap); va_end(ap);
    if (n > 0) { buf[n++] = '\n'; write(g_ov_fd, buf, n); }
}

/* ---- game memory access ---- */
static uintptr_t g_base;
static int g_pid;
extern void game_kern_lock(void);
extern void game_kern_unlock(void);
extern int  game_dmap_write(uint64_t va, void *buf, size_t len);
static int grd(uint64_t addr, void *dst, size_t len) {
    game_kern_lock();
    int r = kernel_proc_copyout(g_pid, (intptr_t)addr, dst, len);
    game_kern_unlock();
    return r;
}
static int gwr(uint64_t addr, void *src, size_t len) {
    game_kern_lock();
    int r = kernel_proc_copyin(g_pid, src, (intptr_t)addr, len);
    game_kern_unlock();
    return r;
}
static int gwr_dmap(uint64_t addr, void *src, size_t len) {
    int r = game_dmap_write(addr, src, len);
    if (r) return gwr(addr, src, len);
    return 0;
}

/* ---- 64KB_R_X tile swizzle ---- */
static uint32_t g_dx[128], g_dy[128];
static void tile_init(void) {
    for (uint32_t i = 0; i < 128; i++) {
        g_dx[i] = ((i<<2)&0x0Cu) ^ ((i<<5)&0x380u) ^ ((i<<4)&0x400u) ^ ((i<<6)&0x800u) ^ ((i<<9)&0xA000u);
        g_dy[i] = ((i<<4)&0x70u) ^ ((i<<5)&0xF00u) ^ ((i<<9)&0x1000u) ^ ((i<<8)&0x4000u);
    }
}
static inline uint32_t tile_index(uint32_t x, uint32_t y, uint32_t tw) {
    return ((y >> 7) * tw + (x >> 7)) * FM_TILE_TEXELS + ((g_dx[x & 127] ^ g_dy[y & 127]) >> 2);
}

/* ---- minimal 8x8 font (ASCII 32-122) ---- */
static const uint8_t g_font[][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* ' ' */
    {0x18,0x18,0x18,0x18,0x18,0x00,0x18,0x00}, /* '!' */
    {0x6c,0x6c,0x00,0x00,0x00,0x00,0x00,0x00}, /* '"' */
    {0x6c,0xfe,0x6c,0x6c,0xfe,0x6c,0x00,0x00}, /* '#' */
    {0x18,0x7e,0x58,0x7c,0x1a,0x7e,0x18,0x00}, /* '$' */
    {0x62,0x64,0x08,0x10,0x26,0x46,0x00,0x00}, /* '%' */
    {0x38,0x6c,0x38,0x76,0xdc,0xcc,0x76,0x00}, /* '&' */
    {0x18,0x18,0x00,0x00,0x00,0x00,0x00,0x00}, /* '\'' */
    {0x0c,0x18,0x30,0x30,0x30,0x18,0x0c,0x00}, /* '(' */
    {0x30,0x18,0x0c,0x0c,0x0c,0x18,0x30,0x00}, /* ')' */
    {0x00,0x66,0x3c,0xff,0x3c,0x66,0x00,0x00}, /* '*' */
    {0x00,0x18,0x18,0x7e,0x18,0x18,0x00,0x00}, /* '+' */
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x30}, /* ',' */
    {0x00,0x00,0x00,0x7e,0x00,0x00,0x00,0x00}, /* '-' */
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00}, /* '.' */
    {0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x00}, /* '/' */
    {0x7c,0xc6,0xce,0xd6,0xe6,0xc6,0x7c,0x00}, /* '0' */
    {0x18,0x38,0x18,0x18,0x18,0x18,0x7e,0x00}, /* '1' */
    {0x7c,0xc6,0x06,0x1c,0x30,0x66,0xfe,0x00}, /* '2' */
    {0x7c,0xc6,0x06,0x3c,0x06,0xc6,0x7c,0x00}, /* '3' */
    {0x0c,0x1c,0x3c,0x6c,0xfe,0x0c,0x0c,0x00}, /* '4' */
    {0xfe,0xc0,0xfc,0x06,0x06,0xc6,0x7c,0x00}, /* '5' */
    {0x3c,0x60,0xc0,0xfc,0xc6,0xc6,0x7c,0x00}, /* '6' */
    {0xfe,0xc6,0x0c,0x18,0x30,0x30,0x30,0x00}, /* '7' */
    {0x7c,0xc6,0xc6,0x7c,0xc6,0xc6,0x7c,0x00}, /* '8' */
    {0x7c,0xc6,0xc6,0x7e,0x06,0x0c,0x78,0x00}, /* '9' */
    {0x00,0x18,0x18,0x00,0x18,0x18,0x00,0x00}, /* ':' */
    {0x00,0x18,0x18,0x00,0x18,0x18,0x30,0x00}, /* ';' */
    {0x0c,0x18,0x30,0x60,0x30,0x18,0x0c,0x00}, /* '<' */
    {0x00,0x00,0x7e,0x00,0x7e,0x00,0x00,0x00}, /* '=' */
    {0x60,0x30,0x18,0x0c,0x18,0x30,0x60,0x00}, /* '>' */
    {0x7c,0xc6,0x0c,0x18,0x18,0x00,0x18,0x00}, /* '?' */
    {0x7c,0xc6,0xde,0xde,0xde,0xc0,0x7c,0x00}, /* '@' */
    {0x38,0x6c,0xc6,0xfe,0xc6,0xc6,0xc6,0x00}, /* 'A' */
    {0xfc,0xc6,0xc6,0xfc,0xc6,0xc6,0xfc,0x00}, /* 'B' */
    {0x7c,0xc6,0xc0,0xc0,0xc0,0xc6,0x7c,0x00}, /* 'C' */
    {0xf8,0xcc,0xc6,0xc6,0xc6,0xcc,0xf8,0x00}, /* 'D' */
    {0xfe,0xc0,0xc0,0xf8,0xc0,0xc0,0xfe,0x00}, /* 'E' */
    {0xfe,0xc0,0xc0,0xf8,0xc0,0xc0,0xc0,0x00}, /* 'F' */
    {0x7c,0xc6,0xc0,0xce,0xc6,0xc6,0x7e,0x00}, /* 'G' */
    {0xc6,0xc6,0xc6,0xfe,0xc6,0xc6,0xc6,0x00}, /* 'H' */
    {0x7e,0x18,0x18,0x18,0x18,0x18,0x7e,0x00}, /* 'I' */
    {0x1e,0x06,0x06,0x06,0xc6,0xc6,0x7c,0x00}, /* 'J' */
    {0xc6,0xcc,0xd8,0xf0,0xd8,0xcc,0xc6,0x00}, /* 'K' */
    {0xc0,0xc0,0xc0,0xc0,0xc0,0xc0,0xfe,0x00}, /* 'L' */
    {0xc6,0xee,0xfe,0xd6,0xc6,0xc6,0xc6,0x00}, /* 'M' */
    {0xc6,0xe6,0xf6,0xde,0xce,0xc6,0xc6,0x00}, /* 'N' */
    {0x7c,0xc6,0xc6,0xc6,0xc6,0xc6,0x7c,0x00}, /* 'O' */
    {0xfc,0xc6,0xc6,0xfc,0xc0,0xc0,0xc0,0x00}, /* 'P' */
    {0x7c,0xc6,0xc6,0xc6,0xd6,0xcc,0x76,0x00}, /* 'Q' */
    {0xfc,0xc6,0xc6,0xfc,0xd8,0xcc,0xc6,0x00}, /* 'R' */
    {0x7c,0xc6,0xc0,0x7c,0x06,0xc6,0x7c,0x00}, /* 'S' */
    {0x7e,0x18,0x18,0x18,0x18,0x18,0x18,0x00}, /* 'T' */
    {0xc6,0xc6,0xc6,0xc6,0xc6,0xc6,0x7c,0x00}, /* 'U' */
    {0xc6,0xc6,0xc6,0xc6,0x6c,0x38,0x10,0x00}, /* 'V' */
    {0xc6,0xc6,0xc6,0xd6,0xfe,0xee,0xc6,0x00}, /* 'W' */
    {0xc6,0x6c,0x38,0x38,0x6c,0xc6,0xc6,0x00}, /* 'X' */
    {0x66,0x66,0x66,0x3c,0x18,0x18,0x18,0x00}, /* 'Y' */
    {0xfe,0x06,0x0c,0x18,0x30,0x60,0xfe,0x00}, /* 'Z' */
    {0x3c,0x30,0x30,0x30,0x30,0x30,0x3c,0x00}, /* '[' */
    {0x80,0x40,0x20,0x10,0x08,0x04,0x02,0x00}, /* '\\' */
    {0x3c,0x0c,0x0c,0x0c,0x0c,0x0c,0x3c,0x00}, /* ']' */
    {0x10,0x38,0x6c,0xc6,0x00,0x00,0x00,0x00}, /* '^' */
    {0x00,0x00,0x00,0x00,0x00,0x00,0xfe,0x00}, /* '_' */
    {0x30,0x18,0x0c,0x00,0x00,0x00,0x00,0x00}, /* '`' */
    {0x00,0x00,0x7c,0x06,0x7e,0xc6,0x7e,0x00}, /* 'a' */
    {0xc0,0xc0,0xfc,0xc6,0xc6,0xc6,0xfc,0x00}, /* 'b' */
    {0x00,0x00,0x7c,0xc6,0xc0,0xc6,0x7c,0x00}, /* 'c' */
    {0x06,0x06,0x7e,0xc6,0xc6,0xc6,0x7e,0x00}, /* 'd' */
    {0x00,0x00,0x7c,0xc6,0xfe,0xc0,0x7c,0x00}, /* 'e' */
    {0x1c,0x36,0x30,0x78,0x30,0x30,0x30,0x00}, /* 'f' */
    {0x00,0x00,0x7e,0xc6,0xc6,0x7e,0x06,0x7c}, /* 'g' */
    {0xc0,0xc0,0xfc,0xc6,0xc6,0xc6,0xc6,0x00}, /* 'h' */
    {0x18,0x00,0x38,0x18,0x18,0x18,0x3c,0x00}, /* 'i' */
    {0x06,0x00,0x0e,0x06,0x06,0xc6,0x7c,0x00}, /* 'j' */
    {0xc0,0xc0,0xcc,0xd8,0xf0,0xd8,0xcc,0x00}, /* 'k' */
    {0x38,0x18,0x18,0x18,0x18,0x18,0x3c,0x00}, /* 'l' */
    {0x00,0x00,0xcc,0xfe,0xd6,0xc6,0xc6,0x00}, /* 'm' */
    {0x00,0x00,0xfc,0xc6,0xc6,0xc6,0xc6,0x00}, /* 'n' */
    {0x00,0x00,0x7c,0xc6,0xc6,0xc6,0x7c,0x00}, /* 'o' */
    {0x00,0x00,0xfc,0xc6,0xc6,0xfc,0xc0,0xc0}, /* 'p' */
    {0x00,0x00,0x7e,0xc6,0xc6,0x7e,0x06,0x06}, /* 'q' */
    {0x00,0x00,0xdc,0xe6,0xc0,0xc0,0xc0,0x00}, /* 'r' */
    {0x00,0x00,0x7e,0xc0,0x7c,0x06,0xfc,0x00}, /* 's' */
    {0x30,0x30,0x7c,0x30,0x30,0x36,0x1c,0x00}, /* 't' */
    {0x00,0x00,0xc6,0xc6,0xc6,0xc6,0x7e,0x00}, /* 'u' */
    {0x00,0x00,0xc6,0xc6,0xc6,0x6c,0x38,0x00}, /* 'v' */
    {0x00,0x00,0xc6,0xc6,0xd6,0xfe,0x6c,0x00}, /* 'w' */
    {0x00,0x00,0xc6,0x6c,0x38,0x6c,0xc6,0x00}, /* 'x' */
    {0x00,0x00,0xc6,0xc6,0xc6,0x7e,0x06,0x7c}, /* 'y' */
    {0x00,0x00,0xfe,0x0c,0x38,0x60,0xfe,0x00}, /* 'z' */
};

/* ---- canvas: premultiplied RGBA8 ---- */
#define OV_TW FM_MAX_TW
#define OV_TH FM_MAX_TH
#define OV_W  (OV_TW * 128u)   /* 512 */
#define OV_H  (OV_TH * 128u)   /* 1024 */

static uint32_t g_canvas[OV_W * OV_H];

static inline uint32_t premul(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (!a) return 0;
    if (a == 255) return r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
    return ((uint32_t)(r * a / 255))
         | ((uint32_t)(g * a / 255) << 8)
         | ((uint32_t)(b * a / 255) << 16)
         | ((uint32_t)a << 24);
}

static void canvas_clear(uint32_t pm_color) {
    for (uint32_t i = 0; i < OV_W * OV_H; i++) g_canvas[i] = pm_color;
}

static int g_clip_x0, g_clip_y0, g_clip_x1 = OV_W, g_clip_y1 = OV_H;

static inline void canvas_pixel(int x, int y, uint32_t pm_color) {
    if (x >= g_clip_x0 && x < g_clip_x1 && y >= g_clip_y0 && y < g_clip_y1)
        g_canvas[y * OV_W + x] = pm_color;
}

static void canvas_set_clip(int x0, int y0, int x1, int y1) {
    g_clip_x0 = x0 < 0 ? 0 : x0;
    g_clip_y0 = y0 < 0 ? 0 : y0;
    g_clip_x1 = x1 > (int)OV_W ? (int)OV_W : x1;
    g_clip_y1 = y1 > (int)OV_H ? (int)OV_H : y1;
}

static void canvas_reset_clip(void) {
    g_clip_x0 = 0; g_clip_y0 = 0;
    g_clip_x1 = OV_W; g_clip_y1 = OV_H;
}

static void canvas_rect(int x0, int y0, int w, int h, uint32_t pm_color) {
    for (int y = y0; y < y0 + h; y++)
        for (int x = x0; x < x0 + w; x++)
            canvas_pixel(x, y, pm_color);
}

static void canvas_char(char ch, int cx, int cy, uint32_t pm_color, int scale) {
    if (ch < 32 || ch > 'z') return;
    const uint8_t *glyph = g_font[ch - 32];
    for (int row = 0; row < 8; row++) {
        uint8_t bits = glyph[row];
        for (int col = 0; col < 8; col++) {
            if (bits & (0x80 >> col))
                for (int sy = 0; sy < scale; sy++)
                    for (int sx = 0; sx < scale; sx++)
                        canvas_pixel(cx + col*scale + sx, cy + row*scale + sy, pm_color);
        }
    }
}

static void canvas_string(const char *s, int x0, int y0, uint32_t pm_color, int scale) {
    int cx = x0, cy = y0;
    int cw = 8 * scale + scale;
    int ch = 8 * scale + 2 * scale;
    while (*s) {
        if (*s == '\n') { cy += ch; cx = x0; s++; continue; }
        canvas_char(*s, cx, cy, pm_color, scale);
        cx += cw;
        s++;
    }
}

static int string_width(const char *s, int scale) {
    int w = 0;
    while (*s && *s != '\n') { w += 8 * scale + scale; s++; }
    return w;
}

static void canvas_hline(int x, int y, int w, int thick, uint32_t pm_color) {
    for (int t = 0; t < thick; t++)
        for (int i = 0; i < w; i++)
            canvas_pixel(x + i, y + t, pm_color);
}

static void canvas_rect_rounded(int x0, int y0, int w, int h, int r, uint32_t pm_color) {
    for (int y = y0; y < y0 + h; y++) {
        for (int x = x0; x < x0 + w; x++) {
            int dx = 0, dy = 0;
            if (x - x0 < r && y - y0 < r)
                { dx = r - (x - x0); dy = r - (y - y0); }
            else if (x0 + w - 1 - x < r && y - y0 < r)
                { dx = r - (x0 + w - 1 - x); dy = r - (y - y0); }
            else if (x - x0 < r && y0 + h - 1 - y < r)
                { dx = r - (x - x0); dy = r - (y0 + h - 1 - y); }
            else if (x0 + w - 1 - x < r && y0 + h - 1 - y < r)
                { dx = r - (x0 + w - 1 - x); dy = r - (y0 + h - 1 - y); }
            if (dx * dx + dy * dy > r * r) continue;
            canvas_pixel(x, y, pm_color);
        }
    }
}

static void canvas_circle(int cx, int cy, int r, uint32_t pm_color) {
    for (int y = cy - r; y <= cy + r; y++)
        for (int x = cx - r; x <= cx + r; x++)
            if ((x-cx)*(x-cx) + (y-cy)*(y-cy) <= r*r)
                canvas_pixel(x, y, pm_color);
}

static void canvas_ring(int cx, int cy, int r, int thick, uint32_t pm_color) {
    int ro2 = r * r, ri2 = (r - thick) * (r - thick);
    for (int y = cy - r; y <= cy + r; y++)
        for (int x = cx - r; x <= cx + r; x++) {
            int d2 = (x-cx)*(x-cx) + (y-cy)*(y-cy);
            if (d2 <= ro2 && d2 >= ri2) canvas_pixel(x, y, pm_color);
        }
}

static void canvas_string_center(const char *s, int cx, int y, uint32_t pm_color, int scale) {
    int w = string_width(s, scale);
    canvas_string(s, cx - w / 2, y, pm_color, scale);
}

static void canvas_blit(const uint32_t *src, int sw, int sh, int dx, int dy) {
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            uint32_t px = src[y * sw + x];
            if (px >> 24)
                canvas_pixel(dx + x, dy + y, premul(px & 0xFF, (px>>8)&0xFF, (px>>16)&0xFF, (px>>24)&0xFF));
        }
}

static void canvas_blit_rounded(const uint32_t *src, int sw, int sh, int dx, int dy, int r) {
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            int cx2 = 0, cy2 = 0;
            if (x < r && y < r) { cx2 = r - x; cy2 = r - y; }
            else if (sw - 1 - x < r && y < r) { cx2 = r - (sw - 1 - x); cy2 = r - y; }
            else if (x < r && sh - 1 - y < r) { cx2 = r - x; cy2 = r - (sh - 1 - y); }
            else if (sw - 1 - x < r && sh - 1 - y < r) { cx2 = r - (sw - 1 - x); cy2 = r - (sh - 1 - y); }
            if (cx2 * cx2 + cy2 * cy2 > r * r) continue;
            uint32_t px = src[y * sw + x];
            if (px >> 24)
                canvas_pixel(dx + x, dy + y, premul(px & 0xFF, (px>>8)&0xFF, (px>>16)&0xFF, (px>>24)&0xFF));
        }
}

/* ---- TrueType font renderer ---- */
#define FONT_SIZES 4
#define FONT_FIRST 32
#define FONT_LAST  126
#define FONT_NGLYPHS (FONT_LAST - FONT_FIRST + 1)
static stbtt_fontinfo g_stfont;
static int g_font_ok;

struct font_glyph {
    uint8_t *bitmap;
    int w, h, xoff, yoff, advance;
};

static struct {
    float size;
    float scale;
    int ascent;
    struct font_glyph glyphs[FONT_NGLYPHS];
    int ready;
} g_fcache[FONT_SIZES];

static const float g_font_sizes[FONT_SIZES] = {28.0f, 36.0f, 46.0f, 58.0f};

static void font_init_cache(int idx) {
    if (g_fcache[idx].ready || !g_font_ok) return;
    float sz = g_font_sizes[idx];
    float sc = stbtt_ScaleForPixelHeight(&g_stfont, sz);
    g_fcache[idx].size = sz;
    g_fcache[idx].scale = sc;
    int asc, desc, gap;
    stbtt_GetFontVMetrics(&g_stfont, &asc, &desc, &gap);
    g_fcache[idx].ascent = (int)(asc * sc + 0.5f);
    for (int i = 0; i < FONT_NGLYPHS; i++) {
        int ch = FONT_FIRST + i;
        int w, h, xo, yo;
        uint8_t *bm = stbtt_GetCodepointBitmap(&g_stfont, 0, sc, ch, &w, &h, &xo, &yo);
        g_fcache[idx].glyphs[i].bitmap = bm;
        g_fcache[idx].glyphs[i].w = w;
        g_fcache[idx].glyphs[i].h = h;
        g_fcache[idx].glyphs[i].xoff = xo;
        g_fcache[idx].glyphs[i].yoff = yo;
        int adv, lsb;
        stbtt_GetCodepointHMetrics(&g_stfont, ch, &adv, &lsb);
        g_fcache[idx].glyphs[i].advance = (int)(adv * sc + 0.5f);
    }
    g_fcache[idx].ready = 1;
}

static void font_init(void) {
    if (g_font_ok) return;
    if (!stbtt_InitFont(&g_stfont, g_font_roboto, 0)) return;
    g_font_ok = 1;
    for (int i = 0; i < FONT_SIZES; i++) font_init_cache(i);
}

static int font_idx(int size) {
    if (size <= 0) size = 1;
    if (size > 3) size = 3;
    return size - 1;
}

static void font_string(const char *s, int x0, int y0, uint32_t pm_color, int size) {
    if (!g_font_ok) { canvas_string(s, x0, y0, pm_color, size > 2 ? 3 : size); return; }
    int fi = font_idx(size);
    int cx = x0;
    int baseline = y0 + g_fcache[fi].ascent;
    uint8_t pa = pm_color >> 24;
    if (!pa) pa = 255;
    uint8_t sr = (uint8_t)((pm_color & 0xFF) * 255u / pa);
    uint8_t sg = (uint8_t)(((pm_color >> 8) & 0xFF) * 255u / pa);
    uint8_t sb = (uint8_t)(((pm_color >> 16) & 0xFF) * 255u / pa);
    while (*s) {
        int ch = (unsigned char)*s++;
        if (ch < FONT_FIRST || ch > FONT_LAST) { cx += g_fcache[fi].glyphs[0].advance; continue; }
        struct font_glyph *gl = &g_fcache[fi].glyphs[ch - FONT_FIRST];
        if (gl->bitmap) {
            for (int gy = 0; gy < gl->h; gy++) {
                int py = baseline + gl->yoff + gy;
                for (int gx = 0; gx < gl->w; gx++) {
                    uint8_t a8 = gl->bitmap[gy * gl->w + gx];
                    if (!a8) continue;
                    uint8_t a = (uint8_t)((uint32_t)a8 * pa / 255u);
                    canvas_pixel(cx + gl->xoff + gx, py, premul(sr, sg, sb, a));
                }
            }
        }
        cx += gl->advance;
        if (*s) {
            int kern = stbtt_GetCodepointKernAdvance(&g_stfont, ch, (unsigned char)*s);
            cx += (int)(kern * g_fcache[fi].scale + 0.5f);
        }
    }
}

static int font_width(const char *s, int size) {
    if (!g_font_ok) return string_width(s, size > 2 ? 3 : size);
    int fi = font_idx(size);
    int w = 0;
    while (*s) {
        int ch = (unsigned char)*s++;
        if (ch < FONT_FIRST || ch > FONT_LAST) { w += g_fcache[fi].glyphs[0].advance; continue; }
        w += g_fcache[fi].glyphs[ch - FONT_FIRST].advance;
        if (*s) {
            int kern = stbtt_GetCodepointKernAdvance(&g_stfont, ch, (unsigned char)*s);
            w += (int)(kern * g_fcache[fi].scale + 0.5f);
        }
    }
    return w;
}

static void font_string_sp(const char *s, int x0, int y0, uint32_t pm_color, int size, int sp) {
    if (!sp) { font_string(s, x0, y0, pm_color, size); return; }
    if (!g_font_ok) { canvas_string(s, x0, y0, pm_color, size > 2 ? 3 : size); return; }
    int fi = font_idx(size);
    int cx = x0;
    int baseline = y0 + g_fcache[fi].ascent;
    uint8_t pa = pm_color >> 24;
    if (!pa) pa = 255;
    uint8_t sr = (uint8_t)((pm_color & 0xFF) * 255u / pa);
    uint8_t sg = (uint8_t)(((pm_color >> 8) & 0xFF) * 255u / pa);
    uint8_t sb = (uint8_t)(((pm_color >> 16) & 0xFF) * 255u / pa);
    while (*s) {
        int ch = (unsigned char)*s++;
        if (ch < FONT_FIRST || ch > FONT_LAST) { cx += g_fcache[fi].glyphs[0].advance + sp; continue; }
        struct font_glyph *gl = &g_fcache[fi].glyphs[ch - FONT_FIRST];
        if (gl->bitmap) {
            for (int gy = 0; gy < gl->h; gy++) {
                int py = baseline + gl->yoff + gy;
                for (int gx = 0; gx < gl->w; gx++) {
                    uint8_t a8 = gl->bitmap[gy * gl->w + gx];
                    if (!a8) continue;
                    uint8_t a = (uint8_t)((uint32_t)a8 * pa / 255u);
                    canvas_pixel(cx + gl->xoff + gx, py, premul(sr, sg, sb, a));
                }
            }
        }
        cx += gl->advance + sp;
        if (*s) {
            int kern = stbtt_GetCodepointKernAdvance(&g_stfont, ch, (unsigned char)*s);
            cx += (int)(kern * g_fcache[fi].scale + 0.5f);
        }
    }
}

static int font_width_sp(const char *s, int size, int sp) {
    if (!sp) return font_width(s, size);
    if (!g_font_ok) return string_width(s, size > 2 ? 3 : size);
    int fi = font_idx(size);
    int w = 0;
    while (*s) {
        int ch = (unsigned char)*s++;
        if (ch < FONT_FIRST || ch > FONT_LAST) { w += g_fcache[fi].glyphs[0].advance + sp; continue; }
        w += g_fcache[fi].glyphs[ch - FONT_FIRST].advance + sp;
        if (*s) {
            int kern = stbtt_GetCodepointKernAdvance(&g_stfont, ch, (unsigned char)*s);
            w += (int)(kern * g_fcache[fi].scale + 0.5f);
        }
    }
    return w;
}

static void str_caps(char *dst, const char *src, int dstsz) {
    int i = 0;
    while (i < dstsz - 1 && src[i]) {
        char c = src[i];
        if (c >= 'a' && c <= 'z') c -= 32;
        dst[i] = c; i++;
    }
    dst[i] = 0;
}

static void font_string_center(const char *s, int cx, int y, uint32_t pm_color, int size) {
    int w = font_width(s, size);
    font_string(s, cx - w / 2, y, pm_color, size);
}

static void font_string_center_sp(const char *s, int cx, int y, uint32_t pm_color, int size, int sp) {
    int w = font_width_sp(s, size, sp);
    font_string_sp(s, cx - w / 2, y, pm_color, size, sp);
}

static int font_height(int size) {
    if (!g_font_ok) return 8 * (size > 2 ? 3 : size);
    int fi = font_idx(size);
    return (int)g_fcache[fi].size;
}

/* ---- tile-order conversion ---- */
static uint32_t *g_local_col;
static uint8_t  *g_local_alpha;

static void tile_convert_hdr(const uint32_t *canvas, uint32_t *col, uint8_t *alpha,
                             uint32_t w, uint32_t h) {
    uint32_t tw = w / 128u;
    uint32_t ntexels = (w / 128u) * (h / 128u) * FM_TILE_TEXELS;
    memset(col, 0, ntexels * 4u);
    memset(alpha, 0, ntexels);
    for (uint32_t y = 0; y < h; y++) {
        const uint32_t *row = canvas + (size_t)y * w;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t px = row[x];
            if (!px) continue;
            uint32_t idx = tile_index(x, y, tw);
            uint32_t r = px & 0xFF;
            uint32_t g = (px >> 8) & 0xFF;
            uint32_t b = (px >> 16) & 0xFF;
            uint32_t a = (px >> 24) & 0xFF;
            uint32_t r10 = (r << 2) | (r >> 6);
            uint32_t g10 = (g << 2) | (g >> 6);
            uint32_t b10 = (b << 2) | (b >> 6);
            col[idx] = r10 | (g10 << 10) | (b10 << 20) | 0xC0000000u;
            alpha[idx] = (uint8_t)a;
        }
    }
}

static void tile_convert_sdr(const uint32_t *canvas, uint32_t *col, uint8_t *alpha,
                             uint32_t w, uint32_t h) {
    uint32_t tw = w / 128u;
    uint32_t ntexels = (w / 128u) * (h / 128u) * FM_TILE_TEXELS;
    memset(col, 0, ntexels * 4u);
    memset(alpha, 0, ntexels);
    for (uint32_t y = 0; y < h; y++) {
        const uint32_t *row = canvas + (size_t)y * w;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t px = row[x];
            if (!px) continue;
            uint32_t idx = tile_index(x, y, tw);
            col[idx] = px;
            alpha[idx] = (uint8_t)((px >> 24) & 0xFF);
        }
    }
}

/* ---- bridge state ---- */
#define FM_TX0 1u
#define FM_TY0 4u

static int g_ov_inited;
static volatile int g_ov_visible;
static char g_ov_text[512];
static uint64_t g_bridge_addr;
static uint64_t g_buf_va[2];
static uint64_t g_buf_bytes;
static int g_bridge_ok;
static int g_front;
static uint64_t g_fm_seq;
static uint32_t g_col_bytes;
static int g_hdr_mode = -1; /* -1 = probe, 0 = SDR, 1 = HDR */
static int g_hdr_probe_count;

void ov_reload_icons(void);
void ov_init(uintptr_t eboot_base, int game_pid) {
    g_base = eboot_base;
    g_pid = game_pid;
    g_bridge_addr = eboot_base + FM_BRIDGE_OFF;
    g_ov_fd = open("/data/gta6-fm/ov_diag.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    ov_flog("ov_init: bridge=%llx pid=%d", (unsigned long long)g_bridge_addr, g_pid);
    tile_init();
    g_col_bytes = OV_TW * OV_TH * FM_TILE_TEXELS * 4u;
    uint32_t alpha_bytes = OV_TW * OV_TH * FM_TILE_TEXELS;
    g_local_col = (uint32_t *)malloc(g_col_bytes);
    g_local_alpha = (uint8_t *)malloc(alpha_bytes);
    if (g_local_col) memset(g_local_col, 0, g_col_bytes);
    if (g_local_alpha) memset(g_local_alpha, 0, alpha_bytes);
    font_init();
    ov_reload_icons();
    g_ov_inited = 1;
}

void ov_diag(const char *msg) { ov_flog("%s", msg); }

void ov_set_text(const char *text) {
    if (!text) { g_ov_text[0] = 0; return; }
    int i = 0;
    while (i < 511 && text[i]) { g_ov_text[i] = text[i]; i++; }
    g_ov_text[i] = 0;
}

static struct ov_menu_item g_items[OV_MAX_ITEMS];
static int g_item_count;
static int g_sel_index;
static char g_np_station[64];
static char g_np_track[128];

void ov_set_menu_data(const struct ov_menu_item *items, int count, int sel) {
    if (count > OV_MAX_ITEMS) count = OV_MAX_ITEMS;
    g_item_count = count;
    g_sel_index = sel;
    for (int i = 0; i < count; i++) g_items[i] = items[i];
}

void ov_set_now_playing(const char *station, const char *track) {
    if (station) { strncpy(g_np_station, station, 63); g_np_station[63] = 0; }
    else g_np_station[0] = 0;
    if (track) { strncpy(g_np_track, track, 127); g_np_track[127] = 0; }
    else g_np_track[0] = 0;
}

static char g_browse_titles[OV_MAX_BROWSE][48];
static int g_browse_count;
static int g_browse_sel;
static int g_browse_total;
static float g_browse_scroll_y;
static int g_browse_prev_sel;
static char g_browse_header[48];
static int g_browse_playing = -1;

static int g_tab = OV_TAB_FOLDERS;
static int g_about_open;
static struct ov_folder g_folders[OV_MAX_FOLDERS];
static int g_folder_count;
static int g_folder_sel;
static int g_np_elapsed, g_np_total;
static int g_widget_on;
static uint32_t g_widget_frame;
static uint32_t g_frame;

void ov_set_browse(const char titles[][48], int count, int sel, int total, const char *header) {
    if (count > OV_MAX_BROWSE) count = OV_MAX_BROWSE;
    g_browse_count = count;
    g_browse_sel = sel;
    g_browse_total = total;
    for (int i = 0; i < count; i++) {
        strncpy(g_browse_titles[i], titles[i], 47);
        g_browse_titles[i][47] = 0;
    }
    if (header) { strncpy(g_browse_header, header, 47); g_browse_header[47] = 0; }
    else g_browse_header[0] = 0;
}

void ov_set_browse_playing(int playing_idx) { g_browse_playing = playing_idx; }

void ov_set_tab(int tab) { if (tab >= 0 && tab < OV_TAB_COUNT) g_tab = tab; }
int  ov_get_tab(void) { return g_tab; }
void ov_set_about(int open) { g_about_open = open; }
int  ov_get_about(void) { return g_about_open; }

void ov_set_folders(const struct ov_folder *folders, int count, int sel) {
    if (count > OV_MAX_FOLDERS) count = OV_MAX_FOLDERS;
    g_folder_count = count;
    g_folder_sel = sel;
    for (int i = 0; i < count; i++) g_folders[i] = folders[i];
}

void ov_set_widget(int on) {
    g_widget_on = on;
    if (!on && !g_ov_visible && g_bridge_ok && g_ov_inited) {
        canvas_clear(0);
        uint32_t alpha_bytes = OV_TW * OV_TH * FM_TILE_TEXELS;
        tile_convert_hdr(g_canvas, g_local_col, g_local_alpha, OV_W, OV_H);
        int back = 1 - g_front;
        gwr(g_buf_va[back], g_local_col, g_col_bytes);
        gwr(g_buf_va[back] + FM_COL_BYTES, g_local_alpha, alpha_bytes);
        uint32_t zero = 0;
        gwr(g_bridge_addr + __builtin_offsetof(struct fm_bridge, fm_active), &zero, 4);
    }
}
int  ov_get_widget(void) { return g_widget_on; }

void ov_set_now_playing_time(int elapsed_s, int total_s) {
    g_np_elapsed = elapsed_s;
    g_np_total = total_s;
}

/* ---- theme system (file-based, style-driven) ---- */
#define RGBA(r,g,b,a) ((uint32_t)(r)|((uint32_t)(g)<<8)|((uint32_t)(b)<<16)|((uint32_t)(a)<<24))

enum {
    OV_STYLE_STANDARD = 0,
    OV_STYLE_COMPACT,
    OV_STYLE_DEVICE,
    OV_STYLE_BAR,
    OV_STYLE_VINYL,
    OV_STYLE_MINIMAL,
};

struct ov_theme {
    char name[32];
    uint32_t panel, accent, sel_bg, title, label, value;
    uint32_t sel_label, sel_value, divider, np_label, np_text, np_dim, credit;
    int corner_r, top_stripe, style, eq_bars;
};

static struct ov_theme g_themes[OV_MAX_THEMES];
static int g_theme_count;
static int g_theme;

static void init_default_theme(void) {
    struct ov_theme *t = &g_themes[0];
    memset(t, 0, sizeof *t);
    strncpy(t->name, "Vice Neon", 31);
    t->panel     = RGBA(14,10,32,255);
    t->accent    = RGBA(230,50,130,255);
    t->sel_bg    = RGBA(50,20,60,255);
    t->title     = RGBA(255,255,255,255);
    t->label     = RGBA(160,155,185,255);
    t->value     = RGBA(230,230,240,255);
    t->sel_label = RGBA(255,255,255,255);
    t->sel_value = RGBA(255,80,160,255);
    t->divider   = RGBA(50,40,80,255);
    t->np_label  = RGBA(230,50,130,255);
    t->np_text   = RGBA(190,185,210,255);
    t->np_dim    = RGBA(140,135,165,255);
    t->credit    = RGBA(80,75,110,255);
    t->corner_r  = 14;
    t->top_stripe = 1;
    t->style     = OV_STYLE_STANDARD;
    g_theme_count = 1;
}

static int parse_rgba(const char *s, uint32_t *out) {
    int r, g, b, a;
    if (sscanf(s, "%d,%d,%d,%d", &r, &g, &b, &a) != 4) return 0;
    *out = RGBA(r & 0xFF, g & 0xFF, b & 0xFF, a & 0xFF);
    return 1;
}

static int parse_style(const char *s) {
    if (!strcmp(s, "compact"))  return OV_STYLE_COMPACT;
    if (!strcmp(s, "device"))   return OV_STYLE_DEVICE;
    if (!strcmp(s, "bar"))      return OV_STYLE_BAR;
    if (!strcmp(s, "vinyl"))    return OV_STYLE_VINYL;
    if (!strcmp(s, "minimal"))  return OV_STYLE_MINIMAL;
    return OV_STYLE_STANDARD;
}

static void load_theme_file(const char *path) {
    if (g_theme_count >= OV_MAX_THEMES) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    struct ov_theme t = g_themes[0];
    t.name[0] = 0;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *nl = strchr(line, '\n'); if (nl) *nl = 0;
        char *cr = strchr(line, '\r'); if (cr) *cr = 0;
        if (line[0] == '#' || line[0] == 0) continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = line, *val = eq + 1;
        if (!strcmp(key, "name"))           { strncpy(t.name, val, 31); t.name[31] = 0; }
        else if (!strcmp(key, "panel"))     parse_rgba(val, &t.panel);
        else if (!strcmp(key, "accent"))    parse_rgba(val, &t.accent);
        else if (!strcmp(key, "sel_bg"))    parse_rgba(val, &t.sel_bg);
        else if (!strcmp(key, "title"))     parse_rgba(val, &t.title);
        else if (!strcmp(key, "label"))     parse_rgba(val, &t.label);
        else if (!strcmp(key, "value"))     parse_rgba(val, &t.value);
        else if (!strcmp(key, "sel_label")) parse_rgba(val, &t.sel_label);
        else if (!strcmp(key, "sel_value")) parse_rgba(val, &t.sel_value);
        else if (!strcmp(key, "divider"))   parse_rgba(val, &t.divider);
        else if (!strcmp(key, "np_label"))  parse_rgba(val, &t.np_label);
        else if (!strcmp(key, "np_text"))   parse_rgba(val, &t.np_text);
        else if (!strcmp(key, "np_dim"))    parse_rgba(val, &t.np_dim);
        else if (!strcmp(key, "credit"))    parse_rgba(val, &t.credit);
        else if (!strcmp(key, "corner"))    t.corner_r = atoi(val);
        else if (!strcmp(key, "stripe"))    t.top_stripe = atoi(val);
        else if (!strcmp(key, "style"))     t.style = parse_style(val);
        else if (!strcmp(key, "eq_bars"))   t.eq_bars = atoi(val);
    }
    fclose(f);
    if (t.name[0]) {
        g_themes[g_theme_count++] = t;
        ov_flog("theme: loaded '%s' style=%d from %s", t.name, t.style, path);
    }
}

void ov_load_themes(void) {
    int prev = g_theme;
    g_theme_count = 0;
    init_default_theme();
    mkdir("/data/gta6-fm/themes", 0777);
    DIR *d = opendir("/data/gta6-fm/themes");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL && g_theme_count < OV_MAX_THEMES) {
            const char *ext = strrchr(e->d_name, '.');
            if (!ext || strcmp(ext, ".theme")) continue;
            char path[256];
            snprintf(path, sizeof path, "/data/gta6-fm/themes/%s", e->d_name);
            load_theme_file(path);
        }
        closedir(d);
    }
    if (prev >= g_theme_count) prev = 0;
    g_theme = prev;
    ov_flog("themes: %d loaded (active: %s)", g_theme_count, g_themes[g_theme].name);
}

void ov_set_theme(int theme) {
    if (theme >= 0 && theme < g_theme_count) g_theme = theme;
}
int ov_get_theme(void) { return g_theme; }
int ov_theme_count(void) { return g_theme_count; }
const char *ov_theme_name(int theme) {
    if (theme >= 0 && theme < g_theme_count) return g_themes[theme].name;
    return "?";
}

static inline uint32_t pm_rgba(uint32_t c) {
    return premul(c & 0xFF, (c>>8)&0xFF, (c>>16)&0xFF, (c>>24)&0xFF);
}

/* ---- EQ bars animation ---- */
static uint32_t g_eq_rng = 0xDEADBEEF;
static uint32_t eq_rand(void) {
    g_eq_rng ^= g_eq_rng << 13;
    g_eq_rng ^= g_eq_rng >> 17;
    g_eq_rng ^= g_eq_rng << 5;
    return g_eq_rng;
}

/* ---- premul color struct for renderers ---- */
struct rc {
    uint32_t panel, accent, sel_bg, title, label, value;
    uint32_t sel_label, sel_value, divider, np_label, np_text, np_dim, credit;
};

/* ---- truncate track title to fit width ---- */
static void trunc_track(char *dst, int dstsz, int maxpx, int scale) {
    strncpy(dst, g_np_track, dstsz - 1); dst[dstsz - 1] = 0;
    int maxc = maxpx / (8 * scale + scale);
    if ((int)strlen(dst) > maxc && maxc > 3) {
        dst[maxc - 2] = '.'; dst[maxc - 1] = '.'; dst[maxc] = 0;
    }
}

/* ======== STYLE: STANDARD — full panel, classic menu list ======== */
static void draw_standard(const struct ov_theme *th, const struct rc *c) {
    int pad = 10;
    int px = pad, py = pad;
    int pw = (int)OV_W - pad * 2, ph = (int)OV_H - pad * 2;

    canvas_rect_rounded(px, py, pw, ph, th->corner_r, c->panel);
    if (th->top_stripe)
        canvas_rect(px + 14, py, pw - 28, 4, c->accent);

    int ty = py + 20;
    canvas_string("GTA6-FM", px + 22, ty, c->title, 3);
    ty += 32;
    canvas_hline(px + 18, ty, pw - 36, 2, c->divider);
    ty += 16;

    int row_h = 50;
    for (int i = 0; i < g_item_count && i < OV_MAX_ITEMS; i++) {
        int ry = ty + i * row_h;
        int text_y = ry + (row_h - 16) / 2;
        if (i == g_sel_index) {
            canvas_rect(px + 6, ry + 2, pw - 12, row_h - 4, c->sel_bg);
            canvas_rect(px + 6, ry + 2, 4, row_h - 4, c->accent);
            canvas_string(g_items[i].label, px + 24, text_y, c->sel_label, 2);
            char vb[64]; snprintf(vb, 64, "< %s >", g_items[i].value);
            int vw = string_width(vb, 2);
            canvas_string(vb, px + pw - 22 - vw, text_y, c->sel_value, 2);
        } else {
            canvas_string(g_items[i].label, px + 24, text_y, c->label, 2);
            int vw = string_width(g_items[i].value, 2);
            canvas_string(g_items[i].value, px + pw - 22 - vw, text_y, c->value, 2);
        }
    }
    ty += g_item_count * row_h + 10;
    canvas_hline(px + 18, ty, pw - 36, 2, c->divider);
    ty += 18;

    if (g_np_station[0] || g_np_track[0]) {
        int art_w = 0;
        const uint32_t *art = cover_pixels();
        if (art) {
            canvas_blit_rounded(art, COVER_SZ, COVER_SZ, px + 22, ty, 8);
            art_w = COVER_SZ + 12;
        }
        canvas_string("NOW PLAYING", px + 22 + art_w, ty, c->np_label, 2);
        ty += 28;
        if (g_np_station[0]) {
            canvas_string(g_np_station, px + 22 + art_w, ty, c->np_text, 2);
            ty += 24;
        }
        if (g_np_track[0]) {
            char tb[48]; trunc_track(tb, 48, pw - 44 - art_w, 2);
            canvas_string(tb, px + 22 + art_w, ty, c->np_dim, 2);
        }
        if (art) ty += COVER_SZ - 52 + 10;
    }

    if (th->eq_bars) {
        int eby = py + ph - 70;
        int nbars = 10, bw = (pw - 44) / nbars - 2;
        for (int b = 0; b < nbars; b++) {
            int h = (int)(eq_rand() % 40) + 5;
            canvas_rect(px + 22 + b * (bw + 2), eby + 45 - h, bw, h, c->accent);
        }
    }

}

/* ======== STYLE: COMPACT — small floating card, centered ======== */
static void draw_compact(const struct ov_theme *th, const struct rc *c) {
    int pw = 340, ph = 460;
    int px = ((int)OV_W - pw) / 2, py = ((int)OV_H - ph) / 2;

    canvas_rect_rounded(px, py, pw, ph, 16, c->panel);
    if (th->top_stripe)
        canvas_rect(px + 16, py, pw - 32, 3, c->accent);

    int ty = py + 18;
    canvas_string_center("GTA6-FM", px + pw / 2, ty, c->title, 3);
    ty += 34;
    canvas_hline(px + 14, ty, pw - 28, 2, c->divider);
    ty += 12;

    int row_h = 40;
    for (int i = 0; i < g_item_count && i < OV_MAX_ITEMS; i++) {
        int ry = ty + i * row_h;
        int text_y = ry + 10;
        if (i == g_sel_index) {
            canvas_rect_rounded(px + 8, ry + 2, pw - 16, row_h - 4, 6, c->sel_bg);
            canvas_rect(px + 8, ry + 2, 3, row_h - 4, c->accent);
            canvas_string(g_items[i].label, px + 20, text_y, c->sel_label, 2);
            char vb[64]; snprintf(vb, 64, "< %s >", g_items[i].value);
            int vw = string_width(vb, 2);
            canvas_string(vb, px + pw - 20 - vw, text_y, c->sel_value, 2);
        } else {
            canvas_string(g_items[i].label, px + 20, text_y, c->label, 2);
            int vw = string_width(g_items[i].value, 2);
            canvas_string(g_items[i].value, px + pw - 20 - vw, text_y, c->value, 2);
        }
    }
    ty += g_item_count * row_h + 6;
    canvas_hline(px + 14, ty, pw - 28, 1, c->divider);
    ty += 10;

    if (g_np_station[0] || g_np_track[0]) {
        const uint32_t *art = cover_pixels();
        if (art) {
            int ax = px + (pw - 80) / 2;
            canvas_blit_rounded(art, COVER_SZ, COVER_SZ, ax, ty, 10);
            ty += COVER_SZ + 8;
        }
        canvas_string("NOW PLAYING", px + 16, ty, c->np_label, 1);
        ty += 14;
        if (g_np_station[0]) {
            canvas_string_center(g_np_station, px + pw / 2, ty, c->np_text, 2);
            ty += 24;
        }
        if (g_np_track[0]) {
            char tb[36]; trunc_track(tb, 36, pw - 32, 2);
            canvas_string_center(tb, px + pw / 2, ty, c->np_dim, 2);
            ty += 24;
        }
    }

    if (th->eq_bars) {
        ty += 4;
        int nbars = 12, bw = (pw - 32) / nbars - 2;
        for (int b = 0; b < nbars; b++) {
            int h = (int)(eq_rand() % 35) + 4;
            canvas_rect(px + 16 + b * (bw + 2), ty + 35 - h, bw, h, c->accent);
        }
    }

}

/* ======== STYLE: DEVICE — iPod with clickwheel ======== */
static void draw_device(const struct ov_theme *th, const struct rc *c) {
    int bx = 76, by = 20, bw = 360, bh = 720;

    /* body */
    canvas_rect_rounded(bx, by, bw, bh, 26, c->panel);

    /* screen bezel + screen */
    int sx = bx + 24, sy = by + 24, sw = bw - 48, sh = 310;
    canvas_rect_rounded(sx - 3, sy - 3, sw + 6, sh + 6, 10, c->divider);
    canvas_rect_rounded(sx, sy, sw, sh, 8, c->sel_bg);

    /* title bar */
    canvas_rect_rounded(sx, sy, sw, 24, 8, c->accent);
    canvas_rect(sx, sy + 8, sw, 16, c->accent);
    canvas_string("GTA6-FM", sx + 8, sy + 5, c->title, 2);

    /* items on screen */
    int ty = sy + 30;
    int row_h = 34;
    for (int i = 0; i < g_item_count && i < OV_MAX_ITEMS; i++) {
        int ry = ty + i * row_h;
        int text_y = ry + 8;
        if (i == g_sel_index) {
            canvas_rect(sx + 4, ry, sw - 8, row_h - 2, c->accent);
            canvas_string(g_items[i].label, sx + 10, text_y, c->sel_label, 2);
            char vb[48]; snprintf(vb, 48, "%s >", g_items[i].value);
            int vw = string_width(vb, 2);
            canvas_string(vb, sx + sw - 10 - vw, text_y, c->sel_label, 2);
        } else {
            canvas_string(g_items[i].label, sx + 10, text_y, c->label, 2);
            int vw = string_width(g_items[i].value, 2);
            canvas_string(g_items[i].value, sx + sw - 10 - vw, text_y, c->value, 2);
        }
    }

    /* now playing at bottom of screen */
    int npy = sy + sh - 52;
    canvas_hline(sx + 8, npy - 4, sw - 16, 1, c->divider);
    if (g_np_station[0]) {
        canvas_string(g_np_station, sx + 8, npy, c->np_text, 2);
        npy += 20;
    }
    if (g_np_track[0]) {
        char tb[28]; trunc_track(tb, 28, sw - 16, 2);
        canvas_string(tb, sx + 8, npy, c->np_dim, 2);
    }

    /* click wheel */
    int wcx = bx + bw / 2, wcy = by + bh - 185, wr = 125;
    canvas_circle(wcx, wcy, wr, c->label);
    canvas_circle(wcx, wcy, 42, c->panel);

    /* wheel labels */
    canvas_string_center("MENU", wcx, wcy - wr + 14, c->np_dim, 1);
    canvas_string(">>", wcx + wr - 32, wcy - 5, c->np_dim, 1);
    canvas_string("<<", wcx - wr + 10, wcy - 5, c->np_dim, 1);
    canvas_string_center("> ||", wcx, wcy + wr - 22, c->np_dim, 1);
}

/* ======== STYLE: BAR — cassette tape, wide horizontal ======== */
static void draw_bar(const struct ov_theme *th, const struct rc *c) {
    int pw = (int)OV_W - 20, ph = 320;
    int px = 10, py = ((int)OV_H - ph) / 2;

    canvas_rect_rounded(px, py, pw, ph, 12, c->panel);
    if (th->top_stripe)
        canvas_hline(px + 12, py, pw - 24, 3, c->accent);

    /* tape reels */
    int rr = 36, ry = py + 60;
    int rlx = px + 80, rrx = px + pw - 80;
    canvas_circle(rlx, ry, rr, c->divider);
    canvas_circle(rlx, ry, 12, c->panel);
    canvas_circle(rlx, ry, 5, c->divider);
    canvas_circle(rrx, ry, rr, c->divider);
    canvas_circle(rrx, ry, 12, c->panel);
    canvas_circle(rrx, ry, 5, c->divider);

    /* tape connecting line */
    canvas_hline(rlx + rr, ry - 1, rrx - rlx - 2 * rr, 2, c->accent);

    /* cover art between reels */
    {
        const uint32_t *art = cover_pixels();
        if (art) {
            int ax = (int)OV_W / 2 - COVER_SZ / 2, ay = ry - COVER_SZ / 2;
            canvas_blit_rounded(art, COVER_SZ, COVER_SZ, ax, ay, 6);
        }
    }

    /* title */
    canvas_string_center("GTA6-FM", (int)OV_W / 2, py + 14, c->title, 2);

    /* large track name centered */
    int ty = ry + rr + 18;
    if (g_np_track[0]) {
        char tb[32]; trunc_track(tb, 32, pw - 40, 3);
        canvas_string_center(tb, (int)OV_W / 2, ty, c->np_text, 3);
        ty += 36;
    }
    if (g_np_station[0]) {
        canvas_string_center(g_np_station, (int)OV_W / 2, ty, c->np_dim, 2);
        ty += 26;
    }

    /* compact menu row */
    canvas_hline(px + 14, ty, pw - 28, 1, c->divider);
    ty += 8;
    int ix = px + 14;
    for (int i = 0; i < g_item_count && i < OV_MAX_ITEMS; i++) {
        char buf[80];
        if (i == g_sel_index) {
            snprintf(buf, 80, "%s:<%s>", g_items[i].label, g_items[i].value);
            canvas_string(buf, ix, ty, c->sel_value, 2);
            ix += string_width(buf, 2) + 14;
        } else {
            snprintf(buf, 80, "%s:%s", g_items[i].label, g_items[i].value);
            canvas_string(buf, ix, ty + 4, c->label, 1);
            ix += string_width(buf, 1) + 10;
        }
    }

}

/* ======== STYLE: VINYL — record disc with grooves ======== */
static void draw_vinyl(const struct ov_theme *th, const struct rc *c) {
    int rcx = (int)OV_W / 2, rcy = 210, rr = 180;

    /* outer record */
    canvas_circle(rcx, rcy, rr, c->panel);

    /* grooves */
    for (int ring = rr - 12; ring > 62; ring -= 10)
        canvas_ring(rcx, rcy, ring, 1, c->divider);

    /* center label — cover art if available, else solid color */
    {
        const uint32_t *art = cover_pixels();
        if (art) {
            /* circular mask: blit cover art clipped to the label circle */
            int lr = 54;
            for (int y = -lr; y <= lr; y++)
                for (int x = -lr; x <= lr; x++) {
                    if (x*x + y*y > lr*lr) continue;
                    int sx = (x + lr) * COVER_SZ / (2 * lr);
                    int sy = (y + lr) * COVER_SZ / (2 * lr);
                    if (sx >= COVER_SZ) sx = COVER_SZ - 1;
                    if (sy >= COVER_SZ) sy = COVER_SZ - 1;
                    uint32_t px = art[sy * COVER_SZ + sx];
                    if (px >> 24)
                        canvas_pixel(rcx + x, rcy + y,
                            premul(px & 0xFF, (px>>8)&0xFF, (px>>16)&0xFF, (px>>24)&0xFF));
                }
        } else {
            canvas_circle(rcx, rcy, 55, c->accent);
            canvas_string_center("GTA6-FM", rcx, rcy - 20, c->title, 2);
            if (g_np_station[0])
                canvas_string_center(g_np_station, rcx, rcy + 4, c->sel_label, 1);
        }
    }

    /* spindle hole */
    canvas_circle(rcx, rcy, 4, c->panel);

    /* spinning notch (animates because eq_rand changes each frame) */
    int angle_seed = (int)(eq_rand() % 360);
    int nx = rcx + (rr - 30) * ((angle_seed & 1) ? 1 : -1) / 3;
    int ny = rcy + (rr - 30) * ((angle_seed & 2) ? 1 : -1) / 4;
    canvas_circle(nx, ny, 3, c->accent);

    /* track info below record */
    int ty = rcy + rr + 28;
    if (g_np_track[0]) {
        char tb[36]; trunc_track(tb, 36, (int)OV_W - 60, 3);
        canvas_string_center(tb, rcx, ty, c->np_text, 3);
        ty += 40;
    }

    /* menu panel below */
    ty += 8;
    int mpx = 30, mpw = (int)OV_W - 60, mph = g_item_count * 40 + 16;
    canvas_rect_rounded(mpx, ty, mpw, mph, 10, premul(0, 0, 0, 100));

    int my = ty + 8;
    for (int i = 0; i < g_item_count && i < OV_MAX_ITEMS; i++) {
        int iry = my + i * 40;
        int text_y = iry + 10;
        if (i == g_sel_index) {
            canvas_rect(mpx + 6, iry, mpw - 12, 36, c->sel_bg);
            canvas_rect(mpx + 6, iry, 3, 36, c->accent);
            canvas_string(g_items[i].label, mpx + 18, text_y, c->sel_label, 2);
            char vb[64]; snprintf(vb, 64, "< %s >", g_items[i].value);
            int vw = string_width(vb, 2);
            canvas_string(vb, mpx + mpw - 18 - vw, text_y, c->sel_value, 2);
        } else {
            canvas_string(g_items[i].label, mpx + 18, text_y, c->label, 2);
            int vw = string_width(g_items[i].value, 2);
            canvas_string(g_items[i].value, mpx + mpw - 18 - vw, text_y, c->value, 2);
        }
    }

}

/* ======== STYLE: MINIMAL — floating text, no panel ======== */
static void draw_minimal(const struct ov_theme *th, const struct rc *c) {
    (void)th;
    int margin = 22;
    int ty = (int)OV_H - 260;

    /* title top-right, subtle */
    int tw = string_width("GTA6-FM", 2);
    canvas_string("GTA6-FM", (int)OV_W - margin - tw, 20, c->title, 2);

    /* menu items — right-aligned */
    for (int i = 0; i < g_item_count && i < OV_MAX_ITEMS; i++) {
        char buf[80];
        if (i == g_sel_index) {
            snprintf(buf, 80, "%s   < %s >", g_items[i].label, g_items[i].value);
            int bw = string_width(buf, 2);
            canvas_string(buf, (int)OV_W - margin - bw, ty, c->sel_value, 2);
        } else {
            snprintf(buf, 80, "%s     %s", g_items[i].label, g_items[i].value);
            int bw = string_width(buf, 2);
            canvas_string(buf, (int)OV_W - margin - bw, ty, c->label, 2);
        }
        ty += 28;
    }

    ty += 10;
    canvas_hline((int)OV_W - 280, ty, 258, 1, c->divider);
    ty += 16;

    /* cover art + now playing right-aligned */
    {
        const uint32_t *art = cover_pixels();
        if (art) {
            int as = 72;
            canvas_blit_rounded(art, COVER_SZ, COVER_SZ, (int)OV_W - margin - as, ty, 6);
            ty += as + 8;
        }
    }
    if (g_np_station[0]) {
        int sw = string_width(g_np_station, 3);
        canvas_string(g_np_station, (int)OV_W - margin - sw, ty, c->np_text, 3);
        ty += 36;
    }
    if (g_np_track[0]) {
        char tb[28]; trunc_track(tb, 28, 280, 2);
        int tw2 = string_width(tb, 2);
        canvas_string(tb, (int)OV_W - margin - tw2, ty, c->np_dim, 2);
        ty += 28;
    }

}

/* ---- PNG folder icons (name-based) ---- */
#define ICON_SZ 64
#define ICON_SLOTS OV_MAX_FOLDERS
static struct {
    char name[32];
    uint32_t px[ICON_SZ * ICON_SZ];
    int ok;
} g_icons[ICON_SLOTS];
static int g_icon_count;

static uint8_t *icon_load_file(const char *path, int *sz) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) || st.st_size < 16 || st.st_size > 1024 * 1024) { close(fd); return NULL; }
    uint8_t *buf = malloc((size_t)st.st_size);
    if (!buf) { close(fd); return NULL; }
    ssize_t n = read(fd, buf, (size_t)st.st_size);
    close(fd);
    if (n != (ssize_t)st.st_size) { free(buf); return NULL; }
    *sz = (int)st.st_size;
    return buf;
}

static void icon_scale(const uint8_t *src, int sw, int sh, int sc, uint32_t *dst) {
    for (int dy = 0; dy < ICON_SZ; dy++)
        for (int dx = 0; dx < ICON_SZ; dx++) {
            int sx = dx * sw / ICON_SZ;
            int sy = dy * sh / ICON_SZ;
            if (sx >= sw) sx = sw - 1;
            if (sy >= sh) sy = sh - 1;
            const uint8_t *p = src + ((size_t)sy * sw + sx) * sc;
            uint8_t r = p[0], g = p[1], b = p[2], a = sc >= 4 ? p[3] : 255;
            dst[dy * ICON_SZ + dx] = r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
        }
}

static const uint32_t *icon_find(const char *name) {
    for (int i = 0; i < g_icon_count; i++)
        if (g_icons[i].ok && strcasecmp(g_icons[i].name, name) == 0)
            return g_icons[i].px;
    return NULL;
}

void ov_reload_icons(void) {
    g_icon_count = 0;
    DIR *d = opendir("/data/gta6-fm/icons");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && g_icon_count < ICON_SLOTS) {
        const char *dot = strrchr(e->d_name, '.');
        if (!dot) continue;
        if (strcasecmp(dot, ".png") != 0 && strcasecmp(dot, ".jpg") != 0 &&
            strcasecmp(dot, ".jpeg") != 0) continue;
        char path[256];
        snprintf(path, sizeof path, "/data/gta6-fm/icons/%s", e->d_name);
        int fsz = 0;
        uint8_t *fdata = icon_load_file(path, &fsz);
        if (!fdata) continue;
        int w = 0, h = 0, c = 0;
        uint8_t *img = stbi_load_from_memory(fdata, fsz, &w, &h, &c, 0);
        free(fdata);
        if (!img || w < 4 || h < 4 || c < 3) { if (img) stbi_image_free(img); continue; }
        int idx = g_icon_count;
        size_t nlen = (size_t)(dot - e->d_name);
        if (nlen > 31) nlen = 31;
        memcpy(g_icons[idx].name, e->d_name, nlen);
        g_icons[idx].name[nlen] = 0;
        icon_scale(img, w, h, c, g_icons[idx].px);
        stbi_image_free(img);
        g_icons[idx].ok = 1;
        g_icon_count++;
        if (g_ov_log) g_ov_log("icon: loaded '%s' from %s (%dx%d)", g_icons[idx].name, path, w, h);
    }
    closedir(d);
}

static void canvas_blit_scaled(const uint32_t *src, int ssz, int dx, int dy, int dsz, int r) {
    for (int y = 0; y < dsz; y++)
        for (int x = 0; x < dsz; x++) {
            int cx2 = 0, cy2 = 0;
            if (x < r && y < r) { cx2 = r - x; cy2 = r - y; }
            else if (dsz-1-x < r && y < r) { cx2 = r - (dsz-1-x); cy2 = r - y; }
            else if (x < r && dsz-1-y < r) { cx2 = r - x; cy2 = r - (dsz-1-y); }
            else if (dsz-1-x < r && dsz-1-y < r) { cx2 = r - (dsz-1-x); cy2 = r - (dsz-1-y); }
            if (cx2 * cx2 + cy2 * cy2 > r * r) continue;
            int sx = x * ssz / dsz, sy = y * ssz / dsz;
            if (sx >= ssz) sx = ssz - 1;
            if (sy >= ssz) sy = ssz - 1;
            uint32_t px = src[sy * ssz + sx];
            uint8_t a = px >> 24;
            if (a)
                canvas_pixel(dx + x, dy + y, premul(px & 0xFF, (px>>8)&0xFF, (px>>16)&0xFF, a));
        }
}

static void blit_icon_scaled(const uint32_t *src, int sw, int sh, int dx, int dy, int dsz) {
    for (int y = 0; y < dsz; y++)
        for (int x = 0; x < dsz; x++) {
            int sx = x * sw / dsz, sy = y * sh / dsz;
            if (sx >= sw) sx = sw - 1;
            if (sy >= sh) sy = sh - 1;
            uint32_t px = src[sy * sw + sx];
            uint8_t a = px >> 24;
            if (a)
                canvas_pixel(dx + x, dy + y, premul(px & 0xFF, (px>>8)&0xFF, (px>>16)&0xFF, a));
        }
}

/* ======== TABBED UI — modern 3-tab layout ======== */

static void format_time(char *buf, int sz, int secs) {
    if (secs < 0) secs = 0;
    snprintf(buf, sz, "%d:%02d", secs / 60, secs % 60);
}

static void draw_toggle(int x, int y, int on, uint32_t accent, uint32_t bg) {
    int w = 56, h = 30, r = 15;
    canvas_rect_rounded(x, y, w, h, r, on ? accent : bg);
    int knob_x = on ? x + w - r - 3 : x + r + 3;
    canvas_circle(knob_x, y + h / 2, 10, premul(255,255,255,240));
}

static void draw_icon_music(int cx, int cy, int sz, uint32_t bg) {
    canvas_rect_rounded(cx, cy, sz, sz, sz / 4, bg);
    uint32_t fg = premul(255,255,255,220);
    int s = sz / 2;
    int mx = cx + s, my = cy + s;
    int nr = sz / 7; if (nr < 3) nr = 3;
    int stem = sz * 2 / 5;
    canvas_circle(mx - nr - 1, my + nr, nr, fg);
    canvas_circle(mx + nr + 1, my + nr, nr, fg);
    int sw = sz / 14; if (sw < 2) sw = 2;
    canvas_rect(mx - nr - 1 + nr - sw/2, my + nr - stem, sw, stem, fg);
    canvas_rect(mx + nr + 1 + nr - sw/2, my + nr - stem, sw, stem, fg);
    int bw = (nr + 1) * 2 + nr * 2 - sw;
    int bh = sz / 10; if (bh < 2) bh = 2;
    canvas_rect_rounded(mx - nr - 1 + nr - sw/2, my + nr - stem, bw, bh, bh/2, fg);
}

static void draw_icon_radio(int cx, int cy, int sz, uint32_t bg) {
    canvas_rect_rounded(cx, cy, sz, sz, sz / 4, bg);
    uint32_t fg = premul(255,255,255,220);
    int mx = cx + sz / 2, my = cy + sz / 2 + sz/10;
    int r1 = sz / 4, r2 = sz / 3, r3 = sz * 5 / 12;
    int tw = sz / 14; if (tw < 2) tw = 2;
    canvas_circle(mx, my, sz/8, fg);
    for (int y = my - r3; y <= my; y++)
        for (int x = mx - r3; x <= mx + r3; x++) {
            int d2 = (x-mx)*(x-mx) + (y-my)*(y-my);
            if (d2 <= r1*r1 && d2 >= (r1-tw)*(r1-tw)) canvas_pixel(x, y, fg);
            if (d2 <= r2*r2 && d2 >= (r2-tw)*(r2-tw)) canvas_pixel(x, y, fg);
            if (d2 <= r3*r3 && d2 >= (r3-tw)*(r3-tw)) canvas_pixel(x, y, fg);
        }
}

static void draw_icon_folder(int cx, int cy, int sz, uint32_t bg) {
    canvas_rect_rounded(cx, cy, sz, sz, sz / 4, bg);
    uint32_t fg = premul(255,255,255,220);
    int pad = sz / 6;
    int fx = cx + pad, fy = cy + pad + sz/10;
    int fw = sz - pad * 2, fh = sz - pad * 2 - sz/8;
    int tab_w = fw * 2 / 5, tab_h = sz / 8;
    canvas_rect_rounded(fx, fy - tab_h + 2, tab_w, tab_h + 2, 3, fg);
    canvas_rect_rounded(fx, fy, fw, fh, sz/12, fg);
}

static void draw_icon_usb(int cx, int cy, int sz, uint32_t bg) {
    canvas_rect_rounded(cx, cy, sz, sz, sz / 4, bg);
    uint32_t fg = premul(255,255,255,220);
    int mx = cx + sz / 2, my = cy + sz / 2;
    int sw = sz / 14; if (sw < 2) sw = 2;
    int arm = sz / 3;
    canvas_rect(mx - sw/2, my - arm, sw, arm * 2, fg);
    canvas_circle(mx, my - arm - 1, sw + 1, fg);
    int bw = sz / 4, bh = sz / 7;
    canvas_rect_rounded(mx - bw/2, my + arm - bh, bw, bh, 3, fg);
    int aw = sz / 5;
    canvas_rect(mx - sw/2, my - sz/8, sw, 1, fg);
    canvas_rect(mx - aw, my - sz/8, aw - sw/2, sw, fg);
    canvas_circle(mx - aw, my - sz/8 + sw/2, sw, fg);
    canvas_rect(mx + sw/2, my + sz/10, aw - sw/2, sw, fg);
    canvas_rect_rounded(mx + aw - 2, my + sz/10 - 1, sw + 2, sw + 2, 1, fg);
}

static void draw_icon_heart(int cx, int cy, int sz, uint32_t bg) {
    canvas_rect_rounded(cx, cy, sz, sz, sz / 4, bg);
    uint32_t fg = premul(255,255,255,220);
    int mx = cx + sz / 2, my = cy + sz * 2 / 5;
    int hr = sz / 5; if (hr < 4) hr = 4;
    canvas_circle(mx - hr + 1, my, hr, fg);
    canvas_circle(mx + hr - 1, my, hr, fg);
    for (int dy = 0; dy <= hr * 2; dy++) {
        int hw = hr * 2 - dy;
        if (hw < 1) hw = 1;
        canvas_rect(mx - hw, my + dy, hw * 2, 1, fg);
    }
}

static void draw_icon_custom_radio(int cx, int cy, int sz, uint32_t bg) {
    canvas_rect_rounded(cx, cy, sz, sz, sz / 4, bg);
    uint32_t fg = premul(255,255,255,230);
    uint32_t dim = premul(255,255,255,140);
    int mx = cx + sz / 2, my = cy + sz / 2;
    int bw = sz * 3 / 5, bh = sz * 2 / 5;
    canvas_rect_rounded(mx - bw/2, my - bh/4, bw, bh, sz/10, dim);
    int dr = sz / 8; if (dr < 3) dr = 3;
    canvas_circle(mx - bw/4, my + bh/6, dr, fg);
    canvas_circle(mx + bw/5, my + bh/6, dr - 1, fg);
    int aw = sz / 14; if (aw < 2) aw = 2;
    int ah = sz / 3;
    canvas_rect(mx + bw/4, my - bh/4 - ah + 2, aw, ah, fg);
    canvas_circle(mx + bw/4, my - bh/4 - ah + 2, aw, fg);
    font_string("FM", mx - font_width("FM", 1) / 2, cy + sz/8, fg, 1);
}

static void draw_category_icon(int icon, const char *name, int cx, int cy, int sz, uint32_t accent) {
    const uint32_t *png = name ? icon_find(name) : NULL;
    if (png) {
        canvas_blit_scaled(png, ICON_SZ, cx, cy, sz, sz / 4);
        return;
    }
    switch (icon) {
    case 0: blit_icon_scaled(icon_all_songs_px, ICON_ALL_SONGS_W, ICON_ALL_SONGS_H, cx, cy, sz); break;
    case 1: draw_icon_folder(cx, cy, sz, premul(45,85,135,220)); break;
    case 2: blit_icon_scaled(icon_fm_radio_px, ICON_FM_RADIO_W, ICON_FM_RADIO_H, cx, cy, sz); break;
    case 3: draw_icon_usb(cx, cy, sz, premul(55,120,80,220)); break;
    case 4: draw_icon_heart(cx, cy, sz, premul(160,45,120,220)); break;
    case 5: blit_icon_scaled(icon_fm_radio_px, ICON_FM_RADIO_W, ICON_FM_RADIO_H, cx, cy, sz); break;
    default: blit_icon_scaled(icon_all_songs_px, ICON_ALL_SONGS_W, ICON_ALL_SONGS_H, cx, cy, sz); break;
    }
}

static void draw_card_bg(int x, int y, int w, int h, uint32_t panel) {
    uint32_t a = panel >> 24;
    if (!a) a = 255;
    uint32_t r = (panel & 0xFF) * 255u / a;
    uint32_t g = ((panel >> 8) & 0xFF) * 255u / a;
    uint32_t b = ((panel >> 16) & 0xFF) * 255u / a;
    r = r + 15 > 255 ? 255 : r + 15;
    g = g + 15 > 255 ? 255 : g + 15;
    b = b + 15 > 255 ? 255 : b + 15;
    uint32_t brighter = premul((uint8_t)r, (uint8_t)g, (uint8_t)b, 255);
    canvas_rect_rounded(x, y, w, h, 14, brighter);
}

static void draw_tab_bar(const struct ov_theme *th, const struct rc *c, int px, int py, int pw) {
    static const char *tab_names[] = {"LIBRARY", "TRACKS", "SETTINGS"};
    int bar_h = 56;

    int l1w = font_width("L1", 1);
    int r1w_px = font_width("R1", 1);
    int margin = 6;
    int seg_x = px + margin + l1w + 6;
    int seg_w = pw - 2 * margin - l1w - r1w_px - 12;
    int seg_y = py + 6;
    int seg_h = 42;
    canvas_rect_rounded(seg_x, seg_y, seg_w, seg_h, 12, c->divider);

    int pill_w = seg_w / OV_TAB_COUNT;
    int fh = font_height(1);
    for (int i = 0; i < OV_TAB_COUNT; i++) {
        int pxp = seg_x + i * pill_w;
        int this_pw = (i == OV_TAB_COUNT - 1) ? seg_w - i * pill_w : pill_w;
        if (i == g_tab)
            canvas_rect_rounded(pxp + 2, seg_y + 2, this_pw - 4, seg_h - 4, 10, c->accent);
        uint32_t col = i == g_tab ? premul(255,255,255,240) : c->np_dim;
        font_string_center_sp(tab_names[i], pxp + this_pw / 2, seg_y + (seg_h - fh) / 2, col, 1, 1);
    }

    int l1h = font_height(1);
    font_string("L1", px + margin, seg_y + (seg_h - l1h) / 2, c->np_dim, 1);
    font_string("R1", px + pw - margin - r1w_px, seg_y + (seg_h - l1h) / 2, c->np_dim, 1);

    canvas_hline(px, py + bar_h - 1, pw, 1, c->divider);
}

static void draw_np_mini(const struct ov_theme *th, const struct rc *c,
                         int px, int py, int pw) {
    int h = 80;
    canvas_rect_rounded(px + 8, py, pw - 16, h, 14, c->sel_bg);

    int art_sz = 56;
    int ax = px + 18, ay = py + (h - art_sz) / 2;
    const uint32_t *art = cover_pixels();
    if (art) {
        canvas_blit_scaled(art, COVER_SZ, ax, ay, art_sz, 8);
    } else {
        canvas_rect_rounded(ax, ay, art_sz, art_sz, 8, c->divider);
        canvas_circle(ax + art_sz/2 - 2, ay + art_sz/2 + 2, 7, c->np_dim);
        canvas_rect(ax + art_sz/2 + 2, ay + 8, 3, art_sz/2, c->np_dim);
    }

    int tx = ax + art_sz + 12;
    int track_h = font_height(1);
    int station_h = font_height(1);
    int eq_w = 38;
    int text_right = px + pw - 24 - eq_w;
    int max_w = text_right - tx;

    canvas_set_clip(tx, py, text_right, py + h);
    if (g_np_track[0]) {
        int tw = font_width_sp(g_np_track, 1, 1);
        if (tw <= max_w) {
            font_string_sp(g_np_track, tx, py + 8, c->title, 1, 1);
        } else {
            int overflow = tw - max_w;
            int pause = 90;
            int cycle = pause + overflow + pause + overflow;
            int t = (int)((g_frame / 3) % (unsigned)cycle);
            int off = 0;
            if (t < pause) off = 0;
            else if (t < pause + overflow) off = t - pause;
            else if (t < pause * 2 + overflow) off = overflow;
            else off = overflow - (t - pause * 2 - overflow);
            font_string_sp(g_np_track, tx - off, py + 8, c->title, 1, 1);
        }
    }
    if (g_np_station[0]) {
        char sb_caps[64];
        str_caps(sb_caps, g_np_station, 64);
        font_string_sp(sb_caps, tx, py + 8 + track_h + 2, c->np_dim, 1, 1);
    }
    canvas_reset_clip();

    int bar_x = tx, bar_y = py + 8 + track_h + 2 + station_h + 4, bar_w = max_w;
    if (bar_y + 5 <= py + h - 4) {
        canvas_rect_rounded(bar_x, bar_y, bar_w, 4, 2, c->divider);
        if (g_np_total > 0) {
            int fill = bar_w * g_np_elapsed / g_np_total;
            if (fill > bar_w) fill = bar_w;
            if (fill > 0) canvas_rect_rounded(bar_x, bar_y, fill, 4, 2, c->accent);
            canvas_circle(bar_x + fill, bar_y + 2, 4, c->accent);
        }
    }

    int eq_x = px + pw - 24 - eq_w + 4;
    int eq_y = py + 14;
    for (int b = 0; b < 4; b++) {
        int bh2 = 6 + (int)(eq_rand() % 24);
        canvas_rect_rounded(eq_x + b * 9, eq_y + 32 - bh2, 5, bh2, 2, c->accent);
    }
}

static void draw_btn_hints(const struct rc *c, int px, int py, int pw,
                           const char *a, const char *b) {
    char ac[32], bc[32];
    str_caps(ac, a, 32);
    str_caps(bc, b, 32);
    int aw = font_width_sp(ac, 2, 1);
    int bw = font_width_sp(bc, 2, 1);
    int gap = 32;
    int total = aw + gap + bw;
    int sx = px + (pw - total) / 2;
    font_string_sp(ac, sx, py, c->accent, 2, 1);
    font_string_sp(bc, sx + aw + gap, py, c->np_dim, 2, 1);
}

/* -- Tab 0: Folders -- */
static void draw_tab_folders(const struct ov_theme *th, const struct rc *c,
                             int px, int py, int pw, int ph) {
    int row_h = 96;
    int ty = py + 6;
    int max_vis = (ph - 6) / row_h;
    if (max_vis > g_folder_count) max_vis = g_folder_count;

    if (max_vis > 0)
        draw_card_bg(px + 12, ty - 4, pw - 24,
                     max_vis * row_h + 8, c->panel);

    int scroll_off = 0;
    if (g_folder_sel >= max_vis) scroll_off = g_folder_sel - max_vis + 1;

    for (int vi = 0; vi < max_vis; vi++) {
        int i = vi + scroll_off;
        if (i >= g_folder_count) break;
        int ry = ty + vi * row_h;
        int sel = i == g_folder_sel;

        if (sel)
            canvas_rect_rounded(px + 16, ry, pw - 32, row_h - 4, 14, c->sel_bg);

        int icon_sz = 64;
        int icon_x = px + 24;
        int icon_y = ry + (row_h - 4 - icon_sz) / 2;
        draw_category_icon(g_folders[i].icon, g_folders[i].name,
                          icon_x, icon_y, icon_sz,
                          g_folders[i].enabled ? c->accent : c->divider);

        int text_x = icon_x + icon_sz + 16;
        uint32_t name_col = sel ? c->sel_label : (g_folders[i].enabled ? c->label : c->np_dim);
        char nb[32], nb_caps[32];
        strncpy(nb, g_folders[i].name, 31); nb[31] = 0;
        str_caps(nb_caps, nb, 32);
        int max_w = pw - icon_sz - 90;
        while (font_width_sp(nb_caps, 2, 1) > max_w && strlen(nb_caps) > 4) {
            size_t l = strlen(nb_caps);
            nb_caps[l-3] = '.'; nb_caps[l-2] = '.'; nb_caps[l-1] = 0;
        }
        int name_h = (int)g_font_sizes[1];
        int detail_h = (int)g_font_sizes[0];

        char detail[48];
        detail[0] = 0;
        if (g_folders[i].count > 0)
            snprintf(detail, 48, "%d SONGS", g_folders[i].count);
        else if (g_folders[i].detail[0]) {
            char detail_caps[48];
            str_caps(detail_caps, g_folders[i].detail, 48);
            snprintf(detail, 48, "%s", detail_caps);
        }

        int text_y;
        if (detail[0]) {
            int text_total = name_h + 4 + detail_h;
            text_y = ry + (row_h - 4 - text_total) / 2;
        } else {
            text_y = ry + (row_h - 4 - name_h) / 2;
        }

        font_string_sp(nb_caps, text_x, text_y, name_col, 2, 1);
        if (detail[0])
            font_string_sp(detail, text_x, text_y + name_h + 4, c->np_dim, 1, 1);

        if (g_folders[i].enabled) {
            int chev_y = ry + (row_h - 4) / 2 - (int)g_font_sizes[2] / 2;
            font_string(">", px + pw - 44, chev_y, sel ? c->sel_value : c->np_dim, 3);
        }

        if (vi < max_vis - 1)
            canvas_hline(text_x, ry + row_h - 4, pw - text_x + px - 20, 1, c->divider);
    }

    if (g_folder_count > max_vis && max_vis > 0) {
        int bar_x = px + pw - 12, bar_y = ty, bar_h = max_vis * row_h;
        canvas_rect_rounded(bar_x, bar_y, 4, bar_h, 2, c->divider);
        int thumb_h = bar_h * max_vis / g_folder_count;
        if (thumb_h < 16) thumb_h = 16;
        int thumb_y = bar_y + (bar_h - thumb_h) * g_folder_sel / (g_folder_count > 1 ? g_folder_count - 1 : 1);
        canvas_rect_rounded(bar_x, thumb_y, 4, thumb_h, 2, c->accent);
    }
}

/* -- Tab 1: Tracks (reuses existing browse) -- */
static void draw_tab_tracks(const struct ov_theme *th, const struct rc *c,
                            int px, int py, int pw, int ph) {
    char cnt[48], hdr_caps[48];
    str_caps(hdr_caps, g_browse_header[0] ? g_browse_header : "All", 48);
    snprintf(cnt, 48, "%s  -  %d SONGS", hdr_caps, g_browse_total);
    int cntw = font_width_sp(cnt, 1, 1);
    font_string_sp(cnt, px + (pw - cntw) / 2, py + 4, c->np_dim, 1, 1);

    int ty = py + 38;
    int row_h = 76;
    int max_vis = (ph - 38) / row_h;
    if (max_vis > g_browse_count) max_vis = g_browse_count;

    float target = (float)(max_vis > 0 ? (g_browse_sel % max_vis) : 0);
    if (g_browse_prev_sel != g_browse_sel) {
        g_browse_prev_sel = g_browse_sel;
    }
    float diff = target - g_browse_scroll_y;
    if (diff > 0.15f || diff < -0.15f) g_browse_scroll_y += diff * 0.45f;
    else g_browse_scroll_y = target;

    if (max_vis > 0)
        draw_card_bg(px + 12, ty - 4, pw - 24,
                     max_vis * row_h + 8, c->panel);

    int sel_ry = ty + (int)(g_browse_scroll_y * row_h + 0.5f);
    canvas_rect_rounded(px + 16, sel_ry, pw - 32, row_h - 2, 12, c->sel_bg);

    for (int i = 0; i < max_vis; i++) {
        int ry = ty + i * row_h;
        int sel = (i == g_browse_sel % max_vis) ||
                  (max_vis == g_browse_count && i == g_browse_sel);

        int playing = (g_browse_playing >= 0 && i == g_browse_playing);
        int is_fav = (g_browse_titles[i][0] == '*');
        int num_x = px + 26;
        int vcenter = ry + (row_h - 2) / 2;
        if (playing) {
            for (int b = 0; b < 3; b++) {
                int bh = 8 + (int)(eq_rand() % 22);
                canvas_rect_rounded(num_x + b * 8, vcenter - bh/2, 5, bh, 2, c->accent);
            }
        } else if (is_fav) {
            int cx = num_x + 10, cy = vcenter;
            canvas_rect_rounded(cx - 2, cy - 9, 5, 18, 2, c->accent);
            canvas_rect_rounded(cx - 9, cy - 2, 18, 5, 2, c->accent);
            canvas_rect_rounded(cx - 6, cy - 6, 5, 5, 1, c->accent);
            canvas_rect_rounded(cx + 2, cy - 6, 5, 5, 1, c->accent);
            canvas_rect_rounded(cx - 6, cy + 2, 5, 5, 1, c->accent);
            canvas_rect_rounded(cx + 2, cy + 2, 5, 5, 1, c->accent);
        } else {
            char num[8];
            int global_i = g_browse_sel - (g_browse_sel % (max_vis > 0 ? max_vis : 1)) + i;
            snprintf(num, 8, "%d", global_i + 1);
            int nw = font_width(num, 1);
            int nh = (int)g_font_sizes[0];
            font_string(num, num_x + 16 - nw, vcenter - nh/2, sel ? c->sel_label : c->np_dim, 1);
        }

        int art_x = num_x + 36;
        int art_sz = 60;
        int art_y = vcenter - art_sz / 2;
        int has_art = 0;
        const uint32_t *tpx = cover_thumb_pixels(i);
        if (tpx) {
            canvas_blit_scaled(tpx, cover_thumb_sz(), art_x, art_y, art_sz, 10);
            has_art = 1;
        }
        if (!has_art)
            canvas_rect_rounded(art_x, art_y, art_sz, art_sz, 10, c->divider);

        char tb[40];
        strncpy(tb, g_browse_titles[i], 39); tb[39] = 0;
        while (tb[0] == ' ' || tb[0] == '>') memmove(tb, tb + 1, strlen(tb));
        int text_start = art_x + art_sz + 14;
        int max_w = px + pw - 24 - text_start;
        while (font_width(tb, 2) > max_w && strlen(tb) > 4) {
            size_t l = strlen(tb);
            tb[l-3] = '.'; tb[l-2] = '.'; tb[l-1] = 0;
        }

        uint32_t tcol = sel ? c->sel_label : (playing ? c->accent : c->label);
        int th2 = (int)g_font_sizes[1];
        font_string(tb, text_start, vcenter - th2/2, tcol, 2);

        if (i < max_vis - 1)
            canvas_hline(text_start, ry + row_h - 2, px + pw - 24 - text_start, 1, c->divider);
    }

    if (g_browse_total > max_vis && max_vis > 0) {
        int bar_x = px + pw - 12, bar_y = ty, bar_h = max_vis * row_h;
        canvas_rect_rounded(bar_x, bar_y, 4, bar_h, 2, c->divider);
        int thumb_h = bar_h * max_vis / g_browse_total;
        if (thumb_h < 16) thumb_h = 16;
        int thumb_y = bar_y + (bar_h - thumb_h) * g_browse_sel / (g_browse_total > 1 ? g_browse_total - 1 : 1);
        canvas_rect_rounded(bar_x, thumb_y, 4, thumb_h, 2, c->accent);
    }
}

/* -- Tab 2: Settings -- */
static void draw_tab_settings(const struct ov_theme *th, const struct rc *c,
                              int px, int py, int pw, int ph) {
    int row_h = 48;
    int card_x = px + 12, card_w = pw - 24;
    int ty = py + 6;

    for (int i = 0; i < g_item_count && i < OV_MAX_ITEMS; i++) {
        if (i == 0) draw_card_bg(card_x, ty - 4, card_w,
                     (g_item_count < 3 ? g_item_count : 3) * row_h + 8, c->panel);
        if (i == 3) draw_card_bg(card_x, ty + 3 * row_h + 10, card_w, 2 * row_h + 8, c->panel);
        if (i == 5) draw_card_bg(card_x, ty + 5 * row_h + 20, card_w, 2 * row_h + 8, c->panel);
        if (i == 7) draw_card_bg(card_x, ty + 7 * row_h + 30, card_w, row_h + 8, c->panel);
    }

    int gaps[] = {0, 0, 0, 10, 0, 10, 0, 10};
    int lbl_h = (int)g_font_sizes[1];
    int val_h = (int)g_font_sizes[0];

    for (int i = 0; i < g_item_count && i < OV_MAX_ITEMS; i++) {
        int gap_sum = 0;
        for (int j = 0; j < i; j++) gap_sum += gaps[j < 6 ? j : 5];
        int ry = ty + i * row_h + gap_sum;
        int sel = i == g_sel_index;

        if (sel)
            canvas_rect_rounded(px + 16, ry, pw - 32, row_h - 2, 12, c->sel_bg);

        uint32_t lbl_col = sel ? c->sel_label : c->label;
        uint32_t val_col = sel ? c->sel_value : c->value;
        int vcenter = ry + (row_h - 2) / 2;

        char lbl_caps[32];
        str_caps(lbl_caps, g_items[i].label, 32);
        font_string_sp(lbl_caps, px + 30, vcenter - lbl_h / 2, lbl_col, 2, 1);

        int is_action = (strcmp(g_items[i].value, "Rescan library") == 0 ||
                         strcmp(g_items[i].value, "Download art") == 0);
        int is_bool = !is_action && (strcmp(g_items[i].value, "Anywhere") == 0 ||
                       strcmp(g_items[i].value, "Car Only") == 0 ||
                       strcmp(g_items[i].value, "Shuffle") == 0 ||
                       strcmp(g_items[i].value, "In Order") == 0 ||
                       strcmp(g_items[i].value, "FM Radio") == 0 ||
                       strcmp(g_items[i].value, "Offline") == 0 ||
                       strcmp(g_items[i].value, "On") == 0 ||
                       strcmp(g_items[i].value, "Off") == 0);
        int is_on = (strcmp(g_items[i].value, "Anywhere") == 0 ||
                     strcmp(g_items[i].value, "Shuffle") == 0 ||
                     strcmp(g_items[i].value, "FM Radio") == 0 ||
                     strcmp(g_items[i].value, "On") == 0);

        if (is_bool) {
            draw_toggle(px + pw - 90, vcenter - 15, is_on, c->accent, c->divider);
            char vc[48]; str_caps(vc, g_items[i].value, 48);
            int vw = font_width_sp(vc, 1, 1);
            font_string_sp(vc, px + pw - 96 - vw, vcenter - val_h / 2, val_col, 1, 1);
        } else if (sel) {
            char vb[64];
            snprintf(vb, 64, "< %s >", g_items[i].value);
            char vbc[64]; str_caps(vbc, vb, 64);
            int vw = font_width_sp(vbc, 2, 1);
            font_string_sp(vbc, px + pw - 34 - vw, vcenter - lbl_h / 2, c->accent, 2, 1);
        } else {
            char vc[48]; str_caps(vc, g_items[i].value, 48);
            int vw = font_width_sp(vc, 1, 1);
            font_string_sp(vc, px + pw - 34 - vw, vcenter - val_h / 2, val_col, 1, 1);
        }

        int is_last_in_card = (i == 2 || i == 3 || i == 4 || i >= g_item_count - 1);
        if (!is_last_in_card)
            canvas_hline(px + 30, ry + row_h - 2, pw - 60, 1, c->divider);
    }

}

static void draw_about_screen(const struct ov_theme *th, const struct rc *c,
                              int px, int py, int pw, int ph) {
    /* Title */
    char abt[32]; str_caps(abt, "About", 32);
    font_string_center_sp(abt, px + pw / 2, py + 12, c->title, 3, 3);
    int cy = py + 12 + font_height(3) + 20;

    /* QR code — big, centered */
    int qr_sz = 180;
    int qr_x = px + (pw - qr_sz) / 2;
    canvas_rect_rounded(qr_x - 6, cy - 6, qr_sz + 12, qr_sz + 12, 10, premul(255,255,255,255));
    blit_icon_scaled(icon_qr_px, ICON_QR_W, ICON_QR_H, qr_x, cy, qr_sz);
    cy += qr_sz + 16;

    /* "SCAN FOR GITHUB" */
    char sc[32]; str_caps(sc, "Scan for GitHub", 32);
    font_string_center_sp(sc, px + pw / 2, cy, c->value, 2, 2);
    cy += font_height(2) + 20;

    /* Social icons + username row */
    int ico = 32;
    int name_w = font_width_sp("mastersword64", 3, 1);
    int row_w = ico + 8 + ico + 12 + name_w;
    int rx = px + (pw - row_w) / 2;
    blit_icon_scaled(icon_twitter_px, ICON_TWITTER_W, ICON_TWITTER_H, rx, cy, ico);
    blit_icon_scaled(icon_github_px, ICON_GITHUB_W, ICON_GITHUB_H, rx + ico + 8, cy, ico);
    font_string_sp("mastersword64", rx + ico + 8 + ico + 12, cy + (ico - font_height(3)) / 2, c->title, 3, 1);
    cy += ico + 16;

    /* Version */
    font_string_center_sp("GTA6-FM v3.0", px + pw / 2, cy, c->credit, 2, 1);
    cy += font_height(2) + 8;

    /* PS5 Custom Radio subtitle */
    char ps[32]; str_caps(ps, "PS5 Custom Radio", 32);
    font_string_center_sp(ps, px + pw / 2, cy, c->np_dim, 1, 2);
}

/* -- main tabbed render -- */
static void draw_header_bar(const struct rc *c, int px, int py, int pw) {
    int hdr_h = 70;
    uint32_t bar_bg = premul(10, 8, 18, 255);
    canvas_rect_rounded(px, py, pw, hdr_h, 14, bar_bg);
    uint32_t white = premul(255, 255, 255, 245);
    int title_h = font_height(2);
    int sub_h = font_height(1);
    int total_h = title_h + 2 + sub_h;
    int base_y = py + (hdr_h - total_h) / 2;
    font_string_center_sp("GTA6-FM", px + pw / 2, base_y, white, 2, 3);
    uint32_t dim_w = premul(255, 255, 255, 170);
    font_string_center_sp("PS5 CUSTOM RADIO", px + pw / 2, base_y + title_h + 2, dim_w, 1, 2);
}

static void draw_footer_bar(const struct rc *c, int px, int py, int pw) {
    (void)c; (void)px; (void)py; (void)pw;
}

static void draw_tabbed(const struct ov_theme *th, const struct rc *c) {
    int pad = 8;
    int px = pad, py = pad;
    int pw = (int)OV_W - pad * 2, ph = (int)OV_H - pad * 2;

    canvas_rect_rounded(px, py, pw, ph, th->corner_r, c->panel);

    /* top-down: header(70) + 2 + tabbar(42) + 4 = 118px chrome */
    draw_header_bar(c, px, py, pw);
    int tab_y = py + 72;
    draw_tab_bar(th, c, px, tab_y, pw);
    int content_y = tab_y + 44;

    /* bottom-up: footer(50) + 4 + np(80) = 134px chrome */
    int footer_y = py + ph - 54;
    int np_y = footer_y - 4 - 80;
    int content_h = np_y - content_y;

    switch (g_tab) {
    case OV_TAB_FOLDERS:
        draw_tab_folders(th, c, px, content_y, pw, content_h);
        break;
    case OV_TAB_TRACKS:
        draw_tab_tracks(th, c, px, content_y, pw, content_h);
        break;
    case OV_TAB_SETTINGS:
        if (g_about_open)
            draw_about_screen(th, c, px, content_y, pw, content_h);
        else
            draw_tab_settings(th, c, px, content_y, pw, content_h);
        break;
    }

    draw_np_mini(th, c, px, np_y, pw);
    draw_footer_bar(c, px, footer_y, pw);
}

/* ---- bridge ---- */
static int bridge_probe(void) {
    struct fm_bridge br;
    if (grd(g_bridge_addr, &br, sizeof br)) {
        ov_flog("bridge: read failed");
        return 0;
    }
    if (br.magic != FM_BRIDGE_MAGIC) {
        ov_flog("bridge: magic %#llx != expected %#llx",
            (unsigned long long)br.magic, (unsigned long long)FM_BRIDGE_MAGIC);
        return 0;
    }
    if (!br.buf_va[0] || !br.buf_va[1]) {
        ov_flog("bridge: buf_va not allocated (%#llx, %#llx)",
            (unsigned long long)br.buf_va[0], (unsigned long long)br.buf_va[1]);
        return 0;
    }
    g_buf_va[0] = br.buf_va[0];
    g_buf_va[1] = br.buf_va[1];
    g_buf_bytes = br.buf_bytes;
    if (g_buf_bytes < FM_BUF_BYTES) {
        ov_flog("bridge: buf too small (%u KiB < %u KiB needed) — MVFG needs rebuild with FM_MAX_TH=%u",
            (unsigned)(g_buf_bytes >> 10), (unsigned)(FM_BUF_BYTES >> 10), FM_MAX_TH);
        return 0;
    }
    g_front = 0;
    ov_flog("bridge: OK buf[0]=%#llx buf[1]=%#llx (%u KiB)",
        (unsigned long long)g_buf_va[0], (unsigned long long)g_buf_va[1],
        (unsigned)(g_buf_bytes >> 10));
    return 1;
}

void ov_set_visible(int vis) {
    g_ov_visible = vis;
    if (!vis && !g_widget_on && g_bridge_ok && g_ov_inited) {
        uint32_t zero = 0;
        gwr(g_bridge_addr + __builtin_offsetof(struct fm_bridge, fm_active), &zero, 4);
    }
}

void ov_deactivate(void) {
    if (g_bridge_ok && g_ov_inited) {
        uint32_t zero = 0;
        gwr(g_bridge_addr + __builtin_offsetof(struct fm_bridge, fm_active), &zero, 4);
    }
}

/* ======== BROWSE LIST — full-screen scrollable track list ======== */
static void draw_browse(const struct ov_theme *th, const struct rc *c) {
    int pad = 10;
    int px = pad, py = pad;
    int pw = (int)OV_W - pad * 2, ph = (int)OV_H - pad * 2;

    canvas_rect_rounded(px, py, pw, ph, th->corner_r, c->panel);
    if (th->top_stripe)
        canvas_rect(px + 14, py, pw - 28, 4, c->accent);

    int ty = py + 18;
    canvas_string(g_browse_header[0] ? g_browse_header : "Browse", px + 22, ty, c->title, 3);

    char counter[32];
    snprintf(counter, 32, "%d/%d", g_browse_sel + 1, g_browse_total);
    int cw = string_width(counter, 2);
    canvas_string(counter, px + pw - 22 - cw, ty + 4, c->np_dim, 2);

    ty += 32;
    canvas_hline(px + 18, ty, pw - 36, 2, c->divider);
    ty += 10;

    int row_h = 42;
    int max_vis = (ph - (ty - py) - 50) / row_h;
    if (max_vis > g_browse_count) max_vis = g_browse_count;

    for (int i = 0; i < max_vis; i++) {
        int ry = ty + i * row_h;
        int text_y = ry + (row_h - 14) / 2;
        char tb[48];
        strncpy(tb, g_browse_titles[i], 47); tb[47] = 0;
        int maxc = (pw - 60) / (8 * 2 + 2);
        if ((int)strlen(tb) > maxc && maxc > 3) {
            tb[maxc - 2] = '.'; tb[maxc - 1] = '.'; tb[maxc] = 0;
        }

        if (i == g_browse_sel % max_vis || (max_vis == g_browse_count && i == g_browse_sel)) {
            canvas_rect(px + 6, ry + 2, pw - 12, row_h - 4, c->sel_bg);
            canvas_rect(px + 6, ry + 2, 4, row_h - 4, c->accent);
            canvas_string(tb, px + 24, text_y, c->sel_label, 2);
        } else {
            canvas_string(tb, px + 24, text_y, c->label, 2);
        }
    }

    int by = py + ph - 36;
    canvas_hline(px + 18, by - 8, pw - 36, 1, c->divider);
    canvas_string("X Play  O Back", px + 22, by, c->np_dim, 2);

    if (g_browse_total > max_vis) {
        int bar_x = px + pw - 14, bar_y = ty, bar_h = max_vis * row_h;
        canvas_rect(bar_x, bar_y, 4, bar_h, c->divider);
        int thumb_h = bar_h * max_vis / g_browse_total;
        if (thumb_h < 8) thumb_h = 8;
        int thumb_y = bar_y + (bar_h - thumb_h) * g_browse_sel / (g_browse_total - 1);
        canvas_rect(bar_x, thumb_y, 4, thumb_h, c->accent);
    }
}

void ov_render_widget(void) {
    if (!g_ov_inited || g_pid <= 0 || !g_local_col || !g_local_alpha) return;
    if (!g_widget_on || !g_np_track[0]) return;
    if (!g_bridge_ok) {
        g_bridge_ok = bridge_probe();
        if (!g_bridge_ok) return;
    }

    g_widget_frame++;
    canvas_clear(0);

    uint32_t white = premul(255, 255, 255, 210);
    uint32_t dim   = premul(255, 255, 255, 140);

    int cx = (int)OV_W / 2;
    int ry = 16;

    /* track name — centered */
    char tb[40];
    strncpy(tb, g_np_track, 36); tb[36] = 0;
    if (strlen(g_np_track) > 36) { tb[33] = '.'; tb[34] = '.'; tb[35] = 0; }
    int tw = font_width_sp(tb, 1, 1);
    int fh = font_height(1);

    /* playing animation — 3 small bars that bounce, left of text */
    int bar_w = 3, bar_gap = 2, bar_max_h = fh;
    int total_bars_w = 3 * bar_w + 2 * bar_gap;
    int total_w = total_bars_w + 6 + tw;
    int start_x = cx - total_w / 2;

    for (int i = 0; i < 3; i++) {
        int phase = (int)(g_widget_frame * 3 + i * 7) % 20;
        int h = bar_max_h / 3 + bar_max_h * 2 / 3 * (phase < 10 ? phase : 20 - phase) / 10;
        int x = start_x + i * (bar_w + bar_gap);
        int y = ry + bar_max_h - h;
        canvas_rect(x, y, bar_w, h, white);
    }

    int tx = start_x + total_bars_w + 6;
    font_string_sp(tb, tx, ry + (bar_max_h - fh) / 2, dim, 1, 1);

    uint32_t alpha_bytes = OV_TW * OV_TH * FM_TILE_TEXELS;
    tile_convert_hdr(g_canvas, g_local_col, g_local_alpha, OV_W, OV_H);
    int back = 1 - g_front;
    if (gwr_dmap(g_buf_va[back], g_local_col, g_col_bytes)) return;
    uint64_t alpha_va = g_buf_va[back] + FM_COL_BYTES;
    if (gwr_dmap(alpha_va, g_local_alpha, alpha_bytes)) return;

    g_fm_seq++;
    struct {
        uint64_t fm_magic;
        uint32_t fm_tx0, fm_ty0, fm_tw, fm_th;
        uint64_t fm_col_va, fm_alpha_va;
        float    fm_alpha;
        uint32_t fm_hdr, fm_active;
        uint32_t fm_menu_open;
        uint64_t fm_seq;
    } desc;
    desc.fm_magic    = FM_LAYER_MAGIC;
    desc.fm_tx0      = FM_TX0;
    desc.fm_ty0      = FM_TY0;
    desc.fm_tw       = OV_TW;
    desc.fm_th       = OV_TH;
    desc.fm_col_va   = g_buf_va[back];
    desc.fm_alpha_va = alpha_va;
    desc.fm_alpha    = 1.0f;
    desc.fm_hdr      = 1;
    desc.fm_active   = 1;
    desc.fm_menu_open = g_ov_visible ? 1 : 0;
    desc.fm_seq      = g_fm_seq;
    gwr(g_bridge_addr + __builtin_offsetof(struct fm_bridge, fm_magic), &desc, sizeof desc);
    g_front = back;
    static int wlog; if (wlog < 5) { wlog++; ov_flog("wgt-ok[%d] buf=%d seq=%llu col=%#llx", wlog, back, (unsigned long long)g_fm_seq, (unsigned long long)g_buf_va[back]); }
}

void ov_render_frame(void) {
    static int fdbg;
    if (fdbg < 3) { fdbg++; ov_flog("frame: init=%d vis=%d bridge=%d", g_ov_inited, g_ov_visible, g_bridge_ok); }
    if (!g_ov_inited || g_pid <= 0 || !g_local_col || !g_local_alpha) return;

    if (!g_bridge_ok) {
        g_bridge_ok = bridge_probe();
        if (!g_bridge_ok) return;
    }
    if (!g_ov_visible) return;
    g_frame++;

    const struct ov_theme *th = &g_themes[g_theme];
    struct rc c = {
        .panel     = pm_rgba(th->panel),
        .accent    = pm_rgba(th->accent),
        .sel_bg    = pm_rgba(th->sel_bg),
        .title     = pm_rgba(th->title),
        .label     = pm_rgba(th->label),
        .value     = pm_rgba(th->value),
        .sel_label = pm_rgba(th->sel_label),
        .sel_value = pm_rgba(th->sel_value),
        .divider   = pm_rgba(th->divider),
        .np_label  = pm_rgba(th->np_label),
        .np_text   = pm_rgba(th->np_text),
        .np_dim    = pm_rgba(th->np_dim),
        .credit    = pm_rgba(th->credit),
    };

    canvas_clear(0);

    if (g_folder_count > 0) {
        draw_tabbed(th, &c);
    } else if (g_browse_count > 0) {
        draw_browse(th, &c);
    } else {
        switch (th->style) {
        default:
        case OV_STYLE_STANDARD: draw_standard(th, &c); break;
        case OV_STYLE_COMPACT:  draw_compact(th, &c);  break;
        case OV_STYLE_DEVICE:   draw_device(th, &c);   break;
        case OV_STYLE_BAR:      draw_bar(th, &c);      break;
        case OV_STYLE_VINYL:    draw_vinyl(th, &c);    break;
        case OV_STYLE_MINIMAL:  draw_minimal(th, &c);  break;
        }
    }

    /* fallback: if no structured items, draw raw text */
    if (!g_item_count && g_ov_text[0])
        canvas_string(g_ov_text, 32, 80, c.value, 2);

    /* 2. convert to HDR tile order (2:10:10:10 col + 8-bit alpha) */
    uint32_t alpha_bytes = OV_TW * OV_TH * FM_TILE_TEXELS;
    tile_convert_hdr(g_canvas, g_local_col, g_local_alpha, OV_W, OV_H);

    /* 3. write col + alpha to game's back buffer */
    int back = 1 - g_front;
    if (gwr_dmap(g_buf_va[back], g_local_col, g_col_bytes)) {
        ov_flog("copyin col failed");
        return;
    }
    uint64_t alpha_va = g_buf_va[back] + FM_COL_BYTES;
    if (gwr_dmap(alpha_va, g_local_alpha, alpha_bytes)) {
        ov_flog("copyin alpha failed");
        return;
    }

    /* 4. update bridge descriptor */
    g_fm_seq++;
    struct {
        uint64_t fm_magic;
        uint32_t fm_tx0, fm_ty0, fm_tw, fm_th;
        uint64_t fm_col_va, fm_alpha_va;
        float    fm_alpha;
        uint32_t fm_hdr, fm_active;
        uint32_t fm_menu_open;
        uint64_t fm_seq;
    } desc;
    desc.fm_magic    = FM_LAYER_MAGIC;
    desc.fm_tx0      = FM_TX0;
    desc.fm_ty0      = FM_TY0;
    desc.fm_tw       = OV_TW;
    desc.fm_th       = OV_TH;
    desc.fm_col_va   = g_buf_va[back];
    desc.fm_alpha_va = alpha_va;
    desc.fm_alpha    = 1.0f;
    desc.fm_hdr      = 1;
    desc.fm_active   = 1;
    desc.fm_menu_open = g_ov_visible ? 1 : 0;
    desc.fm_seq      = g_fm_seq;

    gwr(g_bridge_addr + __builtin_offsetof(struct fm_bridge, fm_magic), &desc, sizeof desc);

    /* 5. flip */
    g_front = back;

    static int log_count;
    if (log_count < 5) {
        log_count++;
        ov_flog("render[%d]: buf=%d col_va=%#llx alpha_va=%#llx seq=%llu",
            log_count, back, (unsigned long long)g_buf_va[back],
            (unsigned long long)alpha_va, (unsigned long long)g_fm_seq);
    }
}

/* ---- NES emulator overlay ---- */


