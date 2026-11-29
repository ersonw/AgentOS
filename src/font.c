/* font.c — 位图字体加载与绘制（AGF1 格式，见 agentos.h 注释） */
#include "agentos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int font_load(font_t *f, const char *path)
{
    memset(f, 0, sizeof(*f));
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;

    char magic[4];
    uint32_t hdr[4];
    if (fread(magic, 1, 4, fp) != 4 || memcmp(magic, "AGF1", 4) != 0) { fclose(fp); return -2; }
    if (fread(hdr, 4, 4, fp) != 4) { fclose(fp); return -3; }

    f->cell_w = (int)hdr[0];
    f->cell_h = (int)hdr[1];
    f->count  = hdr[2];
    uint32_t bitlen = hdr[3];

    f->cp  = calloc(f->count, sizeof(uint32_t));
    f->off = calloc(f->count, sizeof(uint32_t));
    f->bits = malloc(bitlen ? bitlen : 1);
    if (!f->cp || !f->off || !f->bits) { fclose(fp); font_free(f); return -4; }

    for (uint32_t i = 0; i < f->count; i++) {
        uint32_t rec[2];
        if (fread(rec, 4, 2, fp) != 2) { fclose(fp); font_free(f); return -5; }
        f->cp[i] = rec[0]; f->off[i] = rec[1];
    }
    if (fread(f->bits, 1, bitlen, fp) != bitlen) { fclose(fp); font_free(f); return -6; }
    f->bits_len = bitlen;
    fclose(fp);
    return 0;
}

void font_free(font_t *f)
{
    free(f->cp); free(f->off); free(f->bits);
    memset(f, 0, sizeof(*f));
}

int font_has(const font_t *f, uint32_t cp)
{
    uint32_t lo = 0, hi = f->count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (f->cp[mid] == cp) return (int)mid;
        if (f->cp[mid] < cp) lo = mid + 1; else hi = mid;
    }
    return -1;
}

static size_t glyph_bytes(const font_t *f) { return (size_t)f->cell_h * (((size_t)f->cell_w + 7) / 8); }

void font_glyph(const font_t *f, uint32_t cp, uint8_t *out)
{
    int idx = font_has(f, cp);
    size_t gb = glyph_bytes(f);
    if (idx < 0) { memset(out, 0, gb); return; }
    memcpy(out, f->bits + f->off[idx], gb);
}

/* ---------------- 文本 ---------------- */

static const font_t *font_for_cp(const text_t *t, uint32_t cp);


int text_width(const text_t *t, const char *s)
{
    int w = 0;
    while (*s) {
        uint32_t cp = 0;
        if ((*s & 0x80) == 0) { cp = (uint32_t)*s++; }
        else if ((*s & 0xE0) == 0xC0) { cp = (uint32_t)(s[0] & 0x1F) << 6 | (s[1] & 0x3F); s += 2; }
        else if ((*s & 0xF0) == 0xE0) { cp = (uint32_t)(s[0] & 0x0F) << 12 | (uint32_t)(s[1] & 0x3F) << 6 | (s[2] & 0x3F); s += 3; }
        else { cp = (uint32_t)(s[0] & 0x07) << 18 | (uint32_t)(s[1] & 0x3F) << 12 | (uint32_t)(s[2] & 0x3F) << 6 | (s[3] & 0x3F); s += 4; }

        const font_t *f = font_for_cp(t, cp);
        w += f ? f->cell_w : t->latin->cell_w;
    }
    return w;
}

/* 选字形：非 ASCII 优先查 CJK 表，ASCII 优先查拉丁表，互相兜底 */
static const font_t *font_for_cp(const text_t *t, uint32_t cp)
{
    if (cp >= 0x80 && t->cjk && font_has(t->cjk, cp) >= 0) return t->cjk;
    if (font_has(t->latin, cp) >= 0) return t->latin;
    if (t->cjk && font_has(t->cjk, cp) >= 0) return t->cjk;
    return NULL;
}

