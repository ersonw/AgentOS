/* remote.c — 远端模型平台（HTTP 流式）
 *
 * 为什么要这个（账本"线上平台"需求）：本机性能不足时，用户可以把对话改走云端模型。
 * 只依赖镜像里已有的静态 curl（https）+ 一份用户自己填的 providers.tsv，不把 key 写进代码。
 *
 * 两种协议：
 *   openai   POST {base}/chat/completions  Authorization: Bearer …  stream=true，SSE "data:" 增量
 *   anthropic POST {base}/messages  x-api-key + anthropic-version，SSE content_block_delta
 * 判据：curl rc、收到的正文长度、[DONE]/message_stop；任何一步失败都把原话写日志。
 */
#include "agentos.h"
#include "remote.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#define CURL "/opt/agentos/bin/curl"

static const char *curl_path(void)
{
    if (access(CURL, X_OK) == 0) return CURL;
    return "curl";
}

typedef struct {
    char name[64], kind[16], base[256], model[128], keyfile[256];
} prov_t;

static prov_t g_p[16];
static int g_np;
static int g_cur = -1;          /* -1 = 本地 */
static char g_reason[131072];   /* 最近一轮远端 API 返回的推理增量 */
static const char *g_ctx = "";  /* 完整历史对话（由 PID1 维护，按模型 1M 上下文尽量保留） */
void remote_set_context(const char *ctx) { g_ctx = ctx ? ctx : ""; }

/* secrets 根可写性实测决定：只读 squashfs 根下 /var/agent 写不进去（日志里 errno），退 /tmp */
static const char *secrets_root(void)
{
    const char *e = getenv("AGO_SECRETS");
    if (e && *e) return e;
    if (access("/var/agent", W_OK) == 0) return "/var/agent/secrets";
    return "/tmp/secrets";
}

static const char *conf_path(void)
{
    const char *e = getenv("AGO_PROVIDERS");
    if (e && *e) return e;
    static char b[256];
    snprintf(b, sizeof(b), "%s/providers.tsv", secrets_root());
    return b;
}

static void mkd(const char *p)
{
    char t[512];
    snprintf(t, sizeof(t), "%s", p);
    for (char *s = t + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(t, 0755); *s = '/'; }
    mkdir(t, 0755);
}

/* 只建父目录：别把文件名本身建成目录（踩过：profiders.tsv 变成目录后 fopen 一直失败） */
static void mkd_parent(const char *p)
{
    char t[512];
    snprintf(t, sizeof(t), "%s", p);
    char *s = strrchr(t, '/');
    if (s) { *s = 0; mkd(t); }
}

static int select_current(const char *name);

static int load(void)
{
    g_np = 0; g_cur = -1;
    FILE *f = fopen(conf_path(), "r");
    if (!f) return 0;
    char line[900];
    while (fgets(line, sizeof(line), f) && g_np < 16) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0] || line[0] == '#') continue;
        prov_t *p = &g_p[g_np];
        char *s = line;
        char *fld[5] = {0};
        for (int i = 0; i < 5 && s; i++) {
            fld[i] = s;
            char *t = strchr(s, '\t');
            if (t) *t++ = 0;
            s = t;
        }
        if (!fld[0] || !fld[1] || !fld[2] || !fld[3]) continue;
        snprintf(p->name, sizeof(p->name), "%s", fld[0]);
        snprintf(p->kind, sizeof(p->kind), "%s", fld[1]);
        snprintf(p->base, sizeof(p->base), "%s", fld[2]);
        snprintf(p->model, sizeof(p->model), "%s", fld[3]);
        snprintf(p->keyfile, sizeof(p->keyfile), "%s", fld[4] ? fld[4] : "");
        g_np++;
    }
    fclose(f);
    const char *env_cur = getenv("AGO_PROVIDER");
    if (env_cur && *env_cur) { select_current(env_cur); return g_np; }
    char curp[320];
    snprintf(curp, sizeof(curp), "%s/providers.current", secrets_root());
    FILE *cf = fopen(curp, "r");
    if (cf) {
        char cur[64] = "";
        if (fgets(cur, sizeof(cur), cf)) { cur[strcspn(cur, "\r\n")] = 0; select_current(cur); }
        fclose(cf);
    }
    return g_np;
}

