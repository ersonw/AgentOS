/* engine.c — 引擎服务端（llama-server）驱动
 *
 * 走 HTTP 而不是抓 CLI 的终端画面：
 *   llama-cli 是交互式 TUI，把内容写到 /dev/tty，还用 \r 原地重绘、
 *   打印菜单和 banner，从 pty 里抠正文既脆又脏（实测过）。
 *   llama-server 暴露 /v1/chat/completions，返回结构化 JSON，
 *   同一套代码对 CPU / CUDA / HIP / Vulkan 后端全都适用，
 *   以后接 MCP 工具调用也是这条通道。
 */
#include "agentos.h"
#include "engine.h"

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <errno.h>
#include <sys/wait.h>
#include <dirent.h>
#include <time.h>

int g_eng_status = -999, g_eng_raw = 0;

#include <stdarg.h>
static void log_eng(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    fputs("[engine] ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static int port(void) { const char *e = getenv("AGO_ENGINE_PORT"); return e ? atoi(e) : 18765; }
#define ENGINE_DEFAULT "/opt/agentos/bin/llama-server"

/* 引擎路径可用 AGO_ENGINE 覆盖：换引擎、换目录、或做故障注入测试都用它，
 * 不写死路径就不会出现"装在别处就起不来" */
static const char *engine_path(void)
{
    const char *e = getenv("AGO_ENGINE");
    return (e && *e) ? e : ENGINE_DEFAULT;
}
#define ENGINE engine_path()

static int tcp_ready(int ms)
{
    long spent = 0;
    while (spent < ms) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port()),
                                     .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
            if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) { close(fd); return 0; }
            close(fd);
        }
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 100 * 1000000L };
        nanosleep(&ts, NULL);
        spent += 100;
    }
    return -1;
}

/* 上一次运行没收干净的引擎会占着端口，让新进程"复用"到旧模型/旧后端上。
 * 这里按 /proc 扫出命令行含该端口号的 llama-server，只杀不是我们自己 fork 的那种。 */
static void kill_stale_engine(void)
{
    char pat[32];
    snprintf(pat, sizeof(pat), "--port %d", port());
    DIR *dp = opendir("/proc");
    if (!dp) return;
    struct dirent *e;
    while ((e = readdir(dp))) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%s/cmdline", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char cmd[512] = {0};
        size_t r = fread(cmd, 1, sizeof(cmd) - 1, f);
        fclose(f);
        (void)r;
        for (size_t i = 0; i < sizeof(cmd) - 1; i++) if (cmd[i] == 0 && i && cmd[i-1]) cmd[i] = ' ';
        if (!strstr(cmd, "llama-server") || !strstr(cmd, pat)) continue;
        pid_t pid = (pid_t)atoi(e->d_name);
        if (pid == getpid()) continue;
        fprintf(stderr, "[engine] 杀掉残留引擎 pid=%d\n", (int)pid);
        kill(pid, SIGTERM);
    }
    closedir(dp);
    for (int i = 0; i < 50 * 10; i++) {           /* 最多等 5s 让端口释放 */
        if (tcp_ready(100) != 0) break;
        usleep(100000);
    }
}

int engine_start(eng_proc_t *ep, const char *model, int threads, long timeout_ms)
{
    if (tcp_ready(100) == 0) {                  /* 同一次会话里在跑：复用 */
        return 0;
    }
    kill_stale_engine();
    if (tcp_ready(100) == 0) return 0;

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        char tb[16], cb[16], pb[16];
        snprintf(tb, sizeof(tb), "%d", threads);
        snprintf(cb, sizeof(cb), "%d", 2048);
        snprintf(pb, sizeof(pb), "%d", port());
        char *argv[] = {
            ENGINE, "-m", (char *)model,
            "--host", "127.0.0.1", "--port", pb,
            "-t", tb, "-c", cb, "-np", "1",
            "--no-warmup", "--no-webui", "--log-disable",
            NULL
        };
        {   /* 引擎自己的日志留档，起来失败时能回看 */
            int lf = open("/tmp/.srv.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (lf >= 0) { dup2(lf, 1); dup2(lf, 2); close(lf); }
        }
        execv(ENGINE, argv);
        {   FILE *e = fopen("/tmp/.exec_err", "w"); if (e) { fprintf(e, "execv(%s) failed, errno=%d\n", ENGINE, errno); fclose(e); } }
        _exit(127);
    }
    ep->pid = pid; ep->master = -1;

    /* 等端口就绪时同时盯着子进程：它要是 exec 失败早退了，
     * 没必要把整段超时耗完（慢机器上默认就是 2 分钟） */
    int ok = -1;
    for (long spent = 0; spent < timeout_ms; spent += 500) {
        if (tcp_ready(500) == 0) { ok = 0; break; }
        int st = 0;
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) {
            g_eng_status = WIFEXITED(st) ? WEXITSTATUS(st) : -3;
            log_eng("子进程提前退出 status=%d（exec 失败或启动即崩）", g_eng_status);
            break;
        }
    }
    if (ok != 0) {
        g_eng_status = (g_eng_status == 0) ? -2 : g_eng_status;
        FILE *e = fopen("/tmp/.exec_err", "r");   /* 有就说明 exec 就没成功，不是慢 */
        if (e) { char b[256]; if (fgets(b, sizeof(b), e)) log_eng("%s", b); fclose(e); }
        return -1;
    }
    g_eng_status = 0;
    return 0;
}

/* ---- 极简 HTTP/1.1 客户端（只处理 Content-Length 响应） ---- */

static int http_buf(char *out, size_t cap, int used, const char *s, size_t n)
{
    if (used + (int)n >= (int)cap) n = cap - used - 1;
    memcpy(out + used, s, n);
    return used + (int)n;
}

