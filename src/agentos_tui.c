/* agentos_tui.c — SSH 登录 shell：把 PTY 接到 PID1 的 /var/agent/tui.sock。
 * 非交互命令（ssh host cmd / scp）必须回退到 /bin/sh，否则远端运维脚本会坏。
 * 终端设成 raw：退格、↑/↓ 都原样送 PID1，由 TUI 自己做行编辑和命令候选。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>
#include <signal.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <errno.h>

static volatile sig_atomic_t g_winch;
static volatile sig_atomic_t g_stop;

static void on_winch(int sig)
{
    (void)sig;
    g_winch = 1;
}

static void on_stop(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* E306：打开/关闭终端鼠标上报。只报按键（1000）并用 SGR 扩展坐标（1006），
 * 这样滚轮能以 ESC [ < 64/65 ; x ; y M 到 PID1；退出时恢复，不把本地终端
 * 留在鼠标捕获模式。 */
static void mouse_mode(int on)
{
    const char *s = on ? "\033[?1000h\033[?1006h" : "\033[?1000l\033[?1006l";
    size_t n = strlen(s), off = 0;
    while (off < n) {
        ssize_t w = write(STDOUT_FILENO, s + off, n - off);
        if (w > 0) { off += (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        break;
    }
}

/* 把真实 PTY 行列数发给 PID1。服务端据此决定历史区高度与折行宽度；
 * 不这样做，SSH 窗口无论多大都只画 13 条历史。 */
static int send_size(int fd)
{
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 ||
        ws.ws_row == 0 || ws.ws_col == 0) return -1;
    char b[64];
    int n = snprintf(b, sizeof(b), "\033]AGO;%u;%u\007",
                     (unsigned)ws.ws_row, (unsigned)ws.ws_col);
    if (n <= 0) return -1;
    size_t off = 0;
    while (off < (size_t)n) {
        ssize_t w = write(fd, b + off, (size_t)n - off);
        if (w > 0) { off += (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        return -1;
    }
    return 0;
}

static int connect_tui(void)
{
    const char *paths[] = { "/var/agent/tui.sock", "/tmp/tui.sock", NULL };
    for (int i = 0; paths[i]; i++) {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        struct sockaddr_un a;
        memset(&a, 0, sizeof(a)); a.sun_family = AF_UNIX;
        snprintf(a.sun_path, sizeof(a.sun_path), "%s", paths[i]);
        if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) return fd;
        close(fd);
    }
    return -1;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "-c")) {
        execl("/bin/sh", "sh", "-c", argv[2], (char *)NULL);
        _exit(127);
    }
    signal(SIGPIPE, SIG_IGN);
    int fd = connect_tui();
    if (fd < 0) {
        fprintf(stderr, "agentos-tui: 连不上 /var/agent/tui.sock（PID1 未启动 TUI 服务）\r\n");
        execl("/bin/sh", "sh", (char *)NULL);
        _exit(127);
    }
    struct termios oldt, raw;
    int have_tty = isatty(0) && tcgetattr(0, &oldt) == 0;
    if (have_tty) {
        raw = oldt;
        raw.c_lflag &= ~(ICANON | ECHO | IEXTEN);   /* 保留 ISIG，Ctrl+C 仍能断 */
        raw.c_iflag &= ~(ICRNL | IXON);
        raw.c_cc[VMIN] = 1; raw.c_cc[VTIME] = 0;
        tcsetattr(0, TCSANOW, &raw);
        signal(SIGWINCH, on_winch);
        signal(SIGHUP, on_stop);
        signal(SIGTERM, on_stop);
        signal(SIGINT, on_stop);
        mouse_mode(1);
        send_size(fd);
    }
    struct pollfd p[2];
    p[0].fd = 0; p[0].events = POLLIN;
    p[1].fd = fd; p[1].events = POLLIN;
    for (;;) {
        if (g_stop) break;
        int r = poll(p, 2, -1);
        if (g_winch) { g_winch = 0; send_size(fd); }
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (p[0].revents & POLLIN) {
            char b[512];
            ssize_t n = read(0, b, sizeof(b));
            if (n <= 0) break;
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(fd, b + off, (size_t)(n - off));
                if (w <= 0) { if (errno == EINTR) continue; goto done; }
                off += w;
            }
        }
        if (p[1].revents & POLLIN) {
            char b[4096];
            ssize_t n = read(fd, b, sizeof(b));
            if (n <= 0) break;
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(1, b + off, (size_t)(n - off));
                if (w <= 0) { if (errno == EINTR) continue; goto done; }
                off += w;
            }
        }
        if ((p[0].revents | p[1].revents) & (POLLHUP | POLLERR)) break;
    }
done:
    if (have_tty) {
        mouse_mode(0);
        tcsetattr(0, TCSANOW, &oldt);
    }
    close(fd);
    return 0;
}