int remote_init(void) { return load(); }
int remote_count(void) { return g_np; }
const char *remote_current(void) { return g_cur >= 0 ? g_p[g_cur].name : NULL; }
const char *remote_last_reasoning(void) { return g_reason; }

/* 当前后端必须跨重启保留。写 providers.current（与 providers.tsv 同一持久目录），
 * 启动时 load() 在环境变量之后读它；/provider use local 写 "local" 而不是删文件，
 * 这样用户的选择不会被“默认值”悄悄改回去。 */
static void save_current(const char *name)
{
    char p[320];
    snprintf(p, sizeof(p), "%s/providers.current", secrets_root());
    mkd_parent(p);
    FILE *f = fopen(p, "w");
    if (!f) { logline("remote: 当前后端保存失败 %s", p); return; }
    fprintf(f, "%s\n", (name && *name) ? name : "local");
    fclose(f);
}

static int select_current(const char *name)
{
    if (!name || !*name || !strcmp(name, "local")) { g_cur = -1; return 0; }
    for (int i = g_np - 1; i >= 0; i--) if (!strcmp(g_p[i].name, name)) { g_cur = i; return 0; }
    return -1;
}

int remote_use(const char *name)
{
    if (select_current(name) == 0) {
        save_current(name);
        logline("remote: 当前后端 = %s（已持久化）", g_cur >= 0 ? g_p[g_cur].name : "本地引擎");
        return 0;
    }
    logline("remote: 没有这个平台：%s", name);
    return -1;
}

const char *remote_model(void)
{
    return g_cur >= 0 ? g_p[g_cur].model : NULL;
}

int remote_list(char *out, size_t cap)
{
    if (!g_np) { snprintf(out, cap, "AI> 还没配置远端平台（/provider add <名字> <类型> <base_url> <模型> <key>）"); return 0; }
    size_t used = snprintf(out, cap, "AI> 远端平台 %d 个，当前：%s\n", g_np, g_cur >= 0 ? g_p[g_cur].name : "本地引擎");
    for (int i = 0; i < g_np && used + 300 < cap; i++) {
        struct stat st;
        int keyok = g_p[i].keyfile[0] && stat(g_p[i].keyfile, &st) == 0;
        /* 第一项必须是 %d：E283 实测把 i+1（int）喂给 %s，%s 拿到指针 0x1，
         * glibc 在 __strlen_sse2 读地址 1 → SIGSEGV → PID1 死 → kernel panic。
         * 这个分支只在“已配置至少一个平台”时走到，空列表反而看不出来。 */
        used += snprintf(out + used, cap - used, "AI> %d) %s [%s] %s model=%s key=%s%s\n",
                         i + 1, g_p[i].name, g_p[i].kind, g_p[i].base, g_p[i].model,
                         keyok ? "ok" : "缺", i == g_cur ? "  <- 当前" : "");
    }
    return g_np;
}

int remote_add(const char *name, const char *kind, const char *base, const char *model, const char *key)
{
    if (!name || !kind || !base || !model) return -1;
    mkd_parent(conf_path());
    if (key && *key) {
        char kf[320];
        snprintf(kf, sizeof(kf), "%s/keys/%s.key", secrets_root(), name);
        mkd(secrets_root());
        { char kd[340]; snprintf(kd, sizeof(kd), "%s/keys", secrets_root()); mkd(kd); }
        FILE *f = fopen(kf, "w");
        if (!f) { logline("remote: 写 key 失败 %s", kf); return -1; }
        fputs(key, f); fclose(f);
        chmod(kf, 0600);
        FILE *cf = fopen(conf_path(), "a");
        if (!cf) { logline("remote: 打不开配置 %s", conf_path()); return -1; }
        fprintf(cf, "%s\t%s\t%s\t%s\t%s\n", name, kind, base, model, kf);
        fclose(cf);
    } else {
        FILE *cf = fopen(conf_path(), "a");
        if (!cf) { logline("remote: 打不开配置 %s", conf_path()); return -1; }
        fprintf(cf, "%s\t%s\t%s\t%s\t\n", name, kind, base, model);
        fclose(cf);
    }
    load();
    logline("remote: 已添加平台 %s（%s %s）", name, kind, model);
    return 0;
}

