/* mcp_http.c — MCP Streamable HTTP 传输（Zenlayer MCPG / 任意远程 MCP）
 *
 * 和 mcp.c 的 stdio 传输共用 initialize → notifications/initialized → tools/list/call 语义，
 * 但远程 MCP 每次请求是独立 HTTP POST，服务端可能用 Mcp-Session-Id 保存会话；
 * 所以这里在一次 tools 调用里复用同一个 session，并且把 Bearer key 只写进 0600 临时头文件，
 * 不出现在命令行、不写进 mcp.tsv。
 */
#include "agentos.h"
#include "mcp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <ctype.h>
#include <strings.h>

#define CURL_BIN "/opt/agentos/bin/curl"
#define MAX_BODY 65536
/* tools/list 的 JSON 会随工具数增长：cb 的 20 个工具实测 11,988 字节，
 * 旧代码用 8 KB 栈缓冲装 payload，第 15 个工具起被静默截掉，
 * `/mcp tools cb` 只显示 14 个（browser_screenshot/cdp_command 都看不到）。
 * 32 KB 覆盖这个量级，仍远小于 MAX_BODY。 */
#define MAX_PAYLOAD 32768

static const char *curl_path(void)
{
    if (access(CURL_BIN, X_OK) == 0) return CURL_BIN;
    return "curl";
}

static int safe_url(const char *u)
{
    if (!u || !*u) return 0;
    if (strncmp(u, "https://", 8) != 0 && strncmp(u, "http://", 7) != 0) return 0;
    for (const char *p = u; *p; p++) {
        if (*p == '\'' || *p == '\n' || *p == '\r' || *p == '`') return 0;
        if (*p < 0x20) return 0;
    }
    return 1;
}

static int read_key(const char *keyfile, char *out, size_t cap)
{
    out[0] = 0;
    /* 没有 keyfile 不是“读到空 key”，而是匿名请求：必须返回 -1，
     * 否则调用方会写出空的 `Authorization: Bearer `，把无鉴权端点打成 401。 */
    if (!keyfile || !*keyfile) return -1;
    FILE *f = fopen(keyfile, "r");
    if (!f) return -1;
    if (!fgets(out, cap, f)) out[0] = 0;
    fclose(f);
    out[strcspn(out, "\r\n")] = 0;
    return out[0] ? 0 : -1;
}

/* 从一个 HTTP 头块里取 Mcp-Session-Id（大小写不敏感） */
static void header_value(const char *headers, const char *name, char *out, size_t cap)
{
    out[0] = 0;
    const char *p = headers;
    size_t n = strlen(name);
    while (*p) {
        const char *e = strchr(p, '\n');
        if (!e) e = p + strlen(p);
        if ((size_t)(e - p) > n && strncasecmp(p, name, n) == 0 && p[n] == ':') {
            const char *v = p + n + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t i = 0;
            while (v < e && *v != '\r' && *v != '\n' && i + 1 < cap) out[i++] = *v++;
            out[i] = 0;
            return;
        }
        p = *e ? e + 1 : e;
    }
}

/* SSE 的 data: 负载；服务端也可能直接返回 JSON。取第一个带 result/error 的 data 行。 */
static void extract_payload(const char *raw, char *out, size_t cap)
{
    out[0] = 0;
    const char *first = NULL;
    const char *p = raw;
    while (*p) {
        const char *e = strchr(p, '\n');
        if (!e) e = p + strlen(p);
        if (strncmp(p, "data:", 5) == 0) {
            const char *v = p + 5;
            while (*v == ' ') v++;
            if (!first) first = v;
            if (strstr(v, "\"result\"") || strstr(v, "\"error\"")) {
                size_t n = (size_t)(e - v);
                if (n >= cap) n = cap - 1;
                memcpy(out, v, n);
                out[n] = 0;
                /* 去掉行尾 CR */
                n = strlen(out);
                while (n && (out[n - 1] == '\r' || out[n - 1] == '\n')) out[--n] = 0;
                return;
            }
        } else if (*p == '{' && !first) {
            size_t n = strlen(p);
            if (n >= cap) n = cap - 1;
            memcpy(out, p, n);
            out[n] = 0;
            return;
        }
        p = *e ? e + 1 : e;
    }
    if (first) {
        size_t n = strlen(first);
        if (n >= cap) n = cap - 1;
        memcpy(out, first, n);
        out[n] = 0;
    }
}