/* 从 JSON 里取 "content":"..."，处理 \" \n \\ 与 \uXXXX */
static int json_content(const char *src, char *out, size_t cap)
{
    const char *p = strstr(src, "\"content\":\"");
    if (!p) return -1;
    p += 11;
    size_t o = 0;
    while (*p && o + 4 < cap) {
        if (*p == '"') break;
        if (*p == '\\') {
            p++;
            switch (*p) {
            case 'n': out[o++] = '\n'; break;
            case 't': out[o++] = ' ';  break;
            case 'r': out[o++] = '\n'; break;
            case 'u': {
                unsigned v = 0;
                for (int i = 1; i <= 4 && p[i]; i++) {
                    v <<= 4;
                    char c = p[i];
                    v += (c >= '0' && c <= '9') ? (unsigned)(c - '0')
                       : (c >= 'a' && c <= 'f') ? (unsigned)(c - 'a' + 10)
                       : (unsigned)(c - 'A' + 10);
                }
                if (v >= 0x20) {   /* 控制字符丢掉 */
                    if (v < 0x80) out[o++] = (char)v;
                    else if (v < 0x800) { out[o++] = (char)(0xC0 | (v >> 6)); out[o++] = (char)(0x80 | (v & 0x3F)); }
                    else { out[o++] = (char)(0xE0 | (v >> 12)); out[o++] = (char)(0x80 | ((v >> 6) & 0x3F)); out[o++] = (char)(0x80 | (v & 0x3F)); }
                }
                p += 4;
                break;
            }
            default: out[o++] = *p; break;
            }
            p++;
            continue;
        }
        out[o++] = *p++;
    }
    out[o] = 0;
    return (int)o;
}

int engine_ask(eng_proc_t *ep, const char *model, const char *prompt,
               int n_predict, int threads, char *out, size_t cap, long timeout_ms)
{
    const char *w = getenv("AGO_ENGINE_WAIT");
    long boot_wait = w ? atol(w) : 120000;   /* 首模型装载时间；TCG 无加速时会很长 */
    if (engine_start(ep, model ? model : "", threads, boot_wait) != 0) {
        snprintf(out, cap, "(引擎启动失败 status=%d)", g_eng_status);
        return 0;
    }

    char body[2048], req[4096];
    /* 小模型对 markdown 很敏感，指令里明确要求纯文本 */
    snprintf(body, sizeof(body),
             "{\"model\":\"local\",\"temperature\":0.7,\"top_p\":0.9,\"max_tokens\":%d,"
             "\"messages\":[{\"role\":\"system\",\"content\":\"你是 AgentOS 的内置助手，回答必须简短、口语化，不要 markdown。\"},"
             "{\"role\":\"user\",\"content\":\"%s\"}]}", n_predict, prompt);
    int blen = (int)strlen(body);

    long wait_left = timeout_ms;
    int attempt = 0;
retry:
    /* 上限按时间算，不按次数算：大模型在慢盘上装载可能要好几分钟，
     * 写死 60 次（60 秒）等于把 AGO_ENGINE_WAIT 架空 */
    attempt++;
    if (wait_left <= 0) { snprintf(out, cap, "(引擎装载超时：%ld ms 内一直 503)", timeout_ms); return 0; }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { snprintf(out, cap, "(socket 失败)"); return 0; }
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port()),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(fd); snprintf(out, cap, "(连不上引擎)"); return 0;
    }

    snprintf(req, sizeof(req),
             "POST /v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1\r\n"
             "Content-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n", blen);
    int rl = (int)strlen(req);
    if (write(fd, req, rl) != rl || write(fd, body, blen) != blen) {
        close(fd); snprintf(out, cap, "(请求写入失败)"); return 0;
    }

    static char resp[65536];
    int used = 0; long spent = 0;
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    while (spent < timeout_ms) {
        int pr = poll(&pfd, 1, 100);
        spent += 100;
        if (pr <= 0) continue;
        char buf[4096];
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        used = http_buf(resp, sizeof(resp), used, buf, (size_t)n);
        g_eng_raw = used;
        if (strstr(resp, "\"finish_reason\"")) break;
    }
    close(fd);
    resp[used] = 0;

    /* llama-server 在模型装载期间对请求回 503，这里等它装完再来 */
    if (strstr(resp, "503") || strstr(resp, "Loading model")) {
        int backoff = attempt <= 2 ? 1 : (attempt <= 4 ? 2 : 5);
        if (backoff * 1000L > wait_left) backoff = wait_left > 1000 ? 1 : 0;
        struct timespec ts = { .tv_sec = backoff, .tv_nsec = 0 };
        if (backoff > 0) nanosleep(&ts, NULL);
        wait_left -= (long)backoff * 1000L;
        log_eng("503 装载中（第 %d 次，剩 %lds）", attempt, wait_left / 1000);
        if (wait_left > 0) goto retry;
    }

    int r = json_content(resp, out, cap);
    if (r <= 0) {
        snprintf(out, cap, "(引擎未返回内容) HTTP: %.200s", resp[0] ? resp : "空");
        return 0;
    }
    char *s = out; while (*s == ' ' || *s == '\n') s++;
    size_t l = strlen(s); while (l && (s[l-1] == ' ' || s[l-1] == '\n')) s[--l] = 0;
    if (s != out) memmove(out, s, l + 1);
    return (int)l;
}

int engine_read(eng_proc_t *ep, char *out, size_t cap) { (void)ep; (void)out; (void)cap; return -1; }
int engine_reap(eng_proc_t *ep) { (void)ep; return g_eng_status; }
