/* tui.c — SSH 登录后的终端界面（ANSI 文本，不依赖 framebuffer）。
 *
 * PID1 在 /var/agent/tui.sock 上监听；SSH 登录的 shell 是 agentos-tui，
 * 它把终端字节转发给 PID1，PID1 用同一份 ui_state_t 渲染状态栏、历史和输入行。
 * 这样 SSH 连上来看到的是同一个 AgentOS 对话框，而不是裸 /bin/sh。
 *
 * 终端按键：输入 / 打开命令候选，↑/↓ 选择，Tab 或回车补全；再回车执行。
 * 只输入 "/ "（斜杠后一个空格）时按普通聊天文本处理，不进入命令模式。
 */
#include "agentos.h"
#include "tui.h"
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <stdarg.h>

static int g_listen = -1;
static int g_conn = -1;
static char g_line[512];
static size_t g_len;
static unsigned long g_sig;
static int g_dirty;
static int g_sel;
static int g_sel_user;  /* E322：↑/↓/滚轮真的动过选择，才把 g_sel 当成用户意图；
                         * 渲染时把 g_sel 夹到第一个匹配只是默认高亮，不能算选中。 */
static int g_esc;
static int g_view;      /* 历史从底部上翻的条数；↑/↓、PgUp/PgDn、滚轮调整 */
static int g_page;      /* 当前一屏实际显示的条数：PgUp/PgDn 按整屏翻，不再写死 13 */
static int g_rows = 24; /* SSH 客户端上报的真实终端行数 */
static int g_cols = 80; /* SSH 客户端上报的真实终端列数 */
static char g_osc[80];
static size_t g_osc_len;
static char g_csi[40];  /* SGR 鼠标：ESC [ < b ; x ; y M/m 的参数 */
static size_t g_csi_len;
static unsigned char g_x10[3]; /* X10 鼠标：ESC [ M b x y */
static int g_x10_len;
static int g_has_cmds;
static struct { char name[48]; char desc[80]; } g_cmds[40];
static int g_ncmds;

static int tui_sock_path(char *out, size_t cap)
{
    const char *dir = access("/var/agent", W_OK) == 0 ? "/var/agent" : "/tmp";
    return snprintf(out, cap, "%s/tui.sock", dir) > 0 ? 0 : -1;
}

static void app(char *out, size_t cap, size_t *used, const char *fmt, ...)
{
    if (*used >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *used, cap - *used, fmt, ap);
    va_end(ap);
    if (n > 0) *used += (size_t)n < cap - *used ? (size_t)n : cap - *used - 1;
}

static void tui_load_cmds(void)
{
    char buf[8192];
    skills_list(buf, sizeof(buf));
    g_ncmds = 0;
    char *save = NULL;
    for (char *ln = strtok_r(buf, "\n", &save); ln && g_ncmds < 40; ln = strtok_r(NULL, "\n", &save)) {
        while (*ln == ' ') ln++;
        if (*ln != '/') continue;
        char *name = ln + 1;
        char *e = name;
        while (*e && *e != ' ' && *e != '\t') e++;
        size_t n = (size_t)(e - name);
        if (n == 0 || n >= sizeof(g_cmds[0].name)) continue;
        memcpy(g_cmds[g_ncmds].name, name, n);
        g_cmds[g_ncmds].name[n] = 0;
        while (*e == ' ') e++;
        if (*e == 0 || strcmp(e, "—") == 0) snprintf(g_cmds[g_ncmds].desc, sizeof(g_cmds[g_ncmds].desc), "内置命令");
        else snprintf(g_cmds[g_ncmds].desc, sizeof(g_cmds[g_ncmds].desc), "%.60s", e);
        g_ncmds++;
    }
    g_has_cmds = g_ncmds > 0;
}

static int tui_palette_open(void)
{
    return g_line[0] == '/' && g_len > 0 && !memchr(g_line, ' ', g_len);
}