static int json_string(const char *js, const char *key, char *out, size_t cap)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(js, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ') p++;
    if (*p != '"') return -1;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < cap) {
        if (*p == '\\' && p[1]) p++;
        out[i++] = *p++;
    }
    out[i] = 0;
    return 0;
}

/* 发一次 HTTP POST；body/hdr/status 由调用方提供。headers 文件保存响应头。 */
static int http_post(const char *url, const char *keyfile, const char *session,
                     const char *proto, const char *json, char *body, size_t bodycap,
                     char *headers, size_t hcap, char *sess_out, size_t scap,
                     int *http_status, int timeout_s)
{
    char dir[] = "/tmp/agomcpXXXXXX";
    char hfile[128], jfile[128], ofile[128], dfile[128], errfile[128];
    int ok = -1;

    if (!safe_url(url)) { logline("mcp-http: URL 非法 %s", url ? url : "(空)"); return -1; }
    if (!mkdtemp(dir)) { logline("mcp-http: 建临时目录失败"); return -1; }
    chmod(dir, 0700);
    snprintf(hfile, sizeof(hfile), "%s/h", dir);
    snprintf(jfile, sizeof(jfile), "%s/j", dir);
    snprintf(ofile, sizeof(ofile), "%s/o", dir);
    snprintf(dfile, sizeof(dfile), "%s/d", dir);
    snprintf(errfile, sizeof(errfile), "%s/e", dir);

    FILE *hf = fopen(hfile, "w");
    if (!hf) goto done;
    chmod(hfile, 0600);
    fputs("Content-Type: application/json\n", hf);
    fputs("Accept: application/json, text/event-stream\n", hf);
    if (session && *session) fprintf(hf, "Mcp-Session-Id: %s\n", session);
    if (proto && *proto) fprintf(hf, "MCP-Protocol-Version: %s\n", proto);
    char key[512];
    if (read_key(keyfile, key, sizeof(key)) == 0) fprintf(hf, "Authorization: Bearer %s\n", key);
    fclose(hf);

    FILE *jf = fopen(jfile, "w");
    if (!jf) goto done;
    chmod(jfile, 0600);
    fputs(json, jf);
    fclose(jf);

    char cmd[4096];
    snprintf(cmd, sizeof(cmd),
             "%s -sS -N --connect-timeout 15 --max-time %d -D '%s' -o '%s' -w '%%{http_code}' "
             "-H @'%s' --data-binary @'%s' '%s' 2>'%s'",
             curl_path(), timeout_s, dfile, ofile, hfile, jfile, url, errfile);
    FILE *pf = popen(cmd, "r");
    if (!pf) { logline("mcp-http: popen 失败"); goto done; }
    char status[32] = "";
    if (fgets(status, sizeof(status), pf)) status[strcspn(status, "\r\n")] = 0;
    int rc = pclose(pf);
    int code = atoi(status);
    if (http_status) *http_status = code;

    FILE *hf2 = fopen(dfile, "r");
    headers[0] = 0;
    if (hf2) {
        size_t n = fread(headers, 1, hcap - 1, hf2);
        headers[n] = 0;
        fclose(hf2);
    }
    body[0] = 0;
    FILE *bf = fopen(ofile, "r");
    if (bf) {
        size_t n = fread(body, 1, bodycap - 1, bf);
        body[n] = 0;
        fclose(bf);
    }
    if (sess_out) header_value(headers, "Mcp-Session-Id", sess_out, scap);

    if (rc != 0 || code <= 0) {
        char em[256] = "";
        FILE *ef = fopen(errfile, "r");
        if (ef) { if (!fgets(em, sizeof(em), ef)) em[0] = 0; fclose(ef); }
        em[strcspn(em, "\r\n")] = 0;
        logline("mcp-http: curl rc=%d http=%d %s", rc, code, em);
        goto done;
    }
    if (code >= 400) {
        logline("mcp-http: HTTP %d %.300s", code, body);
        goto done;
    }
    ok = 0;
done:
    unlink(hfile); unlink(jfile); unlink(ofile); unlink(dfile); unlink(errfile);
    rmdir(dir);
    return ok;
}

