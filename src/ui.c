/* ui.c — 对话框渲染：状态栏 + 历史区 + 输入区 + 候选条 */
#include "agentos.h"
#include "ui.h"
#include <stdio.h>
#include <string.h>
#include <stdarg.h>

#define PAD 16
#define STATUS_H 30
#define INPUT_H 96
#define LINE_H 22
#define CAND_H 30

/* 去掉历史条目里的角色前缀，返回正文起点 */
static const char *strip_role(const char *txt, const char **role, uint32_t *rc)
{
    if (strncmp(txt, "你> ", 4) == 0) { *role = "你> "; *rc = C_ACCENT; return txt + 4; }
    if (strncmp(txt, "AI> ", 5) == 0) { *role = "AI> "; *rc = C_TEXT;  return txt + 5; }
    if (strncmp(txt, "* ", 2) == 0)   { *role = "* ";   *rc = C_WARN;  return txt + 2; }
    *role = NULL; return txt;
}

void ui_init(ui_state_t *s) { memset(s, 0, sizeof(*s)); }

void ui_hist_add(ui_state_t *s, const char *text, uint32_t color)
{
    if (s->hist.n >= UI_MAXHIST) {           /* 环形覆盖，保留最近 */
        memmove(&s->hist.text[0][0], &s->hist.text[1][0], (UI_MAXHIST - 1) * sizeof(s->hist.text[0]));
        memmove(&s->hist.color[0], &s->hist.color[1], (UI_MAXHIST - 1) * sizeof(uint32_t));
        s->hist.n = UI_MAXHIST - 1;
    }
    int i = s->hist.n++;
    snprintf(s->hist.text[i], sizeof(s->hist.text[i]), "%s", text);
    s->hist.color[i] = color;
    s->hist.scroll = 0;
}

void ui_set_status(ui_state_t *s, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    vsnprintf(s->status, sizeof(s->status), fmt, ap);
    va_end(ap);
}

static void draw_status(fb_t *fb, text_t *t, ui_state_t *s)
{
    fb_fill(fb, 0, 0, fb->w, STATUS_H, C_PANEL);
    fb_hline(fb, 0, STATUS_H - 1, fb->w, C_BORDER);

    text_t a = *t; a.fg = C_TEXT;
    char left[128], right[192];
    snprintf(left, sizeof(left), "%s %s", s->model[0] ? s->model : "未加载模型", s->quant);
    snprintf(right, sizeof(right), "%s  %.1f tok/s  VRAM %d/%d MB  ctx %d/%d",
             s->backend, s->tok_s, s->vram_used_mb, s->vram_total_mb, s->ctx_used, s->ctx_total);

    text_draw(fb, &a, PAD, 7, left);
    int w = text_width(&a, right);
    a.fg = C_DIM;
    text_draw(fb, &a, fb->w - PAD - w, 7, right);

    /* 左侧竖条：忙/闲 */
    fb_fill(fb, 0, 0, 3, STATUS_H, s->busy ? C_WARN : C_OK);
}

static void draw_history(fb_t *fb, text_t *t, ui_state_t *s, int y0, int h)
{
    text_t a = *t;
    int indent = PAD + 34;
    int maxw = fb->w - indent - PAD;
    int avail = (h - 8) / LINE_H;

    /* 先量高度，从最新条目往上取能放下的那一批 */
    int first = s->hist.n;
    int used = 0;
    for (int i = s->hist.n - 1; i >= 0; i--) {
        const char *role; uint32_t rc;
        const char *body = strip_role(s->hist.text[i], &role, &rc);
        int lines = text_count_lines(&a, maxw, body);
        if (used + lines > avail) break;
        used += lines;
        first = i;
    }

    int y = y0 + 6;
    for (int i = first; i < s->hist.n; i++) {
        const char *role; uint32_t rc;
        const char *body = strip_role(s->hist.text[i], &role, &rc);

        if (role) {
            text_t r = a; r.fg = rc;
            text_draw(fb, &r, PAD, y, role);
        }
        text_t b = a; b.fg = s->hist.color[i];
        int lines = text_draw_wrap(fb, &b, indent, y, maxw, body, 8);
        y += lines * LINE_H;
        if (y > y0 + h) break;
    }
}

#define BTN_W 84
#define BTN_H 28

