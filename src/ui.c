/* ui.c — 对话框渲染：状态栏 + 历史区 + 输入区 + 候选条 */
#include "agentos.h"
#include "ui.h"
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdlib.h>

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

/* ---- 第八十八轮：历史落盘 ----
 * 重启后上次对话全丢，对一个"AI OS"来说等于没有会话；这里把每条历史追加到
 * /var/agent/hist.log（ext4，跨重启在），启动时读回最后若干条。 */
static char g_store[256];
static int  g_loading;
static int  g_transient;

void ui_hist_set_store(const char *path)
{
    snprintf(g_store, sizeof(g_store), "%s", path ? path : "");
}

static void hist_store_append(const ui_hist_t *h)
{
    if (!g_store[0] || g_loading || h->n <= 0) return;
    FILE *f = fopen(g_store, "a");
    if (!f) return;
    int i = h->n - 1;
    fprintf(f, "%u\t%s\n", (unsigned)h->color[i], h->text[i]);
    fflush(f); fsync(fileno(f));
    fclose(f);
    /* 文件长到 96 KB 就只留最近 60 条重写一次，免得无限增长吃光 /var/agent */
    struct stat st;
    if (stat(g_store, &st) == 0 && st.st_size > 96 * 1024) {
        int keep = 60, from = h->n > keep ? h->n - keep : 0;
        FILE *w = fopen(g_store, "w");
        if (!w) return;
        for (int k = from; k < h->n; k++) fprintf(w, "%u\t%s\n", (unsigned)h->color[k], h->text[k]);
        fflush(w); fsync(fileno(w)); fclose(w);
        logline("历史: 文件超 96 KB，重写为最近 %d 条", h->n - from);
    }
}

int ui_hist_load(ui_state_t *s, const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[1100];
    int got = 0;
    char keep[40][1024]; uint32_t keepc[40];
    while (fgets(line, sizeof(line), f)) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        uint32_t c = (uint32_t)strtoul(line, NULL, 10);
        char *tx = tab + 1;
        char *nl = strchr(tx, '\n'); if (nl) *nl = 0;
        if (!tx[0]) continue;
        /* 只留最近 40 条：更早的按环形覆盖，不占历史区 */
        if (got < 40) { snprintf(keep[got], sizeof(keep[0]), "%s", tx); keepc[got] = c; got++; }
        else {
            memmove(keep[0], keep[1], 39 * sizeof(keep[0]));
            memmove(keepc, keepc + 1, 39 * sizeof(uint32_t));
            snprintf(keep[39], sizeof(keep[0]), "%s", tx); keepc[39] = c;
        }
    }
    fclose(f);
    if (!got) return 0;
    g_loading = 1;
    for (int i = 0; i < got; i++) ui_hist_add(s, keep[i], keepc[i]);
    ui_hist_add(s, "— 上次会话（重启前）—", C_DIM);
    g_loading = 0;
    logline("历史: 恢复 %d 条（%s）", got, path);
    return got;
}

/* 第九十六轮：内部命令捕获。submit_turn 的斜杠分支全部通过 ui_hist_add 写结果，
 * 这里加一个临时 sink，就能把同一份命令分发原样变成“工具输出”，不必再造一套命令实现。 */
static char  *g_cap_out;
static size_t g_cap_cap, g_cap_n;

void ui_capture_begin(char *out, size_t cap)
{
    g_cap_out = out;
    g_cap_cap = cap;
    g_cap_n = 0;
    if (out && cap) out[0] = 0;
}

size_t ui_capture_end(void)
{
    size_t n = g_cap_n;
    g_cap_out = NULL;
    g_cap_cap = 0;
    g_cap_n = 0;
    return n;
}

void ui_hist_set_transient(int on) { g_transient = on ? 1 : 0; }

void ui_hist_add(ui_state_t *s, const char *text, uint32_t color)
{
    if (g_cap_out && g_cap_cap) {
        size_t l = strlen(text);
        if (g_cap_n + l + 1 < g_cap_cap) {
            memcpy(g_cap_out + g_cap_n, text, l);
            g_cap_n += l;
            g_cap_out[g_cap_n++] = '\n';
            g_cap_out[g_cap_n] = 0;
        }
        return;
    }
    if (s->hist.n >= UI_MAXHIST) {           /* 环形覆盖，保留最近 */
        memmove(&s->hist.text[0][0], &s->hist.text[1][0], (UI_MAXHIST - 1) * sizeof(s->hist.text[0]));
        memmove(&s->hist.color[0], &s->hist.color[1], (UI_MAXHIST - 1) * sizeof(uint32_t));
        s->hist.n = UI_MAXHIST - 1;
    }
    int i = s->hist.n++;
    snprintf(s->hist.text[i], sizeof(s->hist.text[i]), "%s", text);
    s->hist.color[i] = color;
    s->hist.scroll = 0;
    s->hist.rev++;
    if (!g_transient) hist_store_append(&s->hist);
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
    char left[128], right[256];
    snprintf(left, sizeof(left), "%s %s", s->model[0] ? s->model : "未加载模型", s->quant);
    {   /* 第八十八轮：三个数字都来自真实测量；显存没有可读来源时显示 "-"，不写假的 0/0 */
        char vr[32];
        if (s->vram_total_mb > 0) snprintf(vr, sizeof(vr), "VRAM %d/%d MB", s->vram_used_mb, s->vram_total_mb);
        else snprintf(vr, sizeof(vr), "VRAM -");
        /* 第八十九轮：后端判定句可能很长（"CPU x4 - loading（后台装载中，首个提问继续等）"），
         * 加上数字和网络栏会顶到左边的模型名上，两段文字糊成一片。括号里的补充说明本来
         * 也会出现在底栏，这里只留括号前的状态，再按实际宽度决定要不要网络栏。 */
        char bk[96]; snprintf(bk, sizeof(bk), "%s", s->backend);
        char *par = strstr(bk, "（"); if (par) *par = 0;
        while (bk[0] && bk[strlen(bk) - 1] == ' ') bk[strlen(bk) - 1] = 0;
        int navail = fb->w - 2 * PAD;
        snprintf(right, sizeof(right), "%s  %.2f tok/s  %s  ctx %d/%d%s%s",
                 bk, s->tok_s, vr, s->ctx_used, s->ctx_total,
                 s->net[0] ? "  · " : "", s->net);
        if (text_width(&a, right) + text_width(&a, left) + 16 > navail && s->net[0]) {
            snprintf(right, sizeof(right), "%s  %.2f tok/s  %s  ctx %d/%d",
                     bk, s->tok_s, vr, s->ctx_used, s->ctx_total);
        }
        if (text_width(&a, right) + text_width(&a, left) + 16 > navail) {
            snprintf(bk, sizeof(bk), "%s", s->backend);
            par = strstr(bk, "（"); if (par) *par = 0;
            if (strlen(bk) > 20) { int cut = 20; while (cut > 0 && ((unsigned char)bk[cut] & 0xC0) == 0x80) cut--; bk[cut] = 0; }
            snprintf(right, sizeof(right), "%s  %.2f tok/s  ctx %d/%d",
                     bk, s->tok_s, s->ctx_used, s->ctx_total);
        }
    }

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