/* 一次完整会话：initialize -> initialized -> tools/list 或 tools/call */
static int session(const char *url, const char *keyfile, const char *tool,
                   const char *args, char *out, size_t cap, int want_list)
{
    char body[MAX_BODY], headers[4096], session[256] = "", proto[64] = "";
    int st = 0;
    static char payload[MAX_PAYLOAD];   /* 32 KB：tools/list 全量，避免静默截断 */
    const char *versions[] = { "2025-06-18", "2024-11-05" };
    int init_ok = 0;
    for (int vi = 0; vi < 2 && !init_ok; vi++) {
        char init[512];
        snprintf(init, sizeof(init),
                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
                 "\"protocolVersion\":\"%s\",\"capabilities\":{},"
                 "\"clientInfo\":{\"name\":\"AgentOS\",\"version\":\"" AGENTOS_VERSION "\"}}}",
                 versions[vi]);
        session[0] = 0;
        if (http_post(url, keyfile, NULL, NULL, init, body, sizeof(body), headers, sizeof(headers),
                      session, sizeof(session), &st, 30) != 0) {
            logline("mcp-http: initialize %s 失败（HTTP %d）", versions[vi], st);
            if (st == 401 || st == 403) return -1;
            continue;
        }
        extract_payload(body, payload, sizeof(payload));
        if (strstr(payload, "\"result\"")) {
            snprintf(proto, sizeof(proto), "%s", versions[vi]);
            char pv[64];
            if (json_string(payload, "protocolVersion", pv, sizeof(pv)) == 0)
                snprintf(proto, sizeof(proto), "%s", pv);
            init_ok = 1;
        } else {
            logline("mcp-http: initialize %s 无 result %.200s", versions[vi], payload);
        }
    }
    if (!init_ok) return -1;
    logline("mcp-http: initialize ok session=%s proto=%s", session[0] ? session : "-", proto);

    if (http_post(url, keyfile, session, proto,
                  "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}",
                  body, sizeof(body), headers, sizeof(headers), NULL, 0, &st, 15) != 0)
        logline("mcp-http: initialized 未确认（继续）");

    int rc = -1;
    if (want_list) {
        if (http_post(url, keyfile, session, proto,
                      "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\",\"params\":{}}",
                      body, sizeof(body), headers, sizeof(headers), NULL, 0, &st, 30) == 0) {
            extract_payload(body, payload, sizeof(payload));
            if (strstr(payload, "\"result\"")) {
                int n = 0;
                size_t used = 0;
                const char *p = payload;
                while ((p = strstr(p, "\"name\":\"")) != NULL) {
                    p += 8;
                    char nm[128]; size_t i = 0;
                    while (*p && *p != '"' && i + 1 < sizeof(nm)) nm[i++] = *p++;
                    nm[i] = 0;
                    used += snprintf(out + used, cap > used ? cap - used : 0, "%s%s", n ? ", " : "", nm);
                    n++;
                    if (used + 2 >= cap) break;
                }
                rc = n;
                logline("mcp-http: tools/list → %d 个", n);
            } else logline("mcp-http: tools/list 无 result %.200s", payload);
        }
    } else if (tool) {
        char req[8192];
        snprintf(req, sizeof(req),
                 "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"%s\",\"arguments\":%s}}",
                 tool, args && *args ? args : "{}");
        if (http_post(url, keyfile, session, proto, req, body, sizeof(body), headers, sizeof(headers),
                      NULL, 0, &st, 45) == 0) {
            extract_payload(body, payload, sizeof(payload));
            snprintf(out, cap, "%s", payload);
            rc = 0;
            logline("mcp-http: tools/call %s → HTTP %d / %d 字节", tool, st, (int)strlen(payload));
        }
    }
    return rc;
}

int mcp_http_tools(const char *url, const char *keyfile, char *out, size_t cap)
{
    if (out && cap) out[0] = 0;
    return session(url, keyfile, NULL, NULL, out, cap, 1);
}

int mcp_http_call(const char *url, const char *keyfile, const char *tool,
                  const char *args_json, char *out, size_t cap)
{
    if (out && cap) out[0] = 0;
    return session(url, keyfile, tool, args_json, out, cap, 0);
}
