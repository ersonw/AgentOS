/* tool.c — 可重入 shell 工具调用（第六十四轮）
 * 只做一件事：把一条 shell 命令跑完、把 stdout+stderr 收成一段文本、绝不把调用方挂死。
 */
#include "tool.h"
#include "agentos.h"
#include <sys/wait.h>
#include <sys/time.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <stdio.h>
#include <signal.h>
#include <fcntl.h>
#include <poll.h>

#define TOOL_MAX_MS 900000

static tool_result_t g_tr;

tool_result_t *tool_sh(const char *cmd, char *out, size_t cap, long timeout_ms)
{
    memset(&g_tr, 0, sizeof(g_tr));
    g_tr.rc = -1;
    if (out && cap) out[0] = 0;
    if (!cmd || !*cmd || !out || cap < 2) return &g_tr;
    /* 第七十九轮：以前超上限是"悄悄退回 20 s"——调用方日志写着 600000 ms，实际 20022 ms 就被杀，
     * 解包 Go 工具链/编译就是这么被骗死一次。超上限按上限跑，留 20 s 只用于调用方没给预算。 */
    if (timeout_ms <= 0) timeout_ms = 20000;
    if (timeout_ms > TOOL_MAX_MS) timeout_ms = TOOL_MAX_MS;

    int p[2];
    if (pipe(p) != 0) { g_tr.rc = -3; return &g_tr; }

    long t0 = (long)ETICK();
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); g_tr.rc = -1; return &g_tr; }

    if (pid == 0) {
        /* 子：自己建会话组，父进程超时后能整组杀掉（sh 可能再 fork 子命令） */
        setpgid(0, 0);
        close(p[0]);
        dup2(p[1], 1);
        dup2(p[1], 2);
        if (p[1] > 2) close(p[1]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) { dup2(devnull, 0); if (devnull > 2) close(devnull); }
        /* 第九十五轮：/sh 继承 cwd=/（只读 squashfs），custombrowser 默认把 config.dat /
         * custombrowser.db.key 写当前目录，实测在 guest 里报 read-only file system。
         * agent 调用的命令统一落到可写数据区；没有 /var/agent 的容器环境退 /tmp。 */
        if (chdir("/var/agent") != 0) chdir("/tmp");
        {   /* 第八十八轮：用户报"通过 /sh 调不到已安装的 custombrowser"。
             * /sh 子进程只继承了 agent 主进程的环境，PATH 可能没带上应用目录；
             * 这里在 exec 前显式把"系统 bin + 已安装应用 bin"排在最前面，
             * 并把 LD_LIBRARY_PATH 一起补上——否则"命令找到了、库找不到"看起来
             * 也是同一种"无法调用"，会被误判成没装。 */
            const char *oldp = getenv("PATH");
            const char *oldl = getenv("LD_LIBRARY_PATH");
            char np[900];
            snprintf(np, sizeof(np),
                     "/var/agent/apps/bin:/opt/agentos/custombrowser/bin:/opt/agentos/bin:/usr/local/bin:/bin:/sbin:/usr/bin:/usr/sbin%s%s",
                     (oldp && *oldp) ? ":" : "", (oldp && *oldp) ? oldp : "");
            setenv("PATH", np, 1);
            char nl[700];
            /* 第八十九轮补充：Linux 侧的应用很多是 .run 自解压包装出来的，
             * 自带库放在安装目录的 lib/ 下（不是 bin/）。只把 bin 放进 PATH 不够，
             * 库目录也必须进 LD_LIBRARY_PATH，否则就是"命令找到了、libxxx.so 找不到"。
             * 约定 /var/agent/apps/lib 放自带库，opt 的库也一并给上。 */
            /* 第九十五轮：CEF 的系统库（X11/GTK/NSS/GBM…）不放进 /lib，而是收在
             * /opt/agentos/lib/custombrowser，避免和根内 glibc 库混放；它必须排在
             * 应用自带库前面，否则 /sh 起 cefclient 仍是 libX11.so.6 not found。 */
            snprintf(nl, sizeof(nl), "/opt/agentos/lib/custombrowser:/opt/agentos/custombrowser/lib:/var/agent/apps/lib:/var/agent/apps/bin:/opt/agentos/lib:/opt/agentos/bin%s%s",
                     (oldl && *oldl) ? ":" : "", (oldl && *oldl) ? oldl : "");
            setenv("LD_LIBRARY_PATH", nl, 1);
            /* 第九十八轮：custombrowser 的 external 模式会直接 exec CEF；
             * 没有 Xvfb + headless 时 cefclient 在 libcef.so 内 trap int3。
             * 把包装器作为默认外部浏览器，用户显式设置时不覆盖。 */
            if (!getenv("CUSTOMBROWSER_CEFCLIENT"))
                setenv("CUSTOMBROWSER_CEFCLIENT", "/opt/agentos/bin/agent-cefclient", 0);
        }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }

    setpgid(pid, pid);               /* 与子进程的 setpgid 竞争，双方都设一次即可 */
    close(p[1]);

    size_t got = 0;
    int trunc = 0;
    int killed = 0;
    char buf[1024];
    /* 用 poll 而不是裸 read：命令一声不吭地卡住时（等网络/等设备）也要能到点杀，
     * 否则子 agent 会跟着一起挂死——这正是第六十二轮以来最怕的情况。 */
    while (1) {
        long elapsed = (long)ETICK() - t0;
        long left = timeout_ms - elapsed;
        if (left < 0) left = 0;
        struct pollfd pfd; pfd.fd = p[0]; pfd.events = POLLIN;
        int pr = poll(&pfd, 1, killed ? 300 : (int)left);
        if (pr < 0) { if (errno == EINTR) continue; break; }
        if (pr == 0) {
            if (!killed) {
                killed = 1;
                logline("tool: 命令超时 %ld ms，整组杀 %.80s", timeout_ms, cmd);
                kill(-pid, SIGKILL);  /* 整组杀，连 sh 的子命令一起 */
            }
            continue;                 /* 杀完再排空管道，直到 EOF */
        }
        ssize_t n = read(p[0], buf, sizeof(buf));
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (n == 0) break;
        for (ssize_t i = 0; i < n; i++) {
            if (got + 1 < cap) out[got++] = buf[i];
            else trunc = 1;
        }
    }
    out[got] = 0;
    g_tr.bytes = got;
    g_tr.truncated = trunc;

    int st = 0;
    waitpid(pid, &st, 0);
    g_tr.pid = pid;
    g_tr.ms = (long)ETICK() - t0;
    close(p[0]);

    if (killed)      g_tr.rc = -2;
    else if (WIFSIGNALED(st)) g_tr.rc = -3;
    else g_tr.rc = WEXITSTATUS(st);
    if (g_tr.rc == 127)   /* 第八十八轮：127 就是"找不到命令"，把 PATH 写进日志，别再靠猜 */
        logline("tool: 127 命令找不到（PATH=%s）", getenv("PATH") ? getenv("PATH") : "-");
    return &g_tr;
}

