/* engine.c — 推理引擎带 pty 的驱动器
 *
 * 为什么必须用 pty：llama.cpp 的 CLI 前端把界面写到 /dev/tty，
 * 而不是 stdout。没有控制终端时它一句都不打印（还会正常 exit 0），
 * 任何 popen/重定向都拿不到内容。给它一个 pty 既解决采集，
 * 也顺便拿到了逐字流式输出，正好喂给对话框。
 */
#include "agentos.h"
#include "engine.h"

#include "pty.h"      /* 向后兼容头 */
#include "termios.h"
#include "sys/ioctl.h"
#include "sys/wait.h"
#include "fcntl.h"
#include "poll.h"
#include "errno.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "unistd.h"

#define MAX_READ 4096

int g_eng_status = -999, g_eng_raw = 0;

/* 去掉 ANSI 转义、回车、制表，只留可绘制的 UTF-8 文本 */
static size_t scrub(const char *in, size_t n, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == 0x1b) {                       /* ESC [ ... m 之类，整段丢掉 */
            i++;
            if (i < n && in[i] == '[') {
                i++;
                while (i < n && !((in[i] >= 'A' && in[i] <= 'Z') || (in[i] >= 'a' && in[i] <= 'z'))) i++;
            }
            continue;
        }
        if (c == '\r') { out[o++] = '\n'; continue; }   /* 进度条是用 \r 覆写的，转成换行才不会丢内容 */
        if (c == '\t') { out[o++] = ' '; continue; }
        if (c == '\b') { if (o) o--; continue; }
        out[o++] = (char)c;
    }
    out[o] = 0;
    return o;
}

/* 引擎输出的噪声行（进度条、日志、统计） */
static int is_noise(const char *line)
{
    static const char *pat[] = {
        "llama_", "ggml_", "load time", "load_tensors", "print_info", "init:",
        "Prompt:", "Generation:", "Exiting", "Loading model", "AMX is not",
        "available commands", "/read", "/glob", "/exit", "/help", "-h,",
        "> ", NULL
    };
    for (int i = 0; pat[i]; i++) {
        const char *p = strstr(line, pat[i]);
        if (p) {
            /* "> " 只允许出现在行首，避免误伤正文 */
            if (pat[i][0] == '>' && p != line) continue;
            return 1;
        }
    }
    return 0;
}

int engine_start(eng_proc_t *ep, const char *model, const char *prompt, int n_predict, int threads)
{
    char path[512];
    snprintf(path, sizeof(path), "%s", "/opt/agentos/bin/llama-cli");

    struct winsize ws = { .ws_row = 40, .ws_col = 120, .ws_xpixel = 0, .ws_ypixel = 0 };
    int master = -1;
    pid_t pid = forkpty(&master, NULL, NULL, &ws);
    if (pid < 0) return -1;

    if (pid == 0) {
        setenv("TERM", "dumb", 1);
        setenv("NO_COLOR", "1", 1);
        char *argv[] = {
            path,
            "-m", (char *)model,
            "-p", (char *)prompt,
            "-n", NULL, "-t", NULL,
            "--no-warmup", "--no-display-prompt", "-st", "--no-perf", "--log-disable",
            NULL
        };
        char nb[16], tb[16];
        snprintf(nb, sizeof(nb), "%d", n_predict);
        snprintf(tb, sizeof(tb), "%d", threads);
        argv[6] = nb; argv[8] = tb;   /* 下标必须对准 -n / -t 后面的 NULL 占位 */
        execv(path, argv);
        _exit(127);
    }

    ep->master = master; ep->pid = pid;
    return 0;
}

/* 读一块可显示文本；返回写入 out 的字节数，EOF 返回 -1 */
int engine_read(eng_proc_t *ep, char *out, size_t cap)
{
    char raw[MAX_READ];
    ssize_t r = read(ep->master, raw, sizeof(raw));
    if (r <= 0) return (r == 0) ? -1 : -2;
    g_eng_raw += (int)r;
    {   /* 原样留档，排查「有输出但被过滤光」时用 */
        FILE *dbg = fopen("/tmp/.eng", "a");
        if (dbg) { fwrite(raw, 1, (size_t)r, dbg); fclose(dbg); }
    }
    return (int)scrub(raw, (size_t)r, out, cap);
}

int engine_reap(eng_proc_t *ep)
{
    int st = 0;
    if (ep->master >= 0) { close(ep->master); ep->master = -1; }
    waitpid(ep->pid, &st, 0);
    g_eng_status = WIFEXITED(st) ? WEXITSTATUS(st) : -(WTERMSIG(st));
    return g_eng_status;
}

/* 阻塞跑完一轮，把清洗后的正文拼到 out；返回正文字节数 */
int engine_ask(eng_proc_t *ep, const char *model, const char *prompt,
               int n_predict, int threads, char *out, size_t cap, long timeout_ms)
{
    unlink("/tmp/.eng"); g_eng_raw = 0; g_eng_status = -999;
    if (engine_start(ep, model, prompt, n_predict, threads) != 0) return -1;

    size_t used = 0; char chunk[512]; long waited = 0;
    struct pollfd pfd = { .fd = ep->master, .events = POLLIN };

    while (waited < timeout_ms) {
        int pr = poll(&pfd, 1, 100);
        waited += 100;
        if (pr <= 0) continue;
        int n = engine_read(ep, chunk, sizeof(chunk));
        if (n == -1) break;
        if (n <= 0) continue;

        /* 逐行过滤噪声，正文按行保留 */
        char *save = NULL;
        for (char *line = strtok_r(chunk, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            if (!*line || is_noise(line)) continue;
            size_t l = strlen(line);
            if (used + l + 2 >= cap) break;
            memcpy(out + used, line, l); used += l; out[used++] = '\n';
        }
    }
    out[used] = 0;
    engine_reap(ep);
    return (int)used;
}
