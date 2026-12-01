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
#include "tasks.h"   /* 第六十三轮：g_engine_in_child / task_child_write_req */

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
static void (*g_log)(const char *) = 0;
void engine_set_logger(void (*fn)(const char *)) { g_log = fn; }

static FILE *log_fp(void)
{
    /* PID1 的 stderr 在部分机器上不是串口，日志会凭空消失；
     * AGO_ENGINE_LOG=console 时显式写 /dev/console */
    static FILE *fp;
    if (fp) return fp;
    const char *lg = getenv("AGO_ENGINE_LOG");
    if (lg && !strcmp(lg, "console")) fp = fopen("/dev/console", "w");
    if (!fp) fp = stderr;
    return fp;
}

static void log_eng(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    if (g_log) { char lb[1024]; vsnprintf(lb, sizeof(lb), fmt, ap); g_log(lb); va_end(ap); return; }
    FILE *o = log_fp();
    fputs("[engine] ", o);
    vfprintf(o, fmt, ap);
    fputc('\n', o);
    fflush(o);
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
/* 第五十八轮：后台探测子进程与对话框主线各自都会调 engine_start，两边各跑一次
 * kill_stale_engine，会互杀。实测（build/r58-c-avx512.log）：主线 @1117ms fork 出的
 * 引擎在 400ms 内被"信号 15 终止"，随后被判"后端起不来"白退一次基线。
 * 用 /tmp/.engine.pid 登记"当前在役引擎"，杀残留时跳过它。 */
#define ENGINE_PIDFILE "/tmp/.engine.pid"

static int engine_owner_pid(void)
{
    FILE *f = fopen(ENGINE_PIDFILE, "r");
    if (!f) return -1;
    int v = -1;
    if (fscanf(f, "%d", &v) != 1) v = -1;
    fclose(f);
    return v;
}

static void engine_owner_set(int pid)
{
    if (pid > 0) { FILE *f = fopen(ENGINE_PIDFILE, "w"); if (f) { fprintf(f, "%d\n", pid); fclose(f); } }
}

static void engine_owner_clear(void) { unlink(ENGINE_PIDFILE); }

static void kill_stale_engine(void)
{
    char pat[32];
    snprintf(pat, sizeof(pat), "--port %d", port());
    int owner = engine_owner_pid();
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
        if (pid == owner) { fprintf(stderr, "[engine] 跳过在役引擎 pid=%d（/tmp/.engine.pid 登记）\n", (int)pid); continue; }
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
    /* 已经有"在役引擎"（可能是后台探测那条路径起的）在装模型：端口还没监听，
     * 但它占着 18765。这时不能再 fork 一个——两个进程抢同一个端口，后来者必死，
     * 实测会连锁成"后端起不来 → 白退基线"（build/r58-f-avx512-fixed2.log）。
     * 正确做法是等它装完直接复用。 */
    int owner = engine_owner_pid();
    if (owner > 0 && kill(owner, 0) == 0) {
        log_eng("在役引擎 pid=%d 正在装配，等端口而不是另起一个", owner);
        long w = timeout_ms > 0 ? timeout_ms : 20000;
        for (long spent = 0; spent < w; spent += 500) {
            if (tcp_ready(500) == 0) { g_eng_status = 0; return 0; }
            if (kill(owner, 0) != 0) break;      /* 它自己死了，走正常启动 */
        }
        log_eng("在役引擎 pid=%d 没等出来，按正常流程接管", owner);
    }

    kill_stale_engine();
    if (tcp_ready(100) == 0) return 0;

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        char tb[16], cb[16], pb[16], nb[16];
        snprintf(tb, sizeof(tb), "%d", threads);
        /* 第六十一轮：-np 1 意味着"第二个并发提问只能排队等第一个跑完"。
         * 子 agent / 多任务并行要求引擎能同时吃多条请求，slots 可配（AGO_ENGINE_SLOTS，默认 2），
         * 上下文按 slots 分摊，别让每路只剩 512 token 就截断。 */
        /* 实测（本机 2 核、qwen0.5B-q4km、40 token）：np1 单请求 11.8 s、两并发总计 13.2 s；
         * np2 单请求 11.9 s、两并发总计 18.3 s（每路都拖到 18 s）。2 核上多 slot 反而更慢，
         * 所以默认按核数给：≥4 核才开 2 路，否则 1 路；要覆盖自己设 AGO_ENGINE_SLOTS。 */
        long nc = sysconf(_SC_NPROCESSORS_ONLN);
        int slots = (nc >= 4) ? 2 : 1;
        if (getenv("AGO_ENGINE_SLOTS")) slots = atoi(getenv("AGO_ENGINE_SLOTS"));
        if (slots < 1) slots = 1; if (slots > 8) slots = 8;
        int total_ctx = 2048 * slots / (slots > 2 ? 2 : 1);   /* 2 路各 1024；4 路以上每路仍有 1024 */
        snprintf(cb, sizeof(cb), "%d", total_ctx);
        snprintf(nb, sizeof(nb), "%d", slots);
        log_eng("引擎 slots=%d 总上下文=%d（核数=%ld）", slots, total_ctx, nc);
        snprintf(pb, sizeof(pb), "%d", port());
        char *argv[] = {
            ENGINE, "-m", (char *)model,
            "--host", "127.0.0.1", "--port", pb,
            "-t", tb, "-c", cb, "-np", nb,
            "--no-warmup", "--no-webui",
            /* 默认 --log-disable 让引擎完全静默；取证时必须能看到它在装什么 */
            (getenv("AGO_ENGINE_LOG") && !strcmp(getenv("AGO_ENGINE_LOG"), "console")) ? "-v" : "--log-disable",
            NULL
        };
        {   /* 引擎自己的日志留档，起来失败时能回看 */
            /* AGO_ENGINE_LOG=console：把引擎自己的 stdout 直接接到 /dev/console，
             * 真机上没有别的办法看到它在干什么（串口就是唯一窗口） */
            const char *lg = getenv("AGO_ENGINE_LOG");
            const char *lp = (lg && !strcmp(lg, "console")) ? "/dev/console" : "/tmp/.srv.log";
            int lf = open(lp, O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (lf >= 0) { dup2(lf, 1); dup2(lf, 2); close(lf); }
        }
        execv(ENGINE, argv);
        {   FILE *e = fopen("/tmp/.exec_err", "w"); if (e) { fprintf(e, "execv(%s) failed, errno=%d\n", ENGINE, errno); fclose(e); } }
        _exit(127);
    }
    ep->pid = pid; ep->master = -1;

    /* 等端口就绪时同时盯着子进程：它要是 exec 失败早退了，
     * 没必要把整段超时耗完（慢机器上默认就是 2 分钟） */
    engine_owner_set((int)pid);      /* 登记在役引擎，别让另一条路径的 kill_stale 杀掉它 */
    int ok = -1;
    long next_note = 5000;
    for (long spent = 0; spent < timeout_ms; spent += 500) {
        if (tcp_ready(500) == 0) { ok = 0; break; }
        if (spent >= next_note) {          /* 每 5 秒留一行：真机上这是唯一"它还活着"的证据 */
            next_note += 5000;
            log_eng("等引擎端口 %ld s（pid=%d 仍存活）", spent / 1000, pid);
        }
        int st = 0;
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) {
            if (WIFEXITED(st)) {
                g_eng_status = WEXITSTATUS(st);
                log_eng("子进程提前退出 status=%d（exec 失败或启动即崩）", g_eng_status);
            } else {
                /* 原来一律记 -3，把 SIGILL/SIGSEGV/SIGABRT 全糊成一个数，
                 * 排查"选错变体""库版本不对"时根本看不出死因。记真实信号号（负数）。 */
                g_eng_status = -WTERMSIG(st);
                log_eng("子进程被信号 %d 终止（%s）", WTERMSIG(st),
                        WTERMSIG(st) == 4 ? "SIGILL：指令集不被支持，多半是选错了后端变体" :
                        WTERMSIG(st) == 11 ? "SIGSEGV：" :
                        WTERMSIG(st) == 6 ? "SIGABRT：" : "非正常终止");
            }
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

/* 换模型/换后端时必须真停进程：engine_start 的"端口在跑就复用"会让
 * 用户以为换了模型，其实还在吃旧权重。这里先 SIGTERM 自己 fork 的那个 pid，
 * 再按 /proc 兜底清残留，最后等端口真正空出来。 */
int engine_stop(eng_proc_t *ep)
{
    if (ep && ep->pid > 1) {
        log_eng("停引擎 pid=%d", (int)ep->pid);
        kill(ep->pid, SIGTERM);
        for (int i = 0; i < 50; i++) {
            int st = 0;
            if (waitpid(ep->pid, &st, WNOHANG) == ep->pid) break;
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 100 * 1000000L };
            nanosleep(&ts, NULL);
        }
        kill(ep->pid, SIGKILL);
        int st = 0; waitpid(ep->pid, &st, WNOHANG);   /* 收尸，避免僵尸 */
        ep->pid = 0; ep->master = -1;
    }
    engine_owner_clear();            /* 停完了就别再登记，免得下次启动跳过一个已死 pid */
    kill_stale_engine();
    return tcp_ready(2000);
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

/* 第五十六轮：用户提问这条路上也要有"选错变体→退 baseline"的兜底。
 * 之前只有开机探测（probe_backends）会退，用户真提问时如果后端 SIGILL，
 * 只会在屏幕上留一句"引擎启动失败"，整台机器看起来就是不能用。
 * 退的时候三样一起改：GGML_BACKEND_PATH + LD_LIBRARY_PATH（不然链接器还从原目录取库）。 */
static int fallback_to_base_cpu(void)
{
    const char *bp = getenv("GGML_BACKEND_PATH");
    if (!bp || !strstr(bp, "/backends/") || strstr(bp, "/base")) return 0;
    char base[256];
    snprintf(base, sizeof(base), "%.*s/base", (int)(strstr(bp, "/backends/") - bp + 9), bp);
    if (access(base, R_OK) != 0) return 0;
    setenv("GGML_BACKEND_PATH", base, 1);
    char lp[512];
    snprintf(lp, sizeof(lp), "%s:/opt/agentos/bin:/usr/lib/x86_64-linux-gnu", base);
    setenv("LD_LIBRARY_PATH", lp, 1);
    logline("后端 %s 起不来 → 回退 CPU 基线 %s（含 LD_LIBRARY_PATH）", bp, base);
    return 1;
}


/* 第六十四轮：请求体必须合法 JSON。
 * 实测（/tmp/r64-d.log）：子 agent 的工具上下文里自带换行，原代码把 prompt 原样塞进
 * "content":"%s"，裸换行直接违反 JSON 字符串规则，llama-server 立刻回
 * HTTP/1.1 400 Bad Request（475 字节），父进程只看到"0 字节异常退出"。
 * 同时 body 是固定 2048 字节，"工具结果 + 问题"一长就被截断成半截 JSON，也是 400。
 * 这里两头一起收：内容做 JSON 转义、缓冲按实际长度申请。 */
static size_t json_escape(char *out, size_t cap, const char *in)
{
    size_t o = 0;
    for (const char *p = in; *p; p++) {
        unsigned char c = (unsigned char)*p;
        char esc[8]; int n = 0;
        switch (c) {
        case '"':  esc[0] = '\\'; esc[1] = '"';  n = 2; break;
        case '\\': esc[0] = '\\'; esc[1] = '\\'; n = 2; break;
        case '\n': esc[0] = '\\'; esc[1] = 'n';  n = 2; break;
        case '\r': esc[0] = '\\'; esc[1] = 'r';  n = 2; break;
        case '\t': esc[0] = '\\'; esc[1] = 't';  n = 2; break;
        default:
            if (c < 0x20) { snprintf(esc, sizeof(esc), "\\u%04x", c); n = 6; }
            else { esc[0] = (char)c; n = 1; }
        }
        if (o + (size_t)n + 1 > cap) break;
        memcpy(out + o, esc, (size_t)n); o += (size_t)n;
    }
    out[o] = 0;
    return o;
}

int engine_ask(eng_proc_t *ep, const char *model, const char *prompt,
               int n_predict, int threads, char *out, size_t cap, long timeout_ms)
{
    /* 用户选了远端平台（/provider use 某平台）时不碰本地引擎：
     * 这是"本机算不动就上云"的开关，切换点只有一个，不做魔改式并存。 */
    if (remote_current()) {
        int n = remote_ask(prompt, n_predict, out, cap, timeout_ms);
        if (n > 0) return n;
        logline("remote: %s 没出正文，回退本地引擎", remote_current());
        out[0] = 0;
    }

    const char *w = getenv("AGO_ENGINE_WAIT");
    /* 端口就绪的等待上限。默认 20s：真机上 1~3s 就起，TCG 里慢但也不该让开机的
     * 对话框干等两分钟（实测这台 TCG 上端口是早早就通的，慢的是首个 token）。 */
    long boot_wait = w ? atol(w) : 20000;
    struct timespec t_all0; clock_gettime(CLOCK_MONOTONIC, &t_all0);  /* 整次调用的总预算起点 */
    if (engine_start(ep, model ? model : "", threads, boot_wait) != 0) {
        int first_status = g_eng_status;
        if (fallback_to_base_cpu()) {
            memset(ep, 0, sizeof(*ep)); ep->master = -1;
            if (engine_start(ep, model ? model : "", threads, boot_wait) == 0)
                goto engine_up;
            logline("回退基线仍失败 status=%d（原 status=%d）", g_eng_status, first_status);
        }
        snprintf(out, cap, "(引擎启动失败 status=%d)", first_status);
        return 0;
    }
engine_up:

    /* 小模型对 markdown 很敏感，指令里明确要求纯文本；
     * 长度按 prompt 实际字节申请（转义最多把 1 字节变 6 字节），不再砍在半截 JSON 上。 */
    size_t pcap = strlen(prompt) * 6 + 8;
    char *pesc = malloc(pcap);
    char *body = malloc(pcap + 1024);
    char req[4096];
    if (!pesc || !body) { free(pesc); free(body); snprintf(out, cap, "(内存不足，请求发不出去)"); return 0; }
    json_escape(pesc, pcap, prompt);
    snprintf(body, pcap + 1024,
             "{\"model\":\"local\",\"temperature\":0.7,\"top_p\":0.9,\"max_tokens\":%d,"
             "\"messages\":[{\"role\":\"system\",\"content\":\"你是 AgentOS 的内置助手，回答必须简短、口语化，不要 markdown。\"},"
             "{\"role\":\"user\",\"content\":\"%s\"}]}", n_predict, pesc);
    int blen = (int)strlen(body);
    free(pesc);

    struct timespec t_req; clock_gettime(CLOCK_MONOTONIC, &t_req);
    /* 总预算要扣掉"等端口"花掉的时间，否则 boot_wait + 503 轮询会叠加：
     * 实测 TCG 上端口 20s 才通，探测就拖到 40.5s，界面被卡在后面。 */
    long elapsed = (t_req.tv_sec - t_all0.tv_sec) * 1000 + (t_req.tv_nsec - t_all0.tv_nsec) / 1000000;
    logline("engine: 等端口/启动 %ld ms，总预算 %ld ms，剩余 %ld ms", elapsed, timeout_ms, timeout_ms - elapsed);
    int attempt = 0;
retry:
    /* 上限按时间算，不按次数算：大模型在慢盘上装载可能要好几分钟，
     * 写死 60 次（60 秒）等于把 AGO_ENGINE_WAIT 架空 */
    attempt++;
    /* 预算一律用"从调用开始算的真实时间"来判，不再靠一个自己减的计数器：
     * 之前 wait_left 减到 (0,1000) 之间时会算出 backoff=0，于是退化成
     * 每 30ms 打一次 503、永远到不了 <=0 的忙等（实测连打 712 次）。 */
    {
        struct timespec tn; clock_gettime(CLOCK_MONOTONIC, &tn);
        long used = (tn.tv_sec - t_all0.tv_sec) * 1000 + (tn.tv_nsec - t_all0.tv_nsec) / 1000000;
        if (used >= timeout_ms) {
            logline("engine: 503 轮询结束，总用时 %ld ms（attempt=%d）", used, attempt);
            free(body);
            snprintf(out, cap, "(引擎装载超时：%ld ms 内一直 503)", timeout_ms);
            return 0;
        }
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { log_eng("请求失败：socket 建不出来 errno=%d", errno); free(body); snprintf(out, cap, "(socket 失败)"); return 0; }
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port()),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        log_eng("请求失败：连不上 127.0.0.1:%d errno=%d", port(), errno);
        close(fd); free(body); snprintf(out, cap, "(连不上引擎 127.0.0.1:%d errno=%d)", port(), errno); return 0;
    }

    snprintf(req, sizeof(req),
             "POST /v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1\r\n"
             "Content-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n", blen);
    int rl = (int)strlen(req);
    if (write(fd, req, rl) != rl || write(fd, body, blen) != blen) {
        log_eng("请求失败：写到引擎的连接断了（%d/%d 字节）", rl, blen);
        close(fd); free(body); snprintf(out, cap, "(请求写入失败)"); return 0;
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
        struct timespec tn; clock_gettime(CLOCK_MONOTONIC, &tn);
        long used = (tn.tv_sec - t_all0.tv_sec) * 1000 + (tn.tv_nsec - t_all0.tv_nsec) / 1000000;
        long remain = timeout_ms - used;
        if (remain > 0) {
            long nap = remain < 500 ? remain : (remain < 3000 ? 300 : 1000);   /* 末尾别死等 */
            struct timespec ts = { .tv_sec = nap / 1000, .tv_nsec = (nap % 1000) * 1000000L };
            nanosleep(&ts, NULL);
            log_eng("503 装载中（第 %d 次，剩 %lds）", attempt, (timeout_ms - used) / 1000);
            /* 第五十九轮：变体后端"装不完"要能自救。arm64 实测（r58-i-arm64-boot.log）
             * 选中 backends/sve 后引擎一直 503，188s 都没等到 finish_reason，用户拿到空白；
             * 而同机 backends/base 46s 就出词了（r58-j-arm64-base.log）。
             * 这里给"非 base 变体"一个装载宽容期（默认 60s，真机上装 0.5B 远用不到），
             * 超过就停掉、换基线重起，把一次注定失败的等待变成一次成功。 */
            {   const char *sv = getenv("AGO_LOAD_STALL_MS");
                long lim = sv ? atol(sv) : 60000;
                if (used >= lim && fallback_to_base_cpu()) {
                    logline("变体后端装载 %ld s 仍未 ready → 停掉换基线重起（AGO_LOAD_STALL_MS=%ld）",
                            used / 1000, lim);
                    /* 第六十三轮：在子 agent 进程里绝不能自己 engine_stop ——
                     * 引擎进程的 pid 登记（/tmp/.engine.pid）属父进程，子进程停掉它等于
                     * 把父 UI 正在等的那台服务一起杀掉。改为写请求文件，父循环负责重启。 */
                    if (g_engine_in_child) {
                        task_child_write_req();
                        snprintf(out, cap, "(变体装载超时，已请父进程换基线重启)");
                        free(body);
                        return -2;
                    }
                    engine_stop(ep);
                    memset(ep, 0, sizeof(*ep)); ep->master = -1;
                    if (engine_start(ep, model ? model : "", threads, boot_wait) == 0) {
                        logline("换基线后引擎就绪 status=0");
                        clock_gettime(CLOCK_MONOTONIC, &t_all0);   /* 预算重算 */
                        attempt = 0;
                        goto retry;
                    }
                    logline("换基线仍失败 status=%d", g_eng_status);
                    snprintf(out, cap, "(变体装载超时，基线也起不来 status=%d)", g_eng_status);
                    free(body);
                    return 0;
                }
            }
            goto retry;
        }
    }

    int r = json_content(resp, out, cap);
    if (r <= 0) {
        /* 说清楚是"等了多久、收到了多少字节"，而不是含糊的"未返回内容"：
         * TCG 无加速时 0.5B 出词就是分钟级，含糊报错会被当成功能性 bug */
        struct timespec t_now; clock_gettime(CLOCK_MONOTONIC, &t_now);
        long ms = (long)(t_now.tv_sec - t_req.tv_sec) * 1000L + (t_now.tv_nsec - t_req.tv_nsec) / 1000000L;
        log_eng("等满 %ld ms 仍无 finish_reason（收到 %d 字节）", ms, used);
        /* 第六十四轮：只报字节数等于让排查重新从猜开始。把响应体头部打出来，
         * 478 字节的 400/500 一眼能看出是上下文超限、tokenize 失败还是别的。 */
        { char head[221]; int k = 0;
          for (int i = 0; i < used && k < 200; i++) {
              char c = resp[i];
              head[k++] = (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
          }
          head[k] = 0;
          log_eng("响应体前 %d 字节：%s", k, head); }
        snprintf(out, cap, "(超时 %ld ms，收到 %d 字节未成句) HTTP: %.120s", ms, used, resp[0] ? resp : "空");
        free(body);
        return 0;
    }
    char *s = out; while (*s == ' ' || *s == '\n') s++;
    size_t l = strlen(s); while (l && (s[l-1] == ' ' || s[l-1] == '\n')) s[--l] = 0;
    if (s != out) memmove(out, s, l + 1);
    {   /* 每轮都留一条可核对的延迟数字，而不是只靠"看起来很快" */
        struct timespec t_now; clock_gettime(CLOCK_MONOTONIC, &t_now);
        long ms = (long)(t_now.tv_sec - t_req.tv_sec) * 1000L + (t_now.tv_nsec - t_req.tv_nsec) / 1000000L;
        log_eng("答复 %d 字符 / 请求往返 %ld ms", (int)l, ms);
    }
    free(body);
    return (int)l;
}

/* 第六十三轮：父进程替子 agent 换基线时也要改自己的环境变量，
 * 否则父进程还是 fake/avx2 路径，重起出来的子 agent 又撞同一堵墙（实测 t1→t2→t3 无限循环）。 */
int engine_force_base_cpu(void) { return fallback_to_base_cpu(); }

int engine_read(eng_proc_t *ep, char *out, size_t cap) { (void)ep; (void)out; (void)cap; return -1; }
int engine_reap(eng_proc_t *ep) { (void)ep; return g_eng_status; }

/* ================= 第六十六轮：可中断的问答 ================= */

int engine_ask_start(eng_proc_t *ep, const char *model, const char *prompt,
                     int n_predict, int threads, ask_job_t *job, long timeout_ms)
{
    if (!job) return -1;
    memset(job, 0, sizeof(*job));
    job->pid = -1;
    snprintf(job->outpath, sizeof(job->outpath), "/tmp/.ask.%ld.out", (long)getpid());
    unlink(job->outpath);
    int fd = open(job->outpath, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (fd < 0) { log_eng("ask 临时文件打不开 errno=%d", errno); return -1; }
    close(fd);
    /* 先落盘再 fork：子进程只负责"问 + 写答复"，父进程立刻回去收键盘 */
    pid_t pid = fork();
    if (pid < 0) { log_eng("ask fork 失败 errno=%d", errno); unlink(job->outpath); return -1; }
    if (pid == 0) {
        /* 子进程：独立进程组，父进程 Ctrl+C 时能整组清干净 */
        setpgid(0, 0);
        char *buf = calloc(1, 8192);
        int n = 0;
        if (buf) n = engine_ask(ep, model, prompt, n_predict, threads, buf, 8192, timeout_ms);
        FILE *f = fopen(job->outpath, "w");
        if (f) {
            if (buf) fwrite(buf, 1, (size_t)n, f);
            fclose(f);
        }
        if (buf) free(buf);
        _exit(n > 0 ? 0 : 1);
    }
    setpgid(pid, pid);                    /* 父子都设一次，避免竞态 */
    job->pid = pid;
    job->t0 = (long)ETICK();
    log_eng("ask 子进程 pid=%d（UI 线程继续收键，Ctrl+C 可中断）", (int)pid);
    return 0;
}

int engine_ask_poll(ask_job_t *job, char *out, size_t cap)
{
    if (!job || job->pid <= 0) return -1;
    int st = 0;
    pid_t w = waitpid(job->pid, &st, WNOHANG);
    if (w == 0) return 0;                 /* 还在问 */
    if (w < 0) { job->pid = -1; return -1; }
    job->pid = -1;
    size_t got = 0;
    FILE *f = fopen(job->outpath, "r");
    if (f) {
        got = fread(out, 1, cap - 1, f);
        fclose(f);
    }
    out[got] = 0;
    unlink(job->outpath);
    if (got == 0 && !WIFEXITED(st)) log_eng("ask 子进程异常退出 status=%d", st);
    return 1;
}

void engine_ask_cancel(ask_job_t *job)
{
    if (!job || job->pid <= 0) return;
    log_eng("ask 取消：kill(-%d) 子进程组", (int)job->pid);
    kill(-job->pid, SIGKILL);
    kill(job->pid, SIGKILL);
    int st = 0;
    waitpid(job->pid, &st, 0);
    job->pid = -1;
    unlink(job->outpath);
}