static int tui_cmd_match(int i, const char *prefix)
{
    if (i < 0 || i >= g_ncmds) return 0;
    return !prefix || !*prefix || !strncmp(g_cmds[i].name, prefix, strlen(prefix));
}

static int tui_first_match(const char *prefix)
{
    for (int i = 0; i < g_ncmds; i++)
        if (tui_cmd_match(i, prefix)) return i;
    return -1;
}

static void tui_move_sel(int dir)
{
    if (!g_has_cmds) return;
    const char *prefix = g_line[0] == '/' ? g_line + 1 : "";
    int start = g_sel, n = g_ncmds;
    for (int k = 0; k < n; k++) {
        g_sel = (g_sel + dir + n) % n;
        if (tui_cmd_match(g_sel, prefix)) { g_sel_user = 1; return; }
        if (g_sel == start) return;
    }
}

/* E322：↑/↓ 选中的候选是否仍然匹配当前前缀。后续回车、Tab 都要先看它，
 * 不能一律退回“第一个匹配”——否则用户选到第 5 条，回车补出来的还是第 1 条。 */
static int tui_sel_valid(void)
{
    if (!g_sel_user) return 0;   /* 只有用户按过 ↑/↓/滚轮才算选中 */
    if (!g_has_cmds || g_sel < 0 || g_sel >= g_ncmds) return 0;
    return tui_cmd_match(g_sel, g_line[0] == '/' ? g_line + 1 : "");
}

/* 把输入行补成 "/名字 "（带尾空格，补完即关闭候选、可以再回车执行）。 */
static void tui_fill_cmd(int idx)
{
    if (idx < 0 || idx >= g_ncmds) return;
    snprintf(g_line, sizeof(g_line), "/%s ", g_cmds[idx].name);
    g_len = strlen(g_line);
    g_sel = idx;
    g_sel_user = 0;
    g_dirty = 1;
}

/* E322：Tab 补全。选中项优先；只有一个匹配直接补全；多个匹配先补到公共
 * 前缀，公共前缀已经到底就往下挪一格给可见反馈。普通文本状态下 Tab 不入行，
 * 空行按一次 Tab 相当于敲 "/" 打开候选。 */
static void tui_tab_complete(void)
{
    if (!g_has_cmds) return;
    if (g_line[0] != '/' || memchr(g_line, ' ', g_len)) {
        if (g_len == 0) {
            g_line[0] = '/'; g_line[1] = 0; g_len = 1; g_sel = 0; g_dirty = 1;
        }
        return;
    }
    const char *prefix = g_line + 1;
    int first = -1, last = -1, n = 0;
    for (int i = 0; i < g_ncmds; i++) {
        if (!tui_cmd_match(i, prefix)) continue;
        if (first < 0) first = i;
        last = i;
        n++;
    }
    if (n <= 0) return;
    if (tui_sel_valid() && strcmp(prefix, g_cmds[g_sel].name)) { tui_fill_cmd(g_sel); return; }
    if (n == 1) { tui_fill_cmd(first); return; }
    char common[48];
    snprintf(common, sizeof(common), "%s", g_cmds[first].name);
    for (int i = first + 1; i <= last; i++) {
        if (!tui_cmd_match(i, prefix)) continue;
        size_t k = 0;
        while (common[k] && g_cmds[i].name[k] && common[k] == g_cmds[i].name[k]) k++;
        common[k] = 0;
    }
    if (strlen(common) > strlen(prefix)) {
        snprintf(g_line, sizeof(g_line), "/%s", common);
        g_len = strlen(g_line);
        g_sel = first;
        g_dirty = 1;
        return;
    }
    tui_move_sel(1);
    g_dirty = 1;
}

/* E306：终端把滚轮报成鼠标按键 64/65。没有这一步，鼠标滚动在 TUI 里
 * 既不会翻历史，SGR 参数还会被当普通字符塞进输入行。命令候选打开时让滚轮
 * 移动候选，和 ↑/↓ 一致；否则一次滚轮按 3 条历史翻，贴近终端天然 3 行步长。 */