/* 第 107 轮：1.5B 会把两条无参数内置命令塞进同一行 RUN，例如
 * “RUN: /version /model\nRUN: uname -r”。原来整行被当成一条命令，/version
 * 后面的 /model 直接丢掉，三件套只剩两项。只在“每个 token 都是独立无参数
 * 内置命令”时拆行；df -h /、/sh /bin/date、/model 3 这类带参数命令保持原样。 */
static int tool_simple_builtin(const char *s)
{
    static const char *names[] = {
        "/version", "/model", "/apps", "/skill", "/tasks",
        "/devices", "/bench", "/clear", "/kbd", NULL
    };
    if (!s || !*s) return 0;
    for (int i = 0; names[i]; i++)
        if (!strcmp(s, names[i])) return 1;
    return 0;
}

static void tool_push_cmd(char cmd[][300], int *nc, int max, const char *s)
{
    if (!s || !*s || *nc >= max) return;
    for (int i = 0; i < *nc; i++)
        if (!strcmp(cmd[i], s)) return;
    snprintf(cmd[*nc], 300, "%s", s);
    (*nc)++;
}

/* 第九十六轮：RUN 行解析从 tasks.c 抽到这里。
 * 模型（qwen2.5-0.5b 实测）经常一口气给两条 RUN，只取第一条等于丢掉它想要的第二问；
 * 但同时执行多条也要去重，否则同一条命令会被跑两遍。
 * 第一百零二轮：1.5B 还会把 RUN 写成“1. Version: RUN: /version”。旧解析只认
 * 行首 RUN:，整条链会被当成普通回答、一个工具都不执行；这里改成行内定位，
 * 仍只取 RUN: 之后的命令部分，不把编号/说明带进 shell。 */
int tool_collect_runs(const char *ans, char cmd[][300], int max)
{
    int nc = 0;
    const char *p = ans;
    while (p && *p && nc < max) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        const char *run = NULL;
        for (size_t i = 0; i + 4 <= len; i++) {
            if (!strncasecmp(p + i, "RUN:", 4)) { run = p + i; break; }
        }
        if (run) {
            const char *q = run + 4;
            while (q < p + len && (*q == ' ' || *q == '\t' || *q == '`')) q++;
            size_t cl = 0;
            while (q < p + len && cl + 1 < 300) {
                char c = *q++;
                if (c == '`') break;
                cmd[nc][cl++] = c;
            }
            while (cl && (cmd[nc][cl-1] == ' ' || cmd[nc][cl-1] == '\r')) cl--;
            cmd[nc][cl] = 0;
            /* 模型偶尔会把占位符本身当命令：r112e 的 1.5B 输出了
             * "RUN: <unknown command>"，执行器把它丢给 sh，得到
             * "syntax error: unexpected end of file"。占位符不是命令，
             * 直接丢弃，别让它污染上下文和工具历史。 */
            if (cl && (cmd[nc][0] == '<' || strstr(cmd[nc], "<unknown"))) {
                cmd[nc][0] = 0;
                cl = 0;
            }
            if (cl) {
                char one[300];
                snprintf(one, sizeof(one), "%s", cmd[nc]);
                char tmp[300];
                snprintf(tmp, sizeof(tmp), "%s", one);
                char *save = NULL;
                char *tok = strtok_r(tmp, " \t", &save);
                char *toks[3];
                int nt = 0, all_simple = 1;
                while (tok) {
                    if (nt >= (int)(sizeof(toks) / sizeof(toks[0])) ||
                        !tool_simple_builtin(tok)) {
                        all_simple = 0;
                        break;
                    }
                    toks[nt++] = tok;
                    tok = strtok_r(NULL, " \t", &save);
                }
                if (all_simple && nt >= 2) {
                    for (int t = 0; t < nt; t++)
                        tool_push_cmd(cmd, &nc, max, toks[t]);
                } else {
                    tool_push_cmd(cmd, &nc, max, one);
                }
            }
        }
        p = nl ? nl + 1 : NULL;
    }
    return nc;
}

void tool_line(char *s)
{
    if (!s) return;
    for (char *q = s; *q; q++) if (*q == '\n' || *q == '\t' || *q == '\r') *q = ' ';
}
