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
static int g_eff_slots = 1;
static int g_eff_ctx = 2048;    /* 第八十八轮：引擎 -c 摊到单路后的上下文长度，给状态栏 ctx total */
static char g_engine_reason[131072];   /* 远端 API 最近一轮推理增量；本地引擎为空 */
static const char *g_engine_ctx = "";  /* 第三方 API 的完整历史对话；本地引擎不使用 */
int engine_ctx_total(void) { return g_eff_ctx; }
const char *engine_last_reasoning(void) { return g_engine_reason; }
void engine_set_context(const char *ctx) { g_engine_ctx = ctx ? ctx : ""; }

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

/* 第六十七轮实测（build/round67-load.log）：llama-server 是"先绑端口、后装模型"的，
 * 端口一通就认为"引擎就绪"是错的 —— 此时所有 /v1 请求都回 503 Loading model，
 * 首问白等几十秒还看不出在等什么。真就绪的判据是 /health 返回 200（源码里 loading
 * 状态由 server-http 中间件统一回 503，见 llama.cpp tools/server/server-http.cpp）。
 * 这里自己发一个最小 GET，不依赖 curl（真机上未必有）。 */
static int health_once(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port()),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int rc = -1;
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) {
        char req[128];
        snprintf(req, sizeof(req), "GET /health HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n");
        if (write(fd, req, strlen(req)) > 0) {
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            if (poll(&pfd, 1, 1500) > 0) {
                char buf[128] = {0};
                if (read(fd, buf, sizeof(buf) - 1) > 0) {
                    char *sp = strchr(buf, ' ');
                    if (sp && atoi(sp + 1) == 200) rc = 0;      /* 只有 200 才算装完 */
                }
            }
        }
    }
    close(fd);
    return rc;
}