/* 画一个码点，返回前进宽度 */
static int draw_cp(fb_t *fb, const text_t *t, int x, int y, uint32_t cp, uint32_t fg, int minw)
{
    const font_t *f = font_for_cp(t, cp);
    if (!f) {
        /* 缺字：画一个空心豆腐块 */
        int w = minw;
        fb_box(fb, x, y, w, t->latin->cell_h, C_WARN);
        return w;
    }
    size_t gb = glyph_bytes(f);
    uint8_t *buf = malloc(gb);
    font_glyph(f, cp, buf);
    size_t rowb = ((size_t)f->cell_w + 7) / 8;
    for (int r = 0; r < f->cell_h; r++) {
        for (int c = 0; c < f->cell_w; c++) {
            uint8_t byte = buf[r * rowb + (c >> 3)];
            if (byte & (0x80u >> (c & 7))) fb_px(fb, x + c, y + r, fg);
        }
    }
    free(buf);
    return f->cell_w;
}

int text_draw(fb_t *fb, const text_t *t, int x, int y, const char *s)
{
    int cx = x;
    while (*s) {
        uint32_t cp = 0;
        if ((*s & 0x80) == 0) { cp = (uint32_t)*s++; }
        else if ((*s & 0xE0) == 0xC0) { cp = (uint32_t)(s[0] & 0x1F) << 6 | (s[1] & 0x3F); s += 2; }
        else if ((*s & 0xF0) == 0xE0) { cp = (uint32_t)(s[0] & 0x0F) << 12 | (uint32_t)(s[1] & 0x3F) << 6 | (s[2] & 0x3F); s += 3; }
        else { cp = (uint32_t)(s[0] & 0x07) << 18 | (uint32_t)(s[1] & 0x3F) << 12 | (uint32_t)(s[2] & 0x3F) << 6 | (uint32_t)(s[3] & 0x3F); s += 4; }
        cx += draw_cp(fb, t, cx, y, cp, t->fg, t->cjk ? t->cjk->cell_w : t->latin->cell_w);
    }
    return cx - x;
}

/* 折行绘制：CJK 按字断行，ASCII 优先在空格断行 */
static int cp_of(const char **p)
{
    const char *q = *p;
    uint32_t cp = 0;
    if ((*q & 0x80) == 0) { cp = (uint32_t)*q++; }
    else if ((*q & 0xE0) == 0xC0) { cp = (uint32_t)(q[0] & 0x1F) << 6 | (q[1] & 0x3F); q += 2; }
    else if ((*q & 0xF0) == 0xE0) { cp = (uint32_t)(q[0] & 0x0F) << 12 | (uint32_t)(q[1] & 0x3F) << 6 | (q[2] & 0x3F); q += 3; }
    else { cp = (uint32_t)(q[0] & 0x07) << 18 | (uint32_t)(q[1] & 0x3F) << 12 | (uint32_t)(q[2] & 0x3F) << 6 | (q[3] & 0x3F); q += 4; }
    *p = q;
    return (int)cp;
}

static int cp_width(const text_t *t, int cp)
{
    if (cp == '\n') return 0;
    const font_t *f = font_for_cp(t, (uint32_t)cp);
    if (f) return f->cell_w;
    return t->cjk ? t->cjk->cell_w : t->latin->cell_w;
}

/* 只测量不绘制：返回行数（与 text_draw_wrap 同一套规则） */
int text_count_lines(const text_t *t, int maxw, const char *s)
{
    int lines = 1, cx = 0;
    const char *p = s;
    while (*p) {
        int cp = cp_of(&p);
        if (cp == '\n') { cx = 0; lines++; continue; }
        int cw = cp_width(t, cp);
        if (cx + cw > maxw) { cx = 0; lines++; }
        cx += cw;
    }
    return lines;
}

int text_draw_wrap(fb_t *fb, const text_t *t, int x, int y, int maxw, const char *s, int max_lines)
{
    int line = 0, cx = 0, cy = y;
    const char *p = s;
    int line_h = t->latin->cell_h + 4;

    while (*p && line < max_lines) {
        int cp = cp_of(&p);
        int cw = cp_width(t, cp);

        if (cp == '\n') { cx = 0; cy += line_h; line++; continue; }
        if (cx + cw > maxw) {
            if (cp == ' ' && cx > 0) { cx = 0; cy += line_h; line++; continue; }
            cx = 0; cy += line_h; line++;
            if (line >= max_lines) break;
        }
        if (fb) draw_cp(fb, t, x + cx, cy, (uint32_t)cp, t->fg, cw);
        cx += cw;
    }
    return line + 1;
}