/* 「发送」按钮的矩形：右下角，鼠标点击等价于回车。
 * 绘制与命中判定必须共用这一处几何，否则点不中（真机调试时很难发现）。 */
void ui_send_button_rect(const fb_t *fb, int *bx, int *by, int *bw, int *bh)
{
    int y0 = fb->h - INPUT_H;
    *bx = fb->w - PAD - BTN_W - 10;
    *by = y0 + INPUT_H - 10 - BTN_H - 8;
    *bw = BTN_W; *bh = BTN_H;
}

int ui_send_button_hit(const fb_t *fb, int x, int y)
{
    int bx, by, bw, bh;
    ui_send_button_rect(fb, &bx, &by, &bw, &bh);
    return x >= bx && x < bx + bw && y >= by && y < by + bh;
}

static void draw_input(fb_t *fb, text_t *t, ui_state_t *s, int y0)
{
    text_t a = *t; a.fg = C_TEXT;

    /* 提示行放在输入框上方 */
    text_t hint = a; hint.fg = C_DIM;
    text_draw(fb, &hint, PAD, y0 - 16, s->status[0] ? s->status : "/model  /devices  /pull  /clear  /bench");

    fb_fill(fb, PAD, y0, fb->w - 2 * PAD, INPUT_H - 10, C_PANEL);
    fb_box(fb, PAD, y0, fb->w - 2 * PAD, INPUT_H - 10, s->busy ? C_WARN : C_BORDER);

    int x = PAD + 12, y = y0 + 12;
    a.fg = C_ACCENT;
    x += text_draw(fb, &a, x, y, "> ");

    a.fg = C_TEXT;
    /* 第六十一轮：输入行按光标位置分段画 —— 原来整串一次画完、光标永远贴在末尾，
     * 于是在真键盘上按左右键毫无反馈，改错字只能一路退格重打。 */
    {   int cur = s->icur;
        if (cur < 0) cur = 0;
        if (cur > (int)strlen(s->input)) cur = (int)strlen(s->input);
        char head[256], tail[256];
        snprintf(head, sizeof(head), "%.*s", cur, s->input);
        snprintf(tail, sizeof(tail), "%s", s->input + cur);
        x += text_draw(fb, &a, x, y, head);
        int cx_now = x;
        x += text_draw(fb, &a, x, y, tail);
        if (!s->busy) fb_fill(fb, cx_now + 1, y - 1, 2, t->latin->cell_h + 2, C_ACCENT);
    }

    if (s->pinyin[0]) {
        a.fg = C_DIM;
        x += text_draw(fb, &a, x, y, s->pinyin);
    }
    {
        int bx, by, bw, bh;
        ui_send_button_rect(fb, &bx, &by, &bw, &bh);
        text_t b = a;
        b.fg = s->busy ? C_WARN : C_OK;
        fb_fill(fb, bx, by, bw, bh, C_BORDER);
        fb_box(fb, bx, by, bw, bh, b.fg);
        int tw = text_width(&b, "发送");
        text_draw(fb, &b, bx + (bw - tw) / 2, by + (bh - t->latin->cell_h) / 2, "发送");
    }

    /* 候选行 */
    if (s->ncand > 0) {
        int cy = y0 + 42, cx = PAD + 12;
        for (int i = 0; i < s->ncand; i++) {
            char buf[40];
            snprintf(buf, sizeof(buf), "%d.%s", i + 1, s->cand[i]);
            text_t c = a;
            c.fg = (i == s->sel) ? C_ACCENT : C_DIM;
            int w = text_width(&c, buf);
            if (i == s->sel) {
                fb_fill(fb, cx - 3, cy - 3, w + 6, LINE_H - 2, C_BORDER);
                fb_fill(fb, cx - 3, cy - 3 + LINE_H - 3, w + 6, 2, C_ACCENT);
            }
            cx += text_draw(fb, &c, cx, cy, buf) + 14;
        }
    }
}

void ui_render(fb_t *fb, text_t *t, ui_state_t *s)
{
    fb_clear(fb, C_BG);
    draw_status(fb, t, s);

    int hist_y = STATUS_H, hist_h = fb->h - STATUS_H - INPUT_H;
    draw_history(fb, t, s, hist_y, hist_h);

    draw_input(fb, t, s, fb->h - INPUT_H);
}