static int tui_wheel_dir(int btn)
{
    /* SGR/X10 的滚轮位是 0x40；低两位 0/1 区分上/下。带 Shift/Ctrl 时
     * 终端会加 4/8/16，不能只认裸 64/65。 */
    if (!(btn & 0x40)) return 0;
    if ((btn & 0x03) == 0) return 1;
    if ((btn & 0x03) == 1) return -1;
    return 0;
}

static void tui_mouse_wheel(int up)
{
    if (tui_palette_open()) {
        tui_move_sel(up ? -1 : 1);
        g_dirty = 1;
        return;
    }
    g_view += up ? 3 : -3;
    if (g_view < 0) g_view = 0;
    g_dirty = 1;
}

/* E305：终端行列数不再写死。客户端把真实窗口尺寸用 OSC 帧送进来，
 * 服务端按宽度折行、按高度决定历史区；一条历史占几行也按真实列宽算，
 * 否则 220 字节的推理在 80 列终端会折成 3 行，13 条就顶穿 24 行窗口。 */
static int tui_char_width(const char *p, int *bytes)
{
    unsigned char c = (unsigned char)p[0];
    if (c < 0x80) {
        *bytes = 1;
        return c == '\t' ? 4 : 1;
    }
    uint32_t cp = 0;
    int n = 0;
    if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
    else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 4; }
    else { *bytes = 1; return 1; }
    for (int i = 1; i < n; i++) {
        if (((unsigned char)p[i] & 0xC0) != 0x80) { *bytes = 1; return 1; }
        cp = (cp << 6) | ((unsigned char)p[i] & 0x3F);
    }
    *bytes = n;
    /* 常见东亚宽字符：CJK、假名、韩文、全角、常见 emoji。其余按 1 列。 */
    if (cp == 0x200B || (cp >= 0x0300 && cp <= 0x036F) || cp == 0xFE0F) return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) ||
        (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE19) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1FAFF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD)) return 2;
    return 1;
}

/* 按终端列宽截一段 UTF-8，保证不会切出半个汉字。 */
static void tui_clip(const char *s, int cols, char *out, size_t cap)
{
    int w = 0;
    size_t o = 0;
    while (*s && o + 1 < cap) {
        int n = 1, cw = tui_char_width(s, &n);
        if (w + cw > cols) break;
        if (o + (size_t)n + 1 > cap) break;
        memcpy(out + o, s, (size_t)n);
        o += (size_t)n;
        s += n;
        w += cw;
    }
    out[o] = 0;
}

/* 一条历史按真实列宽折成几行；空行也算 1 行。 */
static int tui_text_rows(const char *s, int cols)
{
    if (!s || !*s) return 1;
    int rows = 0;
    do {
        int w = 0;
        rows++;
        while (*s) {
            int n = 1, cw = tui_char_width(s, &n);
            if (w + cw > cols && w > 0) break;
            w += cw;
            s += n;
        }
    } while (*s);
    return rows;
}

/* 按真实列宽输出一条历史；每段自己加换行，终端不会额外折行。 */
static void tui_emit_wrapped(char *out, size_t cap, size_t *used, const char *s, int cols)
{
    if (!s || !*s) { app(out, cap, used, "\r\n"); return; }
    do {
        int w = 0;
        const char *start = s;
        while (*s) {
            int n = 1, cw = tui_char_width(s, &n);
            if (w + cw > cols && w > 0) break;
            w += cw;
            s += n;
        }
        app(out, cap, used, "%.*s\r\n", (int)(s - start), start);
    } while (*s);
}

/* E307：一条历史比历史区还高时，不能整条原样吐出去。旧实现回退到
 * “至少显示最新一条”，但一条 240 字节的 AI> 在 40 列、12 行终端会折 7 行；
 * 3 行头 + 7 行历史 + 3 行脚 = 13 行，输入行和提示行被顶出窗口。
 * 这里按剩余行预算显示“末尾 max_rows 行”，超出时第一行给折叠提示；
 * 末尾优先，因为用户最关心刚产生的输出。返回实际占用行数。 */