/* ---------------- 一轮流式请求 ---------------- */

static void jesc(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 8 < cap; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (c == '\r') continue;
        else if (c == '\t') { out[o++] = '\\'; out[o++] = 't'; }
        else if (c < 0x20) continue;
        else out[o++] = (char)c;
    }
    out[o] = 0;
}

/* SSE 增量：从一行里抽 "content":"…" 或 "text":"…" 的值。
 * 修过的真实崩溃（第二十六轮）：旧写法 `while ((p = strstr(p,"\"content\":\"")) || (p = strstr(p,"\"text\":\"")))`
 * 在第一种没命中时把 p 置成 NULL，短路求值又把 NULL 喂给第二个 strstr → 段错误，init 直接 panic
 * （guest 日志：`init[1]: segfault at 0 ip ... in __strchr_sse2` / `Kernel panic - not syncing: Attempted to kill init!`）。
 * 现在：逐个 key 独立扫描、NULL 一定先判、冒号后允许空格（OpenAI 两种写法 "content":"x" 与 "content": "x" 都有）、
 * 值里的转义按 \n \t \uXXXX 还原，没闭合的片段直接丢（宁可少一个字，不能崩）。 */
static int sse_collect(const char *s, char *out, size_t cap, int *hits)
{
    size_t o = strlen(out);
    int n = 0;
    static const char *keys[] = { "\"content\":", "\"text\":" };
    for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
        const char *p = s;
        while ((p = strstr(p, keys[k])) != NULL) {
            const char *v = p + strlen(keys[k]);
            while (*v == ' ') v++;
            if (*v != '"') { p = v; continue; }
            v++;
            n++;
            while (*v && *v != '"' && o + 4 < cap) {
                if (*v == '\\') {
                    v++;
                    switch (*v) {
                    case 'n': out[o++] = '\n'; break;
                    case 't': out[o++] = ' '; break;
                    case 'u': {
                        unsigned u = 0;
                        for (int i = 1; i <= 4 && v[i]; i++) {
                            u <<= 4; char c = v[i];
                            u += (c >= '0' && c <= '9') ? (unsigned)(c - '0') : (unsigned)((c | 32) - 'a' + 10);
                        }
                        if (u < 0x80) out[o++] = (char)u;
                        else if (u < 0x800) { out[o++] = (char)(0xC0 | (u >> 6)); out[o++] = (char)(0x80 | (u & 0x3F)); }
                        else { out[o++] = (char)(0xE0 | (u >> 12)); out[o++] = (char)(0x80 | ((u >> 6) & 0x3F)); out[o++] = (char)(0x80 | (u & 0x3F)); }
                        v += 4; break;
                    }
                    case '\0': goto done;
                    default: out[o++] = *v; break;
                    }
                    if (*v) v++;
                    continue;
                }
                out[o++] = *v++;
            }
            if (*v == '"') p = v + 1; else p = v;      /* 没闭合就跳到末尾，别死循环 */
            if (o + 4 >= cap) goto done;
        }
    }
done:
    out[o] = 0;
    if (hits) *hits = n;
    return (int)o;
}

/* 第三方 API 的推理增量。OpenAI 兼容端常用 "reasoning_content"（DeepSeek/硅基流动等）
 * 或 "reasoning"（部分网关）；Anthropic 的 thinking_delta 用 "thinking"。
 * 与正文分开收集，避免思考里的 RUN: 被主对话工具循环误执行。 */
