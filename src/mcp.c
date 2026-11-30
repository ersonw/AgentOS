/* mcp.c — MCP 客户端（stdio 传输）
 *
 * 为什么做：MCP 已经是"让 Agent 用外部能力"的事实标准（文件系统、浏览器、搜索…）。
 * 这里实现最小可用集：initialize → notifications/initialized → tools/list → tools/call。
 * 传输按 MCP 的 stdio 约定：一行一个 JSON（不是 Content-Length 头那种 LSP 格式）。
 * 每次调用起一个新进程（不常驻），换来的是无状态、死不了、重启即干净。
 */
#include "agentos.h"
#include "mcp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <poll.h>
#include <ctype.h>

typedef struct { char name[64]; char cmd[512]; } srv_t;
static srv_t g_s[16];
static int g_n;

static const char *conf(void)
{
    static char p[300];
    const char *root = NULL;
    if (access("/var/agent", W_OK) == 0) root = "/var/agent";
    else root = "/tmp/agent";
    mkdir(root, 0755);
    snprintf(p, sizeof(p), "%s/mcp.tsv", root);
    return p;
}

int mcp_init(void)
{
    g_n = 0;
    FILE *f = fopen(conf(), "r");
    if (!f) return 0;
    char line[700];
    while (fgets(line, sizeof(line), f) && g_n < 16) {
        line[strcspn(line, "\r\n")] = 0;
        char *t = strchr(line, '\t');
        if (!t) continue;
        *t++ = 0;
        snprintf(g_s[g_n].name, 64, "%s", line);
        snprintf(g_s[g_n].cmd, 512, "%s", t);
        g_n++;
    }
    fclose(f);
    logline("mcp: 载入 %d 个服务端", g_n);
    return g_n;
}

int mcp_add(const char *name, const char *cmd)
{
    if (!name || !*name || !cmd || !*cmd) return -1;
    FILE *f = fopen(conf(), "a");
    if (!f) { logline("mcp: 配置写不了 %s", conf()); return -1; }
    fprintf(f, "%s\t%s\n", name, cmd);
    fclose(f);
    mcp_init();
    logline("mcp: 已添加服务端 %s（%s）", name, cmd);
    return 0;
}

int mcp_list(char *out, size_t cap)
{
    size_t used = 0;
    if (!g_n) { snprintf(out, cap, "AI> 没有 MCP 服务端（/mcp add 名字 命令）"); return 0; }
    used += snprintf(out + used, cap - used, "AI> MCP 服务端 %d 个：\n", g_n);
    for (int i = 0; i < g_n && used + 200 < cap; i++)
        used += snprintf(out + used, cap - used, "AI> %d) %s  命令：%.60s\n", i + 1, g_s[i].name, g_s[i].cmd);
    return g_n;
}

static srv_t *find(const char *name)
{
    for (int i = 0; i < g_n; i++) if (!strcmp(g_s[i].name, name)) return &g_s[i];
    return NULL;
}

/* 起一个服务端进程，收发一行一个 JSON */
typedef struct { int in, out; pid_t pid; } conn_t;

static int conn_open(srv_t *s, conn_t *c)
{
    int pi[2], po[2];
    if (pipe(pi) || pipe(po)) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        dup2(pi[0], 0); dup2(po[1], 1); dup2(po[1], 2);
        close(pi[0]); close(pi[1]); close(po[0]); close(po[1]);
        execl("/bin/sh", "sh", "-c", s->cmd, (char *)NULL);
        _exit(127);
    }
    close(pi[0]); close(po[1]);
    c->pid = pid; c->in = pi[1]; c->out = po[0];
    return 0;
}

static void conn_close(conn_t *c)
{
    close(c->in);
    /* 先礼后兵：关 stdin 让服务端自己退，1s 不退再杀 */
    for (int i = 0; i < 10; i++) {
        int st = 0;
        if (waitpid(c->pid, &st, WNOHANG) == c->pid) { close(c->out); return; }
        usleep(100000);
    }
    kill(c->pid, SIGKILL);
    int st = 0; waitpid(c->pid, &st, 0);
    close(c->out);
}

static int send_line(conn_t *c, const char *json)
{
    char buf[4096];
    int n = snprintf(buf, sizeof(buf), "%s\n", json);
    return write(c->in, buf, n) == n ? 0 : -1;
}

/* 等一行响应（带超时）；返回 0 表示拿到 */
static int read_line(conn_t *c, char *out, size_t cap, int ms)
{
    size_t used = 0;
    long spent = 0;
    while ((int)spent < ms) {
        struct pollfd p = { .fd = c->out, .events = POLLIN };
        int pr = poll(&p, 1, 100);
        spent += 100;
        if (pr <= 0) continue;
        char ch;
        if (read(c->out, &ch, 1) <= 0) return -1;
        if (ch == '\n') { out[used] = 0; return used ? 0 : -1; }
        if (used + 1 < cap) out[used++] = ch;
    }
    return -1;
}

/* 从一行 JSON 里抠出 "name":"xxx" 的所有出现 */
static int collect_names(const char *js, char *out, size_t cap)
{
    size_t used = 0; int n = 0;
    const char *p = js;
    while ((p = strstr(p, "\"name\":\""))) {
        p += 8;
        char nm[128]; size_t i = 0;
        while (*p && *p != '"' && i + 1 < sizeof(nm)) nm[i++] = *p++;
        nm[i] = 0;
        used += snprintf(out + used, cap - used, "%s%s", n ? ", " : "", nm);
        n++;
    }
    return n;
}

static int session(srv_t *s, const char *tool, const char *args, char *out, size_t cap, int want_list)
{
    conn_t c;
    if (conn_open(s, &c) != 0) { logline("mcp: 起不来 %s", s->cmd); return -1; }
    char line[8192];
    send_line(&c, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},\"clientInfo\":{\"name\":\"AgentOS\",\"version\":\"" AGENTOS_VERSION "\"}}}");
    if (read_line(&c, line, sizeof(line), 15000) != 0) { logline("mcp: initialize 无响应"); conn_close(&c); return -1; }
    logline("mcp: initialize ok %.120s", line);
    send_line(&c, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");

    int rc = -1;
    if (want_list) {
        send_line(&c, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\",\"params\":{}}");
        if (read_line(&c, line, sizeof(line), 20000) == 0) {
            int n = collect_names(line, out, cap);
            rc = n;
            logline("mcp: tools/list → %d 个", n);
        }
    } else if (tool) {
        char req[8192];
        snprintf(req, sizeof(req), "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"%s\",\"arguments\":%s}}",
                 tool, args && *args ? args : "{}");
        send_line(&c, req);
        if (read_line(&c, line, sizeof(line), 30000) == 0) {
            snprintf(out, cap, "%s", line);
            rc = 0;
            logline("mcp: tools/call %s → %d 字节", tool, (int)strlen(line));
        }
    }
    conn_close(&c);
    return rc;
}

int mcp_tools(const char *name, char *out, size_t cap)
{
    srv_t *s = find(name);
    if (!s) return -1;
    return session(s, NULL, NULL, out, cap, 1);
}

int mcp_call(const char *name, const char *tool, const char *args_json, char *out, size_t cap)
{
    srv_t *s = find(name);
    if (!s) return -1;
    return session(s, tool, args_json, out, cap, 0);
}