static int tui_emit_wrapped_tail(char *out, size_t cap, size_t *used,
                                 const char *s, int cols, int max_rows)
{
    if (max_rows <= 0) return 0;
    int total = tui_text_rows(s, cols);
    if (total <= max_rows) {
        tui_emit_wrapped(out, cap, used, s, cols);
        return total;
    }

    int use_marker = max_rows >= 2;
    int show = max_rows - (use_marker ? 1 : 0);
    if (show < 1) show = 1;
    int skip = total - show;
    if (use_marker)
        app(out, cap, used, "\033[2m… 前部已折叠，显示末尾\033[0m\r\n");

    const char *p = s;
    int line = 0;
    do {
        int w = 0;
        const char *start = p;
        while (*p) {
            int n = 1, cw = tui_char_width(p, &n);
            if (w + cw > cols && w > 0) break;
            w += cw;
            p += n;
        }
        if (line >= skip)
            app(out, cap, used, "%.*s\r\n", (int)(p - start), start);
        line++;
    } while (*p);
    return max_rows;
}

static void tui_rule(char *out, size_t cap, size_t *used, int cols)
{
    app(out, cap, used, "\033[2m");
    for (int i = 0; i < cols - 1; i++) app(out, cap, used, "─");
    app(out, cap, used, "\033[0m\r\n");
}

/* agentos-tui 发来的窗口尺寸：ESC ] AGO;<rows>;<cols> BEL。
 * 只用控制帧，不占用普通输入字节；客户端 resize 时重发。 */
static void tui_set_size(const char *osc)
{
    int r = 0, c = 0;
    if (sscanf(osc, "AGO;%d;%d", &r, &c) != 2) return;
    if (r < 2) r = 2;
    if (r > 300) r = 300;
    if (c < 20) c = 20;
    if (c > 500) c = 500;
    if (r != g_rows || c != g_cols) {
        g_rows = r;
        g_cols = c;
        g_dirty = 1;
        logline("tui: 终端尺寸 %dx%d", g_rows, g_cols);
    }
}