static int sse_collect_think(const char *s, char *out, size_t cap, int *hits)
{
    size_t o = strlen(out);
    int n = 0;
    static const char *keys[] = { "\"reasoning_content\":", "\"reasoning\":", "\"thinking\":" };
    for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
        const char *p = s;
        while ((p = strstr(p, keys[k])) != NULL) {
            const char *v = p + strlen(keys[k]);
            while (*v == ' ') v++;
            if (*v != '"') { p = v; continue; }
            v++;
            n++;
            while (*v && *v != '"' && o + 4 < cap) {
                if (*v == '\\') {
                    v++;
                    switch (*v) {
                    case 'n': out[o++] = '\n'; break;
                    case 't': out[o++] = ' '; break;
                    case 'u': {
                        unsigned u = 0;
                        for (int i = 1; i <= 4 && v[i]; i++) {
                            u <<= 4; char c = v[i];
                            u += (c >= '0' && c <= '9') ? (unsigned)(c - '0') : (unsigned)((c | 32) - 'a' + 10);
                        }
                        if (u < 0x80) out[o++] = (char)u;
                        else if (u < 0x800) { out[o++] = (char)(0xC0 | (u >> 6)); out[o++] = (char)(0x80 | (u & 0x3F)); }
                        else { out[o++] = (char)(0xE0 | (u >> 12)); out[o++] = (char)(0x80 | ((u >> 6) & 0x3F)); out[o++] = (char)(0x80 | (u & 0x3F)); }
                        v += 4; break;
                    }
                    case '\0': goto done;
                    default: out[o++] = *v; break;
                    }
                    if (*v) v++;
                    continue;
                }
                out[o++] = *v++;
            }
            if (*v == '"') p = v + 1; else p = v;
            if (o + 4 >= cap) goto done;
        }
    }
done:
    out[o] = 0;
    if (hits) *hits = n;
    return (int)o;
}

static int get_key(const prov_t *p, char *out, size_t cap)
{
    out[0] = 0;
    if (!p->keyfile[0]) return -1;
    FILE *f = fopen(p->keyfile, "r");
    if (!f) return -1;
    if (!fgets(out, cap, f)) out[0] = 0;
    fclose(f);
    out[strcspn(out, "\r\n")] = 0;
    return out[0] ? 0 : -1;
}

/* 推理增量落盘：PID1 的 UI 线程轮询这个文件，SSE 每来一段就重绘一次。
 * 只给子进程设了 AGO_ASK_LIVE；同步调用（/provider 测试）没有这个变量，不写文件。 */
static void live_think_write(const char *text)
{
    const char *p = getenv("AGO_ASK_LIVE");
    if (!p || !*p || !text || !*text) return;
    FILE *f = fopen(p, "w");
    if (!f) return;
    fwrite(text, 1, strlen(text), f);
    fflush(f);
    fclose(f);
}

/* 正文回答的增量落盘。与推理分开文件，UI 才能把“思考”与“回答”
 * 各自从基线重画；如果混在一个文件里，正文一更新就会把推理行覆盖掉。 */
static void live_answer_write(const char *text)
{
    const char *p = getenv("AGO_ASK_LIVE_ANSWER");
    if (!p || !*p || !text || !*text) return;
    FILE *f = fopen(p, "w");
    if (!f) return;
    fwrite(text, 1, strlen(text), f);
    fflush(f);
    fclose(f);
}

