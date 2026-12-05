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

typedef struct { char name[64]; char kind[8]; char target[512]; char keyfile[300]; } srv_t;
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

/* 镜像首启默认带一个 cbmcpd 的 HTTP 服务端：/mcp 不能是空列表。
 * 只在配置里完全没有 cb 时追加；用户已有同名项（包括旧 stdio 行）不动，
 * 避免把用户的显式配置悄悄改掉。写失败只记日志，不阻断启动。 */
static void mcp_seed_default(void)
{
    const char *p = conf();
    FILE *f = fopen(p, "a+");
    if (!f) { logline("mcp: 首启默认配置写不了 %s", p); return; }
    char line[700];
    int found = 0;
    rewind(f);
    while (fgets(line, sizeof(line), f)) {
        char name[64] = "";
        if (sscanf(line, "%63[^\t]", name) == 1 && !strcmp(name, "cb")) { found = 1; break; }
    }
    if (!found) {
        fprintf(f, "cb\thttp\thttp://127.0.0.1:9333/mcp\t\n");
        fflush(f);
        logline("mcp: 首启已写入默认服务端 cb http://127.0.0.1:9333/mcp");
    }
    fclose(f);
}

int mcp_init(void)
{
    g_n = 0;
    mcp_seed_default();
    FILE *f = fopen(conf(), "r");
    if (!f) return 0;
    char line[700];
    while (fgets(line, sizeof(line), f) && g_n < 16) {
        line[strcspn(line, "\r\n")] = 0;
        char *t = strchr(line, '\t');
        if (!t) continue;
        *t++ = 0;
        srv_t *s = &g_s[g_n];
        memset(s, 0, sizeof(*s));
        snprintf(s->name, sizeof(s->name), "%s", line);
        if (!strncmp(t, "http\t", 5)) {
            snprintf(s->kind, sizeof(s->kind), "http");
            t += 5;
            char *k = strchr(t, '\t');
            if (k) { *k++ = 0; snprintf(s->keyfile, sizeof(s->keyfile), "%s", k); }
            snprintf(s->target, sizeof(s->target), "%s", t);
        } else {
            snprintf(s->kind, sizeof(s->kind), "stdio");
            snprintf(s->target, sizeof(s->target), "%s", t);
        }
        g_n++;
    }
    fclose(f);
    logline("mcp: 载入 %d 个服务端", g_n);
    return g_n;
}

static const char *key_root(void)
{
    static char p[300];
    const char *root = NULL;
    if (access("/var/agent", W_OK) == 0) root = "/var/agent";
    else root = "/tmp/agent";
    mkdir(root, 0755);
    snprintf(p, sizeof(p), "%s/mcp-keys", root);
    mkdir(p, 0755);
    return p;
}

static int safe_name(const char *s)
{
    if (!s || !*s || strlen(s) >= 64) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (!isalnum(*p) && *p != '_' && *p != '-' && *p != '.') return 0;
    return 1;
}

int mcp_add_http(const char *name, const char *url, const char *token)
{
    if (!safe_name(name) || !url || !*url) return -1;
    if (strchr(url, '\t') || strchr(url, '\n') || strchr(url, '\r')) return -1;
    char kf[320] = "";
    if (token && *token) {
        if (strlen(token) > 500) return -1;
        snprintf(kf, sizeof(kf), "%s/%s.key", key_root(), name);
        FILE *k = fopen(kf, "w");
        if (!k) { logline("mcp: 写 key 失败 %s", kf); return -1; }
        fputs(token, k); fclose(k);
        chmod(kf, 0600);
    }
    FILE *f = fopen(conf(), "a");
    if (!f) { logline("mcp: 配置写不了 %s", conf()); return -1; }
    fprintf(f, "%s\thttp\t%s\t%s\n", name, url, kf);
    fclose(f);
    mcp_init();
    logline("mcp: 已添加 HTTP 服务端 %s（%.120s）", name, url);
    return 0;
}

int mcp_add_zenlayer(const char *name, const char *tenant, const char *provider, const char *token)
{
    if (!safe_name(tenant) || !safe_name(provider)) return -1;
    char url[512];
    snprintf(url, sizeof(url), "https://mcp.ecn.ai/%s/%s/mcp", tenant, provider);
    return mcp_add_http(name, url, token);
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
    if (!g_n) { snprintf(out, cap, "AI> 没有 MCP 服务端（/mcp add 名字 命令 或 /mcp add-http 名字 URL [key]）"); return 0; }
    used += snprintf(out + used, cap - used, "AI> MCP 服务端 %d 个：\n", g_n);
    for (int i = 0; i < g_n && used + 300 < cap; i++) {
        if (!strcmp(g_s[i].kind, "http")) {
            struct stat st;
            int keyok = g_s[i].keyfile[0] && stat(g_s[i].keyfile, &st) == 0;
            const char *keystate = !g_s[i].keyfile[0] ? "未配置（匿名）" : keyok ? "ok" : "缺（文件不存在）";
            used += snprintf(out + used, cap - used, "AI> %d) %s  HTTP %.80s key=%s\n",
                             i + 1, g_s[i].name, g_s[i].target, keystate);
        } else {
            used += snprintf(out + used, cap - used, "AI> %d) %s  命令：%.60s\n",
                             i + 1, g_s[i].name, g_s[i].target);
        }
    }
    return g_n;
}

static srv_t *find(const char *name)
{
    /* 同名后写入的覆盖先写入的：/mcp add-http 重复执行时至少不会再用旧 URL */
    for (int i = g_n - 1; i >= 0; i--) if (!strcmp(g_s[i].name, name)) return &g_s[i];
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
        execl("/bin/sh", "sh", "-c", s->target, (char *)NULL);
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
    if (conn_open(s, &c) != 0) { logline("mcp: 起不来 %s", s->target); return -1; }
    /* 与 mcp_http.c 的 MAX_PAYLOAD 对齐：stdio 服务端的 tools/list 也可能
     * 超过 8 KB，旧缓冲会把后半段工具名静默吃掉。 */
    static char line[32768];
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
    if (!strcmp(s->kind, "http")) return mcp_http_tools(s->target, s->keyfile, out, cap);
    return session(s, NULL, NULL, out, cap, 1);
}

int mcp_call(const char *name, const char *tool, const char *args_json, char *out, size_t cap)
{
    srv_t *s = find(name);
    if (!s) return -1;
    if (!strcmp(s->kind, "http")) return mcp_http_call(s->target, s->keyfile, tool, args_json, out, cap);
    return session(s, tool, args_json, out, cap, 0);
}