static void tui_screen(ui_state_t *s, char *out, size_t cap)
{
    size_t u = 0;
    int rows = g_rows;
    int cols = g_cols;
    if (rows < 8) rows = 8;
    if (cols < 20) cols = 20;
    int wrap = cols > 2 ? cols - 1 : 1;
    char line[512], vis[512];

    app(out, cap, &u, "\033[?25l\033[H\033[2J");
    if (cols >= 40)
        app(out, cap, &u, "\033[1;36m AgentOS\033[0m  \033[2mSSH 对话终端\033[0m\r\n");
    else
        app(out, cap, &u, "\033[1;36m AgentOS\033[0m\r\n");
    snprintf(line, sizeof(line), " 模型 %s  后端 %s  历史 %d 行%s",
             s->model[0] ? s->model : "-", s->backend[0] ? s->backend : "-",
             s->hist.n, s->busy ? "  思考中…" : "");
    tui_clip(line, wrap, vis, sizeof(vis));
    app(out, cap, &u, "%s\r\n", vis);
    tui_rule(out, cap, &u, cols);

    /* 历史区高度按真实窗口算；一条历史按真实列宽折行，不再默认占 1 行。 */
    int palette = tui_palette_open() && g_has_cmds;
    int pal_first = -1, pal_last = -1, pal_matches = 0;
    if (palette) {
        const char *prefix = g_line + 1;
        for (int i = 0; i < g_ncmds; i++) {
            if (*prefix && strncmp(g_cmds[i].name, prefix, strlen(prefix))) continue;
            if (pal_first < 0) pal_first = i;
            pal_last = i;
            pal_matches++;
        }
    }
    /* 固定 3 行头 + 3 行脚（分隔线、输入行、提示行）；候选条再占自己的行。 */
    int pal_limit = 0, pal_rows = 0;
    if (palette) {
        /* 3 行头 + 至少 1 行历史 + 3 行脚之外，剩下的行才能给候选条。 */
        pal_limit = rows - 8;
        if (pal_limit < 1) pal_limit = 1;
        if (pal_limit > 8) pal_limit = 8;
        pal_rows = 1 + (pal_first >= 0 ? (pal_matches < pal_limit ? pal_matches : pal_limit) : 1);
    }
    int body = rows - 6 - pal_rows;
    /* E307：8 行终端打开候选条时，头 3 + 脚 3 + 候选 2 已经占满 8 行；
     * 旧代码把 body 强行抬到 1，整屏变成 9 行。这里允许历史区为 0，
     * 候选条优先，屏幕仍严格等于 rows。 */
    if (body < 0) body = 0;

    if (g_view < 0) g_view = 0;
    /* 上翻上限不是 n-1：那会在“整段历史本来就能一屏放下”时把最新页跳成只剩最老一条。
     * 先算从最老一条开始能放多少条，g_view 最多藏掉“最新侧放不下”的那些条。 */
    int max_view = 0;
    if (s->hist.n > 0) {
        int fit = 0, fit_rows = 0;
        while (fit < s->hist.n) {
            int r = tui_text_rows(s->hist.text[fit], wrap);
            if (fit_rows + r > body && fit > 0) break;
            fit_rows += r;
            fit++;
        }
        max_view = s->hist.n - fit;
    }
    if (g_view > max_view) g_view = max_view;
    int end = s->hist.n - g_view;
    if (end < 0) end = 0;
    if (end > s->hist.n) end = s->hist.n;
    int start = end, used = 0;
    while (start > 0) {
        int r = tui_text_rows(s->hist.text[start - 1], wrap);
        if (used + r > body && used > 0) break;
        start--;
        used += r;
    }
    if (start == end && end > 0) {
        /* 单条历史比整屏还高：至少显示最新一条，不能空白。 */
        start--;
        used = tui_text_rows(s->hist.text[start], wrap);
    }
    g_page = end - start;
    if (g_page < 1) g_page = 1;
    /* E307：按历史区剩余行预算逐条输出；任何一条超过剩余行数时只画末尾，
     * 保证 3 行头 + 历史 + 3 行脚严格等于终端行数。 */
    int budget = body;
    for (int i = start; i < end && budget > 0; i++) {
        int r = tui_text_rows(s->hist.text[i], wrap);
        if (r > budget) {
            tui_emit_wrapped_tail(out, cap, &u, s->hist.text[i], wrap, budget);
            budget = 0;
            break;
        }
        tui_emit_wrapped(out, cap, &u, s->hist.text[i], wrap);
        budget -= r;
    }
    if (s->hist.n == 0)
        app(out, cap, &u, "\033[2m（还没有对话，输入 / 选择命令，或直接提问）\033[0m\r\n");

    if (palette) {
        if (pal_first < 0) {
            app(out, cap, &u, "\033[2m 无匹配命令；输入空格按普通文本发送\033[0m\r\n");
        } else {
            if (g_sel < pal_first || g_sel > pal_last) g_sel = pal_first;
            app(out, cap, &u, "\033[2m 命令（↑/↓选择，Tab/回车补全；再回车执行）\033[0m\r\n");
            /* 候选超过一屏时，窗口跟着 g_sel 走；否则 ↓ 到第 9 条以后
             * 选中项会跑出可视区，屏幕上连 ">" 都看不到。滚轮走同一条路径。 */
            int pal_show_first = pal_first;
            if (g_sel - pal_first + 1 > pal_limit)
                pal_show_first = g_sel - pal_limit + 1;
            int shown = 0;
            for (int i = pal_show_first; i <= pal_last && shown < pal_limit; i++) {
                if (*g_line && g_line[0] == '/' &&
                    strncmp(g_cmds[i].name, g_line + 1, strlen(g_line + 1))) continue;
                snprintf(line, sizeof(line), "%s/%s  %s",
                         i == g_sel ? " > " : "   ", g_cmds[i].name, g_cmds[i].desc);
                tui_clip(line, wrap, vis, sizeof(vis));
                if (i == g_sel) app(out, cap, &u, "\033[1;33m%s\033[0m\r\n", vis);
                else app(out, cap, &u, "%s\r\n", vis);
                shown++;
            }
        }
    }

    tui_rule(out, cap, &u, cols);
    snprintf(line, sizeof(line), "你> %s", g_line);
    tui_clip(line, wrap, vis, sizeof(vis));
    app(out, cap, &u, "\033[1;33m%s\033[0m\r\n", vis);
    if (s->busy)
        snprintf(line, sizeof(line), "思考中…（↑/↓、PgUp/PgDn、滚轮翻历史）");
    else
        snprintf(line, sizeof(line), "回车发送；Tab 补全；exit 断开；/ 命令；↑/↓/PgUp/PgDn/滚轮 历史");
    tui_clip(line, wrap, vis, sizeof(vis));
    app(out, cap, &u, "\033[2m%s\033[0m", vis);
    app(out, cap, &u, "\033[?25h");
}