int remote_ask(const char *prompt, int n_predict, char *out, size_t cap, long timeout_ms)
{
    if (g_cur < 0) return 0;
    prov_t *p = &g_p[g_cur];
    out[0] = 0;
    const char *cb = curl_path();
    if (strchr(cb, '/') && access(cb, X_OK) != 0) { logline("remote: 没有 curl"); return 0; }
    /* key 可选：本地/自建 OpenAI 兼容端点（llama-server、ollama、vLLM 无鉴权）根本没有 key，
       以前这里直接 return 0，等于把"本机没有云 key 就只能用本地引擎"钉死。现在缺 key 就当匿名请求发。 */
    char key[512];
    int have_key = get_key(p, key, sizeof(key)) == 0;
    if (!have_key) logline("remote: %s 无 key 文件，按匿名请求发送", p->name);

    char ep[512], pe[3000], cmd[2000], hdr[900];
    char *body = NULL, *ctxesc = NULL;
    static char resp[262144];          /* remote_ask 只被主循环串行调用；放栈上 256KB 不保险 */
    resp[0] = 0;
    g_reason[0] = 0;
    int anth = !strcmp(p->kind, "anthropic");
    snprintf(ep, sizeof(ep), "%s%s", p->base, anth ? "/messages" : "/chat/completions");
    /* 推理型第三方模型（DeepSeek flash、reasoner 等）会先消耗 reasoning tokens；
     * UI 的本地默认 96 给思考都不够，正文必然 0 字节。远端默认至少 1024，
     * 仍允许 AGO_REMOTE_MAX_TOKENS 覆盖，且不比调用方要求更小。 */
    int mtok = n_predict > 0 ? n_predict : 96;
    const char *mt_env = getenv("AGO_REMOTE_MAX_TOKENS");
    if (mt_env && *mt_env) {
        int v = atoi(mt_env);
        if (v > 0) mtok = v;
    } else if (mtok < 1024) {
        mtok = 1024;
    }
    if (mtok != n_predict) logline("remote: max_tokens %d -> %d（给推理留空间）", n_predict, mtok);
    jesc(prompt, pe, sizeof(pe));
    /* 1M 上下文不再截成 3000 字节：g_ctx 由 PID1 维护，这里按实际长度转义。 */
    const char *ctx = g_ctx ? g_ctx : "";
    size_t cclen = strlen(ctx);
    if (cclen) {
        ctxesc = malloc(cclen * 2 + 8);
        if (!ctxesc) { logline("remote: 上下文内存不足"); return 0; }
        jesc(ctx, ctxesc, cclen * 2 + 8);
    }
    size_t bcap = strlen(p->model) + strlen(pe) + (ctxesc ? strlen(ctxesc) : 0) + 4096;
    body = malloc(bcap);
    if (!body) { free(ctxesc); logline("remote: 请求体内存不足"); return 0; }
    if (anth) {
        if (ctxesc && *ctxesc)
            snprintf(body, bcap,
                     "{\"model\":\"%s\",\"max_tokens\":%d,\"stream\":true,\"messages\":["
                     "{\"role\":\"user\",\"content\":\"%s\\n【当前问题】\\n%s\"}]}",
                     p->model, mtok, ctxesc, pe);
        else
            snprintf(body, bcap,
                     "{\"model\":\"%s\",\"max_tokens\":%d,\"stream\":true,\"messages\":[{\"role\":\"user\",\"content\":\"%s\"}]}",
                     p->model, mtok, pe);
        if (have_key) snprintf(hdr, sizeof(hdr), "-H 'x-api-key: %s' -H 'anthropic-version: 2023-06-01' -H 'content-type: application/json'", key);
        else          snprintf(hdr, sizeof(hdr), "-H 'anthropic-version: 2023-06-01' -H 'content-type: application/json'");
    } else {
        if (ctxesc && *ctxesc)
            snprintf(body, bcap,
                     "{\"model\":\"%s\",\"max_tokens\":%d,\"stream\":true,\"messages\":["
                     "{\"role\":\"system\",\"content\":\"你是 AgentOS 的内置助手，回答必须简短、口语化，不要 markdown。\"},"
                     "{\"role\":\"user\",\"content\":\"%s\\n【当前问题】\\n%s\"}]}",
                     p->model, mtok, ctxesc, pe);
        else
            snprintf(body, bcap,
                     "{\"model\":\"%s\",\"max_tokens\":%d,\"stream\":true,\"messages\":["
                     "{\"role\":\"system\",\"content\":\"你是 AgentOS 的内置助手，回答必须简短、口语化，不要 markdown。\"},"
                     "{\"role\":\"user\",\"content\":\"%s\"}]}", p->model, mtok, pe);
        if (have_key) snprintf(hdr, sizeof(hdr), "-H 'authorization: Bearer %s' -H 'content-type: application/json'", key);
        else          snprintf(hdr, sizeof(hdr), "-H 'content-type: application/json'");
    }
    /* 几 MB 的请求体不能再拼进 shell 命令行（ARG_MAX 会截断），
     * 先落 /tmp，curl 用 --data-binary @file 读取。 */
    char bpath[160];
    snprintf(bpath, sizeof(bpath), "/tmp/.rem.body.%ld", (long)getpid());
    FILE *bf = fopen(bpath, "w");
    if (!bf) {
        logline("remote: 请求体临时文件打不开 %s", bpath);
        free(body); free(ctxesc);
        return 0;
    }
    fwrite(body, 1, strlen(body), bf);
    fclose(bf);
    free(body);
    body = NULL;
    free(ctxesc);
    ctxesc = NULL;
    long secs = timeout_ms / 1000;
    if (secs < 10) secs = 10;
    snprintf(cmd, sizeof(cmd), "%s -sS -N --connect-timeout 15 --max-time %ld %s --data-binary @%s '%s' 2>/tmp/.rem.err",
             cb, secs, hdr, bpath, ep);
    FILE *pf = popen(cmd, "r");
    if (!pf) { unlink(bpath); logline("remote: popen 失败"); return 0; }
    size_t used = 0;
    char line[2048];
    int hits_total = 0;
    int think_total = 0;
    int reason_dirty = 0;
    int answer_dirty = 0;
    uint64_t last_live = 0, last_answer_live = 0;
    while (fgets(line, sizeof(line), pf) && used < sizeof(resp) - 2048) {
        if (strncmp(line, "data:", 5) == 0 || strstr(line, "\"delta\"") || strstr(line, "content_block_delta")) {
            int hits = 0; size_t before = strlen(resp);
            sse_collect(line, resp, sizeof(resp), &hits);
            used = strlen(resp);
            hits_total += hits;
            size_t abefore = before;
            if (strlen(resp) != abefore) {
                answer_dirty = 1;
                uint64_t now = ETICK();
                if (now - last_answer_live >= 100) {
                    live_answer_write(resp);
                    last_answer_live = now;
                }
            }
            size_t rbefore = strlen(g_reason);
            { int th = 0; sse_collect_think(line, g_reason, sizeof(g_reason), &th); think_total += th; }
            if (strlen(g_reason) != rbefore) {
                reason_dirty = 1;
                uint64_t now = ETICK();
                if (now - last_live >= 100) {
                    live_think_write(g_reason);
                    last_live = now;
                }
            }
            (void)before;
        } else if (strstr(line, "\"error\"")) {
            snprintf(resp, sizeof(resp), "%s", line);      /* 错误原话留证 */
        }
        if (strstr(line, "[DONE]") || strstr(line, "message_stop")) break;
    }
    if (reason_dirty) live_think_write(g_reason);
    if (answer_dirty) live_answer_write(resp);
    int rc = pclose(pf);
    unlink(bpath);
    char em[200] = "";
    FILE *ef = fopen("/tmp/.rem.err", "r");
    if (ef) { if (!fgets(em, sizeof(em), ef)) em[0] = 0; fclose(ef); }
    em[strcspn(em, "\r\n")] = 0;
    logline("remote: %s/%s rc=%d chunks=%d think_chunks=%d bytes=%zu think_bytes=%zu%s%s",
            p->name, p->model, rc, hits_total, think_total, strlen(resp), strlen(g_reason),
            em[0] ? " err=" : "", em);
    if (!resp[0]) return 0;
    snprintf(out, cap, "%s", resp);
    return (int)strlen(resp);
}