static int health_ready(int ms)
{
    long spent = 0;
    while (spent < ms) {
        if (health_once() == 0) return 0;
        usleep(100000); spent += 100;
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

/* 第六十七轮实测发现：/tmp/.engine.pid 里的 pid 可能在整机重启/PID 复用后指向
 * 一个完全无关的活进程，engine_load_begin 就会白等满 20 s（真机首问直接慢一截）。
 * 判定"这个 pid 到底是不是我们的引擎"：命令行里既有 llama-server 又有 --port <当前端口>。 */
static int pid_is_our_engine(int pid)
{
    if (pid <= 0) return 0;
    char path[64], cmd[512] = {0}, pat[32];
    snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t r = fread(cmd, 1, sizeof(cmd) - 1, f);
    fclose(f);
    (void)r;
    for (size_t i = 0; i < sizeof(cmd) - 1; i++) if (cmd[i] == 0 && i && cmd[i-1]) cmd[i] = ' ';
    snprintf(pat, sizeof(pat), "--port %d", port());
    return strstr(cmd, "llama-server") && strstr(cmd, pat);
}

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

/* 第六十七轮：把"拉起引擎"拆成可轮询的状态机。
 *
 * 为什么：第六十六轮让问答变成可中断的子进程，但 engine_start 仍整段跑在 PID1 主线程里
 * （fork + 每 500ms 探一次端口 + 每 5s 打一行日志，最长 AGO_ENGINE_WAIT=120s）。TCG 下真机
 * 首次装载要 48~70 s，这期间 Ctrl+C 一样打不断 —— 界面又回到"只看不能动"。
 * 现在拆成 begin/poll/cancel：begin 只做一次快速判断 + fork，立刻返回；poll 每轮只探 200ms；
 * 取消就直接 SIGTERM 自己 fork 的那个 llama-server（端口随后释放，下次装载重新来）。
 * engine_start 退化成"begin + 阻塞 poll"的包装，老调用点（探测、子 agent、/bench）行为不变。 */

static int load_spawn(eng_load_t *L);

int engine_load_begin(eng_load_t *L, const char *model, int threads, long timeout_ms)
{
    memset(L, 0, sizeof(*L));
    L->rc = -1;
    L->t0 = (long)ETICK();
    L->timeout_ms = timeout_ms > 0 ? timeout_ms : 20000;
    L->threads = threads;
    snprintf(L->model, sizeof(L->model), "%s", model ? model : "");
    if (health_ready(100) == 0) {
        log_eng("装载：端口 %d 已就绪（/health 200），直接复用（不 fork）", port());
        L->state = ENG_LD_OK; L->rc = 0; g_eng_status = 0;
        return 0;
    }
    if (tcp_ready(50) == 0) {
        /* 端口在、但 /health 还没 200：说明有引擎正在装模型（多半是后台探测那条路径）。
         * 不能"复用"（会一路 503），也不能再 fork（抢端口必死），只能等它装完。 */
        log_eng("端口 %d 已绑但仍在装模型（/health≠200），等它就绪", port());
        L->state = ENG_LD_WAIT_PORT;         /* pid=0 表示"别人的引擎，只等不杀" */
        L->pid = 0;
        L->owner = engine_owner_pid();
        L->deadline = L->t0 + L->timeout_ms;
        L->next_note = L->t0 + 5000;
        return 0;
    }
    int owner = engine_owner_pid();
    if (owner > 0 && owner != (int)getpid() && kill(owner, 0) == 0 && !pid_is_our_engine(owner)) {
        log_eng("登记的在役引擎 pid=%d 不是我们的引擎（PID 复用/残留），清掉登记", owner);
        engine_owner_clear();
        owner = -1;
    }
    if (owner > 0 && owner != (int)getpid() && kill(owner, 0) == 0) {
        L->owner = owner;
        L->state = ENG_LD_WAIT_OWNER;
        L->deadline = L->t0 + L->timeout_ms;
        log_eng("在役引擎 pid=%d 正在装配，等端口而不是另起一个", owner);
        return 0;
    }
    return load_spawn(L);
}

static int load_spawn(eng_load_t *L)
{
    kill_stale_engine();
    if (health_ready(100) == 0) {
        log_eng("装载：清完残留后引擎已就绪，复用");
        L->state = ENG_LD_OK; L->rc = 0; g_eng_status = 0;
        return 0;
    }
    /* 第七十七轮：slots 在**父进程**里算好并缓存（engine_slots_effective），
     * 任务闸门 task_max_par() 直接用它 —— 以前闸门自己假设 slots=2，而引擎在小内存
     * 机器上已收到 1 路，两者不一致就会把两个 agent 塞进一个槽里。 */
    long nc = sysconf(_SC_NPROCESSORS_ONLN);
    long mmb = 0; { struct stat st; if (stat(L->model, &st) == 0) mmb = (long)(st.st_size / (1024 * 1024)); }
    long avail_mb = 0;
    { FILE *f = fopen("/proc/meminfo", "r");
      if (f) { char k[32], u[16]; long v;
               while (fscanf(f, "%31s %ld %15s", k, &v, u) == 3) {
                   if (!strcmp(k, "MemAvailable:")) { avail_mb = (long)(v / 1024); break; } }
               fclose(f); } }
    /* 第八十五轮：线程数在这里统一钳到核数上限。原来 /model 切换写死 -t 4，
     * 2 核机上 llama.cpp 会开 4 个线程抢 2 个核（实测 qemu -smp 2 里
     * /proc/<pid>/cmdline 是 `-t 4 -c 2048`），装载反而更慢。
     * 钳在唯一入口，所有调用方（开机、/model、/task）都受保护。 */
    if (L->threads < 1) L->threads = 1;
    if (nc > 0 && L->threads > nc) {
        log_eng("线程数 %d > 核数 %ld → 收到 %ld", L->threads, nc, nc);
        L->threads = (int)nc;
    }
    int slots = (nc >= 4) ? 2 : 1;
    /* 1.5B（1.07GB）两路各 2K 上下文在 2GB 机器上是 OOM 配方：MemAvailable 不够时
     * llama-server 会被内核 kill（exit=-9，看起来和"引擎崩了"一样）。规则：
     * 模型 >=800MB 且 MemAvailable < 3.5×模型大小 → 只开 1 路。AGO_ENGINE_SLOTS 仍最高。 */
    if (mmb >= 800 && avail_mb > 0 && avail_mb < mmb * 7 / 2 && slots > 1) {
        slots = 1;
        log_eng("模型 %ld MB >800MB 且 MemAvailable %ld MB 不足以开两路 → slots 收到 1", mmb, avail_mb);
    }
    if (getenv("AGO_ENGINE_SLOTS")) slots = atoi(getenv("AGO_ENGINE_SLOTS"));
    if (slots < 1) slots = 1; if (slots > 8) slots = 8;
    int total_ctx = 2048 * slots / (slots > 2 ? 2 : 1);
    g_eff_slots = slots;
    g_eff_ctx = total_ctx / slots;   /* llama-server 的 -c 是总上下文，单路要除 slots */
    log_eng("引擎 slots=%d 总上下文=%d 线程=%d（核数=%ld 模型=%ldMB MemAvailable=%ldMB）",
            slots, total_ctx, L->threads, nc, mmb, avail_mb);

    pid_t pid = fork();
    if (pid < 0) { L->state = ENG_LD_FAIL; L->rc = -1; return -1; }
    if (pid == 0) {
        char tb[16], cb[16], pb[16], nb[16];
        snprintf(tb, sizeof(tb), "%d", L->threads);
        snprintf(cb, sizeof(cb), "%d", total_ctx);
        snprintf(nb, sizeof(nb), "%d", slots);
        snprintf(pb, sizeof(pb), "%d", port());
        char *argv[] = {
            ENGINE, "-m", L->model,
            "--host", "127.0.0.1", "--port", pb,
            "-t", tb, "-c", cb, "-np", nb,
            "--no-warmup", "--no-webui",
            (getenv("AGO_ENGINE_LOG") && !strcmp(getenv("AGO_ENGINE_LOG"), "console")) ? "-v" : "--log-disable",
            NULL
        };
        {   /* 引擎自己的日志留档；AGO_ENGINE_LOG=console 时直接写 /dev/console（真机唯一窗口） */
            const char *lg = getenv("AGO_ENGINE_LOG");
            const char *lp = (lg && !strcmp(lg, "console")) ? "/dev/console" : "/tmp/.srv.log";
            int lf = open(lp, O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (lf >= 0) { dup2(lf, 1); dup2(lf, 2); close(lf); }
        }
        execv(ENGINE, argv);
        {   FILE *e = fopen("/tmp/.exec_err", "w");
            if (e) { fprintf(e, "execv(%s) failed, errno=%d\n", ENGINE, errno); fclose(e); } }
        _exit(127);
    }
    L->pid = pid;
    engine_owner_set((int)pid);
    L->state = ENG_LD_WAIT_PORT;
    long now = (long)ETICK();
    L->deadline = now + L->timeout_ms;
    L->next_note = now + 5000;
    log_eng("装载：fork 引擎 pid=%d 起（wait=%ld ms，可取消）", (int)pid, L->timeout_ms);
    return 0;
}

int engine_load_poll(eng_load_t *L)
{
    if (L->state == ENG_LD_OK || L->state == ENG_LD_FAIL) return 1;

    if (L->state == ENG_LD_WAIT_OWNER) {
        /* 第八十九轮：这里原来用 tcp_ready 判"装完"，可 llama-server 是先把监听 socket
         * bind 上、再装模型、装完 /health 才 200。实测（ISO98 盘直启）：预热与探测抢同一台引擎时
         * 0.5 s 就打"在役引擎装完了，复用"、界面写"装载完成 516 ms"，之后真正等端口又等了 20 s，
         * 顶栏先撒谎再回退。判据改成 /health 200，跟别的路径一致。 */
        if (health_ready(300) == 0) {
            log_eng("在役引擎 pid=%d 装完了（%.1f s，/health 200），复用", L->owner, (double)((long)ETICK() - L->t0) / 1000.0);
            L->state = ENG_LD_OK; L->rc = 0; g_eng_status = 0;
            return 1;
        }
        long now = (long)ETICK();
        if (kill(L->owner, 0) != 0) {
            log_eng("在役引擎 pid=%d 中途没了，自己起", L->owner);
            L->owner = 0;
            load_spawn(L);
            return (L->state == ENG_LD_OK || L->state == ENG_LD_FAIL) ? 1 : 0;
        }
        if (now >= L->deadline) {
            /* 第七十六轮：在役引擎还活着（上面刚查过），只是还没装完 —— 绝不能再 fork 第二个
             * 去抢同一个端口（那个必崩，然后整机被判"启动失败"）。按"仍在装载"返回 -2，
             * 让调用方去 503 轮询它。 */
            log_eng("在役引擎 pid=%d 等超时（%ld ms，仍在装载，返回 -2 交给 503 轮询）",
                    L->owner, L->timeout_ms);
            g_eng_status = -2;
            L->state = ENG_LD_FAIL; L->rc = -2;
            return 1;
        }
        return 0;
    }

    /* ENG_LD_WAIT_PORT */
    if (health_ready(200) == 0) {
        log_eng("装载完成 pid=%d 用时 %ld ms（/health 200）", (int)L->pid, (long)ETICK() - L->t0);
        L->state = ENG_LD_OK; L->rc = 0; g_eng_status = 0;
        return 1;
    }
    if (L->pid <= 0) {                       /* 等的是别人起的引擎：只盯超时和它是否还活着 */
        long now0 = (long)ETICK();
        if (L->owner > 0 && kill(L->owner, 0) != 0 && tcp_ready(50) != 0) {
            log_eng("在装的引擎 pid=%d 中途没了，自己起", L->owner);
            L->owner = 0;
            load_spawn(L);
            return (L->state == ENG_LD_OK || L->state == ENG_LD_FAIL) ? 1 : 0;
        }
        if (now0 >= L->deadline) {
            /* 第七十六轮：等"别人"的引擎超时 ≠ 启动失败。实测（ISO37 装盘 TCG，-smp 4）：
             * 后台探测 fork 的 llama-server 在纯模拟里装 0.5B 要 140 s，而 AGO_ENGINE_WAIT
             * 默认 20 s；20 s 一到这里把 rc 判成 -1，engine_ask 就打出"引擎启动失败 status=-999"，
             * 状态栏从此显示 engine-fail —— 可那台引擎 140 s 后照样出词。
             * 它只要还活着、端口还绑着，就是"还在装"，交给调用方去 503 轮询（rc=-2）。 */
            log_eng("等别人装引擎超时 %ld ms（pid=%d 仍存活，按\"仍在装载\"返回 -2）",
                    L->timeout_ms, L->owner);
            g_eng_status = -2;
            L->state = ENG_LD_FAIL; L->rc = -2;
            return 1;
        }
        if (now0 >= L->next_note) {
            L->next_note = now0 + 5000;
            log_eng("等引擎装完 %ld s（pid=%d 外部装载中）", (now0 - L->t0) / 1000, L->owner);
        }
        return 0;
    }
    int st = 0;
    pid_t w = waitpid(L->pid, &st, WNOHANG);
    if (w == L->pid) {
        if (WIFEXITED(st)) {
            g_eng_status = WEXITSTATUS(st);
            log_eng("子进程提前退出 status=%d（exec 失败或启动即崩）", g_eng_status);
        } else {
            g_eng_status = -WTERMSIG(st);
            log_eng("子进程被信号 %d 终止（%s）", WTERMSIG(st),
                    WTERMSIG(st) == 4 ? "SIGILL：指令集不被支持，多半是选错了后端变体" :
                    WTERMSIG(st) == 11 ? "SIGSEGV：" :
                    WTERMSIG(st) == 6 ? "SIGABRT：" : "非正常终止");
        }
        L->state = ENG_LD_FAIL; L->rc = -1;
        { FILE *e = fopen("/tmp/.exec_err", "r");
          if (e) { char b[256]; if (fgets(b, sizeof(b), e)) log_eng("%s", b); fclose(e); } }
        return 1;
    }
    long now = (long)ETICK();
    if (now >= L->deadline) {
        g_eng_status = (g_eng_status == 0) ? -2 : g_eng_status;
        /* 第七十六轮：进程还活着、只是 /health 还没 200 —— 那是"模型还在装"，不是启动失败。
         * 返回 -2 让 engine_ask 接着走 503 轮询（预算归 AGO_ASK_WAIT），别把整台机器判死。 */
        log_eng("装载超时 %ld ms（pid=%d 还活着但端口不通，按\"仍在装载\"返回 -2）",
                L->timeout_ms, (int)L->pid);
        L->state = ENG_LD_FAIL; L->rc = -2;
        return 1;
    }
    if (now >= L->next_note) {               /* 每 5 秒留一行：真机上这是唯一"它还活着"的证据 */
        L->next_note = now + 5000;
        log_eng("等引擎端口 %ld s（pid=%d 仍存活）", (now - L->t0) / 1000, (int)L->pid);
    }
    return 0;
}

void engine_load_cancel(eng_load_t *L)
{
    if (L->state == ENG_LD_WAIT_PORT && L->pid > 0) {
        log_eng("装载被取消：SIGTERM 引擎 pid=%d（已装 %ld ms）", (int)L->pid, (long)ETICK() - L->t0);
        kill(L->pid, SIGTERM);
        int st = 0;
        for (int i = 0; i < 20; i++) {           /* 给 2 s 优雅退出，模型卸载要写盘 */
            if (waitpid(L->pid, &st, WNOHANG) == L->pid) { L->pid = 0; break; }
            usleep(100000);
        }
        if (L->pid > 0) {
            log_eng("引擎 pid=%d 没理 SIGTERM，SIGKILL", (int)L->pid);
            kill(L->pid, SIGKILL);
            waitpid(L->pid, &st, 0);
            L->pid = 0;
        }
        engine_owner_clear();
    } else if (L->state == ENG_LD_WAIT_OWNER || L->state == ENG_LD_WAIT_PORT) {
        /* 在等别人起的引擎（pid=0 或 owner）：只放弃等待，绝不杀它 —— 它可能是后台探测那条路径的，
         * 杀了会让"后台预装"这条主线整体失效 */
        log_eng("取消等待外部装载中的引擎 pid=%d（不动它）", L->owner);
    }
    L->state = ENG_LD_FAIL; L->rc = -2;
    g_eng_status = -2;
}

int engine_start(eng_proc_t *ep, const char *model, int threads, long timeout_ms)
{
    eng_load_t L;
    if (engine_load_begin(&L, model, threads, timeout_ms) != 0) return -1;
    while (!engine_load_poll(&L)) {
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 200 * 1000000L };
        nanosleep(&ts, NULL);
    }
    if (L.pid > 0 && ep) { ep->pid = L.pid; ep->master = -1; }
    return L.rc;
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
        int st = 0;
        /* SIGKILL 后再阻塞收尸：只 WNOHANG 一次容易留下 [llama-server] 僵尸。 */
        waitpid(ep->pid, &st, 0);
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


/* ---- 第八十八轮：SSE 增量解析（状态栏要实时吞吐，不能等整句回完才知道速度）---- */
typedef struct {
    char  *acc; size_t accn, acccap;
    long   nt;                  /* 已收到的增量（llama-server 一个 delta ≈ 一个 token） */
    int    done;
    long   prompt_n, pred_n, cache_n;
    double pps;                 /* 引擎自报的 decode 速度（predicted_per_second） */
    const char *pp;             /* 进度文件（父进程读） */
    long   last_prog;
    long   first_ms;            /* 第一个增量到达的时刻：吞吐只算 decode 段，不含 prompt eval */
} sse_state_t;

static void prog_t(const char *pp, long tokens, long ms)
{
    FILE *f = fopen(pp, "w");
    if (!f) return;
    fprintf(f, "T %ld %ld\n", tokens, ms);
    fclose(f);
}

static void prog_f(const char *pp, long cache_n, long prompt_n, long pred_n, double pps)
{
    FILE *f = fopen(pp, "w");
    if (!f) return;
    /* ctx 口径：cache_n（命中前缀）+ prompt_n（本次新算）+ pred_n（生成）= 这一问占的上下文 */
    fprintf(f, "F %ld %ld %ld %.2f\n", cache_n, prompt_n, pred_n, pps);
    fclose(f);
}

static void sse_feed_line(sse_state_t *st, char *line, long now_ms)
{
    if (!strncmp(line, "data:", 5)) { line += 5; while (*line == ' ') line++; }
    if (!*line) return;
    if (strstr(line, "[DONE]")) { st->done = 1; return; }
    if (strstr(line, "\"timings\"")) {
        const char *p;
        if ((p = strstr(line, "\"predicted_per_second\":"))) st->pps = atof(p + 23);
        if ((p = strstr(line, "\"predicted_n\":")))         st->pred_n = atol(p + 14);
        if ((p = strstr(line, "\"prompt_n\":")))            st->prompt_n = atol(p + 11);
        if ((p = strstr(line, "\"cache_n\":")))             st->cache_n = atol(p + 10);
        return;
    }
    { char tmp[1024];
      if (json_content(line, tmp, sizeof(tmp)) > 0) {
          size_t l = strlen(tmp);
          if (st->accn + l + 1 < st->acccap) {
              memcpy(st->acc + st->accn, tmp, l);
              st->accn += l; st->acc[st->accn] = 0;
          }
          if (st->nt == 0) st->first_ms = now_ms;
          st->nt++;
          if (st->pp && st->pp[0] && now_ms - st->last_prog >= 200) {
              prog_t(st->pp, st->nt, st->first_ms > 0 ? now_ms - st->first_ms : 0);
              st->last_prog = now_ms;
          }
      }
    }
}

int engine_ask(eng_proc_t *ep, const char *model, const char *prompt,
               int n_predict, int threads, char *out, size_t cap, long timeout_ms)
{
    /* timeout_ms<=0 是交互式的"不设总时限"：GUI 可一直等首 token，
     * 用户按 Ctrl+C 中断；远端 HTTP 仍有自己的连接上限，不能被 0 变成 10 s。 */
    int no_deadline = timeout_ms <= 0;
    g_engine_reason[0] = 0;
    /* 用户选了远端平台（/provider use 某平台）时不碰本地引擎：
     * 这是"本机算不动就上云"的开关，切换点只有一个，不做魔改式并存。 */
    if (remote_current()) {
        long rto = no_deadline ? 600000 : timeout_ms;
        remote_set_context(g_engine_ctx);
        int n = remote_ask(prompt, n_predict, out, cap, rto);
        /* 即使没有正文也要把 reasoning 交给父进程的 .think 文件：
         * E297 实测 DeepSeek flash 在 96 max_tokens 时把 token 全花在思考，
         * 旧逻辑 n<=0 就直接返回，用户看到的推理随之被收尾清掉（“一闪而过”）。 */
        const char *r = remote_last_reasoning();
        if (r && *r) snprintf(g_engine_reason, sizeof(g_engine_reason), "%s", r);
        if (n > 0) return n;
        /* 用户明确选了远端平台，就不能再偷偷把 1.1G 本地模型装进内存。
         * 远端失败也返回可显示文本，别让子进程写 0 字节后 UI 只剩“引擎无输出”。 */
        logline("remote: %s 没出正文（已配置 provider，不回退本地引擎）", remote_current());
        if (r && *r)
            snprintf(out, cap, "(远端只返回了思考（%zu 字节），未产生正文；推理已保留，可重试或换模型)", strlen(r));
        else
            snprintf(out, cap, "(远端 provider 调用失败，未加载本地模型；看串口 remote 行)");
        return (int)strlen(out);
    }

    const char *w = getenv("AGO_ENGINE_WAIT");
    /* 端口就绪的等待上限。默认 20s：真机上 1~3s 就起，TCG 里慢但也不该让开机的
     * 对话框干等两分钟（实测这台 TCG 上端口是早早就通的，慢的是首个 token）。 */
    long boot_wait = w ? atol(w) : 20000;
    struct timespec t_all0; clock_gettime(CLOCK_MONOTONIC, &t_all0);  /* 整次调用的总预算起点 */
    int rc0 = engine_start(ep, model ? model : "", threads, boot_wait);
    if (rc0 == -2) {
        /* 第七十六轮：等装载超时但引擎还活着（典型：TCG 里 0.5B 要装 140 s，AGO_ENGINE_WAIT
         * 只给 20 s）。这不是启动失败 —— 直接进下面的 503 轮询，预算归 AGO_ASK_WAIT。 */
        logline("engine_start 等装载超时但引擎仍在装（rc=-2）→ 转 503 轮询");
    } else if (rc0 != 0) {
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
    char *body = malloc(pcap + 2048);
    char req[4096];
    if (!pesc || !body) { free(pesc); free(body); snprintf(out, cap, "(内存不足，请求发不出去)"); return 0; }
    json_escape(pesc, pcap, prompt);
    /* 第八十二轮：系统提示里带上本机真实事实。原来提示只有一句"简短口语化"，
     * 模型被问"这台机器几个核"只能猜——实测 1.5B 答 1、0.5B 也答 1，都是编的。
     * 事实由 PID1 自己读，不靠模型记忆；并明说"不确定就说不知道"，压住编造面。 */
    {
        long ncores = sysconf(_SC_NPROCESSORS_ONLN);
        long memmb = 0;
        FILE *mf = fopen("/proc/meminfo", "r");
        if (mf) {
            char l[128];
            while (fgets(l, sizeof(l), mf)) {
                if (!strncmp(l, "MemTotal:", 9)) { memmb = atol(l + 9) / 1024; break; }
            }
            fclose(mf);
        }
        const char *mb = model && model[0] ? strrchr(model, '/') : NULL;
        mb = mb ? mb + 1 : (model ? model : "");
        char sysraw[420];
        /* 提示词要短到"几个 token"级别：实测 TCG 纯 CPU 上 prompt eval 是 1.8 s/token
         * （105 token 要 188 s），系统提示每多 10 个 token 就多 18 s 等待。
         * 所以这里只放事实，不放解释；风格约束压成一句英文。
         * 第一百零三轮：系统提示保持每轮完全一致，llama-server 才能复用 KV 前缀；
         * 不在 system 里按“是否有工具结果”切分支。工具结果优先的约束放在
         * main_tool_prompt 的终答提示里（宿主实测该终答提示能稳定答出版本/模型/内核）。 */
        snprintf(sysraw, sizeof(sysraw),
                 "Facts: %ld CPU cores, %ld MB RAM. Answer in one short plain sentence; say unknown if unsure.",
                 ncores > 0 ? ncores : 1, memmb);
        (void)mb;
        char sysesc[900];
        json_escape(sysesc, sizeof(sysesc), sysraw);
        snprintf(body, pcap + 2048,
                 "{\"model\":\"local\",\"temperature\":0.7,\"top_p\":0.9,\"max_tokens\":%d,"
                 "\"stream\":true,\"stream_options\":{\"include_usage\":true},"
                 "\"cache_prompt\":true,"
                 "\"messages\":[{\"role\":\"system\",\"content\":\"%s\"},"
                 "{\"role\":\"user\",\"content\":\"%s\"}]}", n_predict, sysesc, pesc);
    }
    int blen = (int)strlen(body);
    free(pesc);

    struct timespec t_req; clock_gettime(CLOCK_MONOTONIC, &t_req);
    /* 总预算要扣掉"等端口"花掉的时间，否则 boot_wait + 503 轮询会叠加：
     * 实测 TCG 上端口 20s 才通，探测就拖到 40.5s，界面被卡在后面。 */
    long elapsed = (t_req.tv_sec - t_all0.tv_sec) * 1000 + (t_req.tv_nsec - t_all0.tv_nsec) / 1000000;
    if (no_deadline)
        logline("engine: 等端口/启动 %ld ms，总预算不限（交互式，Ctrl+C 可断）", elapsed);
    else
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
        if (!no_deadline && used >= timeout_ms) {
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
    static char acc[8192];
    int used = 0; long spent = 0;
    char linebuf[2048]; int ll = 0;
    sse_state_t st; memset(&st, 0, sizeof(st));
    st.acc = acc; st.accn = 0; st.acc[0] = 0; st.acccap = sizeof(acc);
    st.pp = getenv("AGO_ASK_PROG");
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    long last_wait_note = 0;
    while (no_deadline || spent < timeout_ms) {
        int pr = poll(&pfd, 1, 100);
        spent += 100;
        if (pr <= 0) {
            if (no_deadline) {
                struct timespec tnw; clock_gettime(CLOCK_MONOTONIC, &tnw);
                long noww = (tnw.tv_sec - t_req.tv_sec) * 1000 + (tnw.tv_nsec - t_req.tv_nsec) / 1000000;
                if (noww - last_wait_note >= 30000) {
                    last_wait_note = noww;
                    log_eng("等待首 token：已等 %ld s，收到 %d 字节（SSE 保活，交互式不设总时限）",
                            noww / 1000, used);
                }
            }
            continue;
        }
        char buf[4096];
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        used = http_buf(resp, sizeof(resp), used, buf, (size_t)n);
        g_eng_raw = used;
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n') {
                struct timespec tn2; clock_gettime(CLOCK_MONOTONIC, &tn2);
                long now = (tn2.tv_sec - t_req.tv_sec) * 1000 + (tn2.tv_nsec - t_req.tv_nsec) / 1000000;
                linebuf[ll] = 0;
                sse_feed_line(&st, linebuf, now);
                ll = 0;
                if (st.done) break;
            } else if (ll < (int)sizeof(linebuf) - 1) linebuf[ll++] = c;
        }
        if (st.done) break;
    }
    close(fd);
    resp[used] = 0;
    log_eng("SSE 增量=%ld prompt_n=%ld pred_n=%ld pps=%.2f（原始 %d 字节）",
            st.nt, st.prompt_n, st.pred_n, st.pps, used);
    if (st.pp && st.pp[0]) prog_f(st.pp, st.cache_n, st.prompt_n, st.pred_n, st.pps);

    /* llama-server 在模型装载期间对请求回 503，这里等它装完再来。
     * 不能对整段原始响应 strstr("503")：SSE 是 chunked，chunk-size 十六进制
     * 里完全可能出现 503（本轮实测 11,595 字节响应里就有），会把一次已经
     * 成功出 37 个 token 的请求误判成 503 再重发，白白多等 454 s。 */
    int http_status = 0;
    if (sscanf(resp, "HTTP/%*d.%*d %d", &http_status) != 1) http_status = 0;
    if (http_status == 503 || (http_status >= 400 && strstr(resp, "Loading model"))) {
        struct timespec tn; clock_gettime(CLOCK_MONOTONIC, &tn);
        long used = (tn.tv_sec - t_all0.tv_sec) * 1000 + (tn.tv_nsec - t_all0.tv_nsec) / 1000000;
        long remain = no_deadline ? 1000 : timeout_ms - used;
        if (remain > 0) {
            long nap = remain < 500 ? remain : (remain < 3000 ? 300 : 1000);   /* 末尾别死等 */
            struct timespec ts = { .tv_sec = nap / 1000, .tv_nsec = (nap % 1000) * 1000000L };
            nanosleep(&ts, NULL);
            if (no_deadline) log_eng("503 装载中（第 %d 次，交互式不设总时限）", attempt);
            else log_eng("503 装载中（第 %d 次，剩 %lds）", attempt, (timeout_ms - used) / 1000);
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

    int r;
    if (st.accn > 0) { snprintf(out, cap, "%s", acc); r = (int)(st.accn < cap - 1 ? st.accn : cap - 1); }
    else r = json_content(resp, out, cap);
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
int engine_slots_effective(void) { return g_eff_slots > 0 ? g_eff_slots : 1; }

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
    snprintf(job->thinkpath, sizeof(job->thinkpath), "%s.think", job->outpath);
    snprintf(job->livepath, sizeof(job->livepath), "%s.live.think", job->outpath);
    snprintf(job->liveanswer, sizeof(job->liveanswer), "%s.live.answer", job->outpath);
    unlink(job->outpath);
    unlink(job->thinkpath);
    unlink(job->livepath);
    unlink(job->liveanswer);
    int fd = open(job->outpath, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (fd < 0) { log_eng("ask 临时文件打不开 errno=%d", errno); return -1; }
    close(fd);
    /* 先落盘再 fork：子进程只负责"问 + 写答复"，父进程立刻回去收键盘 */
    pid_t pid = fork();
    if (pid < 0) { log_eng("ask fork 失败 errno=%d", errno); unlink(job->outpath); unlink(job->thinkpath); unlink(job->liveanswer); return -1; }
    if (pid == 0) {
        /* 子进程：独立进程组，父进程 Ctrl+C 时能整组清干净 */
        setpgid(0, 0);
        char *buf = calloc(1, 8192);
        int n = 0;
        {   /* 第八十八轮：把进度文件告诉 engine_ask，父进程靠它显示实时 tok/s 与 ctx */
            char pp[160];
            snprintf(pp, sizeof(pp), "%s.prog", job->outpath);
            setenv("AGO_ASK_PROG", pp, 1);
            setenv("AGO_ASK_LIVE", job->livepath, 1);
            setenv("AGO_ASK_LIVE_ANSWER", job->liveanswer, 1);
        }
        if (buf) n = engine_ask(ep, model, prompt, n_predict, threads, buf, 8192, timeout_ms);
        const char *rr = engine_last_reasoning();
        if (rr && *rr) {
            FILE *tf = fopen(job->thinkpath, "w");
            if (tf) { fwrite(rr, 1, strlen(rr), tf); fclose(tf); }
        }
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
    job->ctx_tokens = 0; job->pps = 0;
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
    {   /* 第八十八轮：F 行（cache/prompt/pred/pps）是子进程临退出前最后写的，
         * 主循环固定 150ms 轮询常在它之前读到 T 行，poll 一结束就删文件会把真实口径丢掉。
         * 这里在删之前先收下，交给调用方覆盖状态栏。 */
        char pp[160]; snprintf(pp, sizeof(pp), "%s.prog", job->outpath);
        FILE *pf = fopen(pp, "r");
        if (pf) {
            char tag[4] = {0}; long a = 0, b = 0, c = 0; double d = 0;
            if (fscanf(pf, "%3s", tag) == 1 && tag[0] == 'F' &&
                fscanf(pf, " %ld %ld %ld %lf", &a, &b, &c, &d) == 4) {
                job->ctx_tokens = a + b + c;
                job->pps = d;
            }
            fclose(pf);
        }
        unlink(pp);
    }
    unlink(job->outpath);
    unlink(job->livepath);
    unlink(job->liveanswer);
    if (got == 0 && !WIFEXITED(st)) log_eng("ask 子进程异常退出 status=%d", st);
    return 1;
}

int engine_ask_take_reasoning(ask_job_t *job, char *out, size_t cap)
{
    if (!out || cap == 0) return 0;
    out[0] = 0;
    if (!job || !job->thinkpath[0]) return 0;
    FILE *f = fopen(job->thinkpath, "r");
    if (!f) return 0;
    size_t got = fread(out, 1, cap - 1, f);
    fclose(f);
    out[got] = 0;
    unlink(job->thinkpath);
    return got > 0 ? 1 : 0;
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
    unlink(job->thinkpath);
    unlink(job->livepath);
    unlink(job->liveanswer);
}