static void tui_send_screen(ui_state_t *s)
{
    if (g_conn < 0) return;
    char buf[65536];
    tui_screen(s, buf, sizeof(buf));
    size_t n = strlen(buf), off = 0;
    int waits = 0;
    while (off < n) {
        ssize_t w = write(g_conn, buf + off, n - off);
        if (w > 0) { off += (size_t)w; waits = 0; continue; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            /* 非阻塞 socket 发送缓冲满时不能直接 close：流式推理每 150 ms
             * 重绘一次整屏，客户端稍慢就会 EAGAIN，旧代码会把 SSH 会话断掉。 */
            if (++waits > 20) { close(g_conn); g_conn = -1; return; }
            struct pollfd pfd = { .fd = g_conn, .events = POLLOUT };
            poll(&pfd, 1, 50);
            continue;
        }
        close(g_conn); g_conn = -1; return;
    }
}

int tui_server_start(void)
{
    char path[256];
    if (tui_sock_path(path, sizeof(path)) != 0) return -1;
    tui_load_cmds();
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { logline("tui: socket 失败 errno=%d", errno); return -1; }
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a)); a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 4) != 0) {
        logline("tui: bind/listen %s 失败 errno=%d", path, errno);
        close(fd); return -1;
    }
    chmod(path, 0600);
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    g_listen = fd;
    logline("tui: 监听 %s（SSH 登录进入同一对话框）", path);
    return 0;
}

static void tui_del_char(void)
{
    if (!g_len) return;
    g_len--;
    while (g_len > 0 && (g_line[g_len] & 0xC0) == 0x80) g_len--;
    g_line[g_len] = 0;
    g_sel_user = 0;
    g_dirty = 1;
}

/* 历史/状态变化时 TUI 必须自己重绘：不能等用户再敲一个键才刷新。
 * 旧实现把签名检查放在 read() 成功之后，SSH 连接空闲时 read 返回 EAGAIN
 * 就直接 return；异步推理结束了也不画，用户要按一下键才看到思考和终答。 */
static void tui_maybe_redraw(ui_state_t *s)
{
    if (g_conn < 0) return;
    unsigned long sig = s->hist.rev * 131 + (unsigned long)s->hist.n * 7 + (s->busy ? 3 : 0) + (unsigned long)s->status[0];
    if (g_dirty || sig != g_sig) { g_sig = sig; g_dirty = 0; tui_send_screen(s); }
}

