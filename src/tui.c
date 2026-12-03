/* tui.c — SSH 登录后的终端界面（ANSI 文本，不依赖 framebuffer）。
 *
 * PID1 在 /var/agent/tui.sock 上监听；SSH 登录的 shell 是 agentos-tui，
 * 它把终端字节转发给 PID1，PID1 用同一份 ui_state_t 渲染状态栏、历史和输入行。
 * 这样 SSH 连上来看到的是同一个 AgentOS 对话框，而不是裸 /bin/sh。
 *
 * 终端按键：输入 / 打开命令候选，↑/↓ 选择，回车补全；再回车执行。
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
static int g_esc;
static int g_view;      /* 历史从底部上翻的条数；PgUp/PgDn 调整 */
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

static int tui_first_match(const char *prefix)
{
    for (int i = 0; i < g_ncmds; i++)
        if (!prefix || !*prefix || !strncmp(g_cmds[i].name, prefix, strlen(prefix))) return i;
    return -1;
}

static void tui_move_sel(int dir)
{
    if (!g_has_cmds) return;
    const char *prefix = g_line[0] == '/' ? g_line + 1 : "";
    int start = g_sel, n = g_ncmds;
    for (int k = 0; k < n; k++) {
        g_sel = (g_sel + dir + n) % n;
        if (!prefix || !*prefix || !strncmp(g_cmds[g_sel].name, prefix, strlen(prefix))) return;
        if (g_sel == start) return;
    }
}

static void tui_screen(ui_state_t *s, char *out, size_t cap)
{
    size_t u = 0;
    app(out, cap, &u, "\033[?25l\033[H\033[2J");
    app(out, cap, &u, "\033[1;36m AgentOS\033[0m  \033[2mSSH 对话终端\033[0m\r\n");
    app(out, cap, &u, " 模型 %s  后端 %s  历史 %d 行%s\r\n",
        s->model[0] ? s->model : "-", s->backend[0] ? s->backend : "-",
        s->hist.n, s->busy ? "  思考中…" : "");
    app(out, cap, &u, "\033[2m────────────────────────────────────────────────────────────\033[0m\r\n");
    /* 不再按 110 字节硬截断：一条推理/回答在 init.c 里本来就切成 220 字节左右，
     * 这里再截一半会让用户只看到前半句。交给终端按真实列宽自动折行；
     * 历史超过一屏时用 PgUp/PgDn 按条翻页，最新一页始终从底部开始。 */
    int rows = 13;
    int max_start = s->hist.n > rows ? s->hist.n - rows : 0;
    if (g_view < 0) g_view = 0;
    if (g_view > max_start) g_view = max_start;
    int start = max_start - g_view;
    int end = start + rows;
    if (end > s->hist.n) end = s->hist.n;
    for (int i = start; i < end; i++) {
        const char *ln = s->hist.text[i];
        app(out, cap, &u, "%s\r\n", ln);
    }
    if (s->hist.n == 0) app(out, cap, &u, "\033[2m（还没有对话，输入 / 选择命令，或直接提问）\033[0m\r\n");

    if (tui_palette_open() && g_has_cmds) {
        const char *prefix = g_line + 1;
        int shown = 0, first = -1, last = -1;
        for (int i = 0; i < g_ncmds; i++) {
            if (*prefix && strncmp(g_cmds[i].name, prefix, strlen(prefix))) continue;
            if (first < 0) first = i;
            last = i;
            if (shown < 8) shown++;
        }
        if (first < 0) {
            app(out, cap, &u, "\033[2m 无匹配命令；输入空格按普通文本发送\033[0m\r\n");
        } else {
            if (g_sel < first || g_sel > last) g_sel = first;
            app(out, cap, &u, "\033[2m 命令（↑/↓选择，回车补全；再回车执行）\033[0m\r\n");
            int row = 0;
            for (int i = first; i <= last && row < 8; i++, row++) {
                if (*prefix && strncmp(g_cmds[i].name, prefix, strlen(prefix))) continue;
                if (i == g_sel) app(out, cap, &u, "\033[1;33m > /%s\033[0m  %.58s\r\n", g_cmds[i].name, g_cmds[i].desc);
                else app(out, cap, &u, "   /%s  \033[2m%.58s\033[0m\r\n", g_cmds[i].name, g_cmds[i].desc);
            }
        }
    }
    app(out, cap, &u, "\033[2m────────────────────────────────────────────────────────────\033[0m\r\n");
    app(out, cap, &u, "\033[1;33m你>\033[0m %s%s\r\n", g_line,
        s->busy ? "" : "\033[2m  （回车发送；exit 断开；/ 命令；PgUp/PgDn 历史）\033[0m");
    app(out, cap, &u, "\033[?25h");
}

static void tui_send_screen(ui_state_t *s)
{
    if (g_conn < 0) return;
    char buf[32768];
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
            g_conn = c; g_len = 0; g_line[0] = 0; g_sig = 0; g_dirty = 1; g_sel = 0; g_esc = 0; g_view = 0;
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
            g_esc = 0;
        } else if (g_esc == 2) {
            if (c == 'A') tui_move_sel(-1);
            else if (c == 'B') tui_move_sel(1);
            else if (c == '5') { g_esc = 4; continue; }   /* PgUp: ESC [ 5 ~ */
            else if (c == '6') { g_esc = 5; continue; }   /* PgDn: ESC [ 6 ~ */
            g_esc = 0; g_dirty = 1; continue;
        } else if (g_esc == 3) {
            if (c == 'A') tui_move_sel(-1);
            else if (c == 'B') tui_move_sel(1);
            g_esc = 0; g_dirty = 1; continue;
        } else if (g_esc == 4) {
            if (c == '~') { g_view += 13; g_dirty = 1; }
            g_esc = 0; continue;
        } else if (g_esc == 5) {
            if (c == '~') { g_view -= 13; if (g_view < 0) g_view = 0; g_dirty = 1; }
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
                /* 先补全；已是完整命令名则执行。 */
                if (g_sel >= 0 && g_sel < g_ncmds &&
                    !strcmp(g_line + 1, g_cmds[g_sel].name)) {
                    snprintf(s->input, sizeof(s->input), "%s", g_line);
                    submit(s, fb, tx, have_font);
                } else {
                    int idx = tui_first_match(g_line + 1);
                    if (idx < 0) idx = g_sel;
                    if (idx >= 0 && idx < g_ncmds) {
                        snprintf(g_line, sizeof(g_line), "/%s ", g_cmds[idx].name);
                        g_len = strlen(g_line);
                        g_sel = idx;
                        g_dirty = 1;
                        completed = 1;
                    }
                }
            } else if (g_len) {
                snprintf(s->input, sizeof(s->input), "%s", g_line);
                logline("tui: 输入 \"%s\"", s->input);
                submit(s, fb, tx, have_font);
            }
            if (!completed) { g_len = 0; g_line[0] = 0; g_sel = 0; g_view = 0; g_dirty = 1; }
        } else if (c == 0x7f || c == 8) {
            tui_del_char();
        } else if (c >= 0x20 || c == '\t') {
            if (g_len + 1 < sizeof(g_line)) {
                g_line[g_len++] = (char)c;
                g_line[g_len] = 0;
                g_dirty = 1;
            }
        }
    }
    tui_maybe_redraw(s);
}