void tui_server_poll(ui_state_t *s, fb_t *fb, text_t *tx, int have_font, tui_submit_fn submit)
{
    if (g_listen < 0) return;
    if (g_conn < 0) {
        int c = accept(g_listen, NULL, NULL);
        if (c >= 0) {
            /* SSH 连接必须非阻塞：否则主循环会卡在 read(g_conn) 等用户按键，
             * 异步推理结束了也不会 poll/重绘，用户要再按一个键才看到答案。 */
            int cfl = fcntl(c, F_GETFL, 0);
            fcntl(c, F_SETFL, cfl | O_NONBLOCK);
            g_conn = c; g_len = 0; g_line[0] = 0; g_sig = 0; g_dirty = 1; g_sel = 0; g_sel_user = 0; g_esc = 0; g_view = 0;
            g_page = 1; g_rows = 24; g_cols = 80; g_osc_len = 0;
            g_csi_len = 0; g_x10_len = 0;
            tui_send_screen(s);
            logline("tui: SSH 客户端已连接（非阻塞）");
        }
    }
    if (g_conn < 0) return;
    char buf[256];
    ssize_t n = read(g_conn, buf, sizeof(buf));
    if (n == 0) { close(g_conn); g_conn = -1; logline("tui: SSH 客户端断开"); return; }
    if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            close(g_conn); g_conn = -1;
        } else {
            tui_maybe_redraw(s);
        }
        return;
    }
    int completed = 0;
    for (ssize_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)buf[i];
        if (g_esc == 1) {
            if (c == '[') { g_esc = 2; continue; }
            if (c == 'O') { g_esc = 3; continue; }
            if (c == ']') { g_esc = 6; g_osc_len = 0; continue; }
            g_esc = 0;
        } else if (g_esc == 6) {
            if (c == 0x07) {
                g_osc[g_osc_len] = 0;
                if (!strncmp(g_osc, "AGO;", 4)) tui_set_size(g_osc);
                g_esc = 0; g_osc_len = 0; g_dirty = 1;
                continue;
            }
            if (g_osc_len + 1 < sizeof(g_osc)) g_osc[g_osc_len++] = (char)c;
            continue;
        } else if (g_esc == 7) {
            /* SGR 鼠标：ESC [ < button ; x ; y M（按下）或 m（释放）。
             * 这里只消费滚轮；点击/拖动等其它鼠标事件一律吞掉，不能落进输入行。 */
            if (c == 'M' || c == 'm') {
                int btn = -1, x = 0, y = 0;
                g_csi[g_csi_len] = 0;
                if (sscanf(g_csi, "%d;%d;%d", &btn, &x, &y) == 3 && btn >= 0) {
                    (void)x; (void)y;
                    int dir = tui_wheel_dir(btn);
                    if (dir) tui_mouse_wheel(dir > 0);
                }
                g_esc = 0; g_csi_len = 0; g_dirty = 1;
                continue;
            }
            if ((c >= '0' && c <= '9') || c == ';') {
                if (g_csi_len + 1 < sizeof(g_csi)) g_csi[g_csi_len++] = (char)c;
                else g_csi_len = 0;
                continue;
            }
            g_esc = 0; g_csi_len = 0; g_dirty = 1;
            continue;
        } else if (g_esc == 8) {
            /* X10 鼠标：ESC [ M b x y，b=0x60/0x61 为滚轮上/下。 */
            g_x10[g_x10_len++] = c;
            if (g_x10_len == 3) {
                int btn = (int)g_x10[0] - 32;
                int dir = tui_wheel_dir(btn);
                if (dir) tui_mouse_wheel(dir > 0);
                g_esc = 0; g_x10_len = 0; g_dirty = 1;
            }
            continue;
        } else if (g_esc == 2) {
            if (c == 'A') {
                if (tui_palette_open()) tui_move_sel(-1);
                else { g_view++; g_dirty = 1; }
            } else if (c == 'B') {
                if (tui_palette_open()) tui_move_sel(1);
                else { g_view--; if (g_view < 0) g_view = 0; g_dirty = 1; }
            } else if (c == '<') { g_esc = 7; g_csi_len = 0; continue; }
            else if (c == 'M') { g_esc = 8; g_x10_len = 0; continue; }
            else if (c == '5') { g_esc = 4; continue; }   /* PgUp: ESC [ 5 ~ */
            else if (c == '6') { g_esc = 5; continue; }   /* PgDn: ESC [ 6 ~ */
            g_esc = 0; g_dirty = 1; continue;
        } else if (g_esc == 3) {
            if (c == 'A') {
                if (tui_palette_open()) tui_move_sel(-1);
                else { g_view++; g_dirty = 1; }
            } else if (c == 'B') {
                if (tui_palette_open()) tui_move_sel(1);
                else { g_view--; if (g_view < 0) g_view = 0; g_dirty = 1; }
            }
            g_esc = 0; g_dirty = 1; continue;
        } else if (g_esc == 4) {
            if (c == '~') { g_view += g_page; g_dirty = 1; }
            g_esc = 0; continue;
        } else if (g_esc == 5) {
            if (c == '~') { g_view -= g_page; if (g_view < 0) g_view = 0; g_dirty = 1; }
            g_esc = 0; continue;
        } else if (c == 0x1b) { g_esc = 1; continue; }

        if (c == '\r' || c == '\n') {
            while (g_len && (g_line[g_len-1] == '\r' || g_line[g_len-1] == ' ')) { g_len--; }
            g_line[g_len] = 0;
            if (!strcmp(g_line, "exit") || !strcmp(g_line, "quit")) {
                close(g_conn); g_conn = -1; logline("tui: 客户端 exit");
                return;
            }
            /* "/ "：斜杠后一个空格，按普通文本；把斜杠和空格去掉后送模型。 */
            if (g_len >= 2 && g_line[0] == '/' && g_line[1] == ' ') {
                char prompt[512];
                snprintf(prompt, sizeof(prompt), "%s", g_line + 2);
                if (prompt[0]) {
                    snprintf(s->input, sizeof(s->input), "%s", prompt);
                    logline("tui: 普通文本 \"%s\"", s->input);
                    submit(s, fb, tx, have_font);
                }
            } else if (tui_palette_open() && g_has_cmds) {
                /* E322：先用 ↑/↓ 选中的候选；只有选中项不匹配前缀时才退回
                 * 第一个匹配。已经补全成完整命令名时，再回车才是执行。 */
                int idx = tui_sel_valid() ? g_sel : tui_first_match(g_line + 1);
                if (idx >= 0) {
                    if (!strcmp(g_line + 1, g_cmds[idx].name)) {
                        snprintf(s->input, sizeof(s->input), "%s", g_line);
                        logline("tui: 命令 \"%s\"", s->input);
                        submit(s, fb, tx, have_font);
                    } else {
                        tui_fill_cmd(idx);
                        completed = 1;
                    }
                } else {
                    /* 没有匹配命令：原样保留输入，等用户改前缀或补空格走普通文本。 */
                    completed = 1;
                }
            } else if (g_len) {
                snprintf(s->input, sizeof(s->input), "%s", g_line);
                logline("tui: 输入 \"%s\"", s->input);
                submit(s, fb, tx, have_font);
            }
            if (!completed) { g_len = 0; g_line[0] = 0; g_sel = 0; g_view = 0; g_dirty = 1; }
        } else if (c == 0x7f || c == 8) {
            tui_del_char();
        } else if (c == '\t') {
            /* E322：Tab 不再作为字符塞进输入行（旧实现会把 0x09 写进 g_line，
             * 终端显示成跳格，回车还会把控制字符一起送去模型）。 */
            tui_tab_complete();
        } else if (c >= 0x20) {
            if (g_len + 1 < sizeof(g_line)) {
                g_line[g_len++] = (char)c;
                g_line[g_len] = 0;
                g_sel_user = 0;
                g_dirty = 1;
            }
        }
    }
    tui_maybe_redraw(s);
}
