/* cdp.c — 用 Chromium 的 --remote-debugging-port 控制浏览器
 *
 * 只用 HTTP 部分（/json/list、/json/new、/json/close）：不用引 WebSocket 客户端库，
 * 也能"打开页面、列出标签、关掉标签"，这是最常用的三件事。
 * 深入的 DOM/截图/输入（Page.captureScreenshot、Input.dispatchKeyEvent）需要 WS，
 * 留给后续（账本里已记为未完成项，不假装已经能做）。
 */
#include "agentos.h"
#include "cdp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include "ws.h"

static int g_port = 9222;
static const char *g_host = "127.0.0.1";   /* AGO_CDP_HOST：允许连别的机器上的浏览器（QEMU 里宿主机就是 10.0.2.2） */

int cdp_set_port(int port) { if (port > 0 && port < 65536) g_port = port; return 0; }
int cdp_set_host(const char *h) { if (h && *h) g_host = h; return 0; }

/* 最小 HTTP 客户端：支持 GET / PUT，读回 body */
static int req(const char *method, const char *path, char *body, size_t cap)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)g_port) };
    if (inet_pton(AF_INET, g_host, &a.sin_addr) != 1) a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { close(fd); return -1; }
    char rq[800];
    snprintf(rq, sizeof(rq), "%s %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\nContent-Length: 0\r\n\r\n",
             method, path, g_host, g_port);
    if (write(fd, rq, strlen(rq)) != (ssize_t)strlen(rq)) { close(fd); return -1; }
    /* 读响应：**不能死等到 8s 上限**。第三十三轮实测每条 /cdp 命令 8s，
     * 根因就在这里 —— 对端（CEF/中继）不关连接，read 永远不返回 0，循环跑满 8000ms。
     * 正确做法：按 Content-Length 收满就停；没有该头时，250ms 没新数据就认为 body 结束。 */
    char raw[16384]; int used = 0, hdr_off = -1;
    long cl = -1;
    struct pollfd p = { .fd = fd, .events = POLLIN };
    long spent = 0;
    while (spent < 8000) {
        int pr = poll(&p, 1, 50); spent += 50;
        if (pr <= 0) {
            /* 头已拿到、且没有 Content-Length：连续 250ms 无数据即视为读完 */
            if (hdr_off >= 0 && cl < 0 && spent % 250 == 0) break;
            continue;
        }
        ssize_t n = read(fd, raw + used, sizeof(raw) - used - 1);
        if (n <= 0) break;
        used += (int)n;
        if (hdr_off < 0) {
            char *b = strstr(raw, "\r\n\r\n");
            if (b) {
                hdr_off = (int)(b - raw) + 4;
                const char *q = strstr(raw, "Content-Length:");
                if (q && (q - raw) < hdr_off) cl = atol(q + 15);
            }
        }
        if (hdr_off >= 0 && cl >= 0 && used - hdr_off >= cl) break;   /* 收满即停 */
        if (used > (int)sizeof(raw) - 2) break;
    }
    close(fd);
    raw[used] = 0;
    /* 别写死 HTTP/1.1：python/其它调试端口有的是 HTTP/1.0，sscanf 匹配失败会静默返回 0 */
    int code = 0;
    { const char *hp = strstr(raw, "HTTP/");
      if (hp) { const char *sp = strchr(hp, ' ');
        if (sp) code = atoi(sp + 1); } }
    char *b = strstr(raw, "\r\n\r\n");
    if (b) { b += 4; snprintf(body, cap, "%s", b); }
    else body[0] = 0;
    return code;
}

int cdp_alive(void)
{
    char b[256];
    int code = req("GET", "/json/version", b, sizeof(b));
    if (code == 200) logline("cdp: 浏览器在线 %s", b[0] ? b : "");
    return code == 200;
}

int cdp_targets(char *out, size_t cap)
{
    int code = req("GET", "/json/list", out, cap);
    logline("cdp: /json/list http=%d", code);
    return code == 200 ? 0 : -1;
}

int cdp_open(const char *url, char *out, size_t cap)
{
    char path[700];
    snprintf(path, sizeof(path), "/json/new?%s", url);
    int code = req("PUT", path, out, cap);
    logline("cdp: 打开 %s http=%d", url, code);
    return code == 200 ? 0 : -1;
}

int cdp_close(const char *id)
{
    char path[300], body[256];
    snprintf(path, sizeof(path), "/json/close/%s", id);
    int code = req("GET", path, body, sizeof(body));
    logline("cdp: 关闭 %s http=%d", id, code);
    return code == 200 ? 0 : -1;
}

/* ---------------- WebSocket 路径（截图/DOM/输入注入的地基） ----------------
 * CDP 的 HTTP 端点只能开/关标签，真正干活的方法（Runtime.evaluate、Page.captureScreenshot、
 * Input.dispatchKeyEvent）都在每个标签页自己的 WebSocket 上。
 * 这里把"从 /json/list 里拿 webSocketDebuggerUrl → 连上去 → 发一条 → 收一条"整理成一个函数，
 * /cdp eval 就是它的第一个用户（后续截图/输入复用同一套连接逻辑）。 */

/* 从 "ws://host:port/devtools/page/XXX" 里拆出 host/port/path */
static int parse_ws_url(const char *u, char *host, size_t hcap, int *port, char *path, size_t pcap)
{
    const char *p = strstr(u, "ws://");
    if (!p) return -1;
    p += 5;
    const char *slash = strchr(p, '/');
    if (!slash) return -1;
    const char *colon = memchr(p, ':', (size_t)(slash - p));
    size_t hl = colon ? (size_t)(colon - p) : (size_t)(slash - p);
    if (hl == 0 || hl + 1 > hcap) return -1;
    memcpy(host, p, hl); host[hl] = 0;
    *port = colon ? atoi(colon + 1) : 80;
    snprintf(path, pcap, "%s", slash);
    return 0;
}

int cdp_page_ws(char *host, size_t hcap, int *port, char *path, size_t pcap)
{
    static char body[16384];
    if (req("GET", "/json/list", body, sizeof(body)) != 200) return -1;
    const char *w = strstr(body, "\"webSocketDebuggerUrl\"");
    if (!w) { logline("cdp: /json/list 里没有 webSocketDebuggerUrl（浏览器没开标签？）"); return -1; }
    /* w 指向 key 的引号；依次跳过 "key" 的收尾引号、冒号、空白，最后是值的左引号。
       第三十轮踩过：这里少跳一步，取出来的就是空串，日志只有"解析 ws url 失败：: "。 */
    w += strlen("\"webSocketDebuggerUrl\"");   /* 越过整个 "webSocketDebuggerUrl" */
    while (*w == ' ' || *w == ':') w++;
    if (*w != '"') { logline("cdp: ws url 格式不认识：%.40s", w); return -1; }
    w++;
    const char *e = strchr(w, '"');
    if (!e) return -1;
    char url[512];
    snprintf(url, sizeof(url), "%.*s", (int)(e - w), w);
    if (parse_ws_url(url, host, hcap, port, path, pcap) != 0) {
        logline("cdp: 解析 ws url 失败：%s", url);
        return -1;
    }
    /* 远程浏览器（AGO_CDP_HOST）场景：/json/list 里的 webSocketDebuggerUrl 写的是浏览器
     * 自己的 127.0.0.1，从 guest 连过去只会打到 guest 自己。所以用 g_host 覆盖 WS 主机，
     * 端口沿用 URL 里的（远程浏览器与 HTTP 端点同端口）。 */
    if (g_host[0] && strcmp(g_host, "127.0.0.1")) snprintf(host, hcap, "%s", g_host);
    /* Host 头不带端口时，CEF 生成的 webSocketDebuggerUrl 也就不带端口（实测拿到 ws://10.0.2.2/devtools/...，
       解析出 80）。远程/中继场景下 HTTP 与 WS 同端口，这里统一以实际用的 g_port 兜底。 */
    if (g_port > 0 && g_port != 9222) *port = g_port;
    logline("cdp: 标签页 ws=%s:%d%s", host, *port, path);
    return 0;
}

/* 判断一行 JSON 的顶层 id 是不是 want。
 * 不能写 strstr(line,"\"id\":1")：对端（python json.dumps）会输出 "id": 1 带空格，
 * 第三十轮就因此把正牌回复当成事件帧丢掉、最后报超时。 */
static int json_id_is(const char *js, int want)
{
    const char *p = js;
    while ((p = strstr(p, "\"id\"")) != NULL) {
        p += 4;
        while (*p == ' ' || *p == ':') p++;
        if (*p < '0' || *p > '9') continue;
        int v = 0;
        while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0');
        if (v == want) return 1;
    }
    return 0;
}

/* JSON 字符串转义（只处理会把 JSON 弄坏的那几个字符） */
static void jesc2(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 8 < cap; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (c == '\r' || c == '\t') { out[o++] = ' '; }
        else if (c < 0x20) continue;
        else out[o++] = (char)c;
    }
    out[o] = 0;
}

/* 通用：连标签页 WS → 发一条 → 等 id=1 的回复。
 * 截图/输入注入/eval 都走它，区别只在 message 和后续解析。 */
/* 一次连接里连发 n 条消息，第 i 条等 id=i+1 的回复（CDP 的 id 是调用方给的，
 * 这里用 1..n 顺排）。输入注入（按下/抬起、点下/抬起）本质是两条命令，必须共用
 * 同一个 WS —— 分两次连接会被浏览器当成两个会话，按钮状态就断了。 */
static int cdp_ws_seq(const char *const *msgs, int n, char *out, size_t cap)
{
    char host[64] = "", path[512] = "";
    int port = 0;
    if (cdp_page_ws(host, sizeof(host), &port, path, sizeof(path)) != 0) {
        snprintf(out, cap, "AI> 拿不到标签页 WebSocket（/json/list 失败）");
        return -1;
    }
    char err[200] = "";
    int fd = ws_connect(host, port, path, err, sizeof(err));
    if (fd < 0) { logline("cdp: ws 连不上 %s", err); snprintf(out, cap, "AI> WebSocket 连不上（%s）", err); return -1; }
    int rc = -1;
    for (int i = 0; i < n; i++) {
        if (ws_send_text(fd, msgs[i]) != 0) { snprintf(out, cap, "AI> 第 %d 条发送失败", i + 1); goto done; }
        char line[65536];
        long spent = 0;
        int got = 0;
        while (spent < 30000) {
            int r = ws_recv_text(fd, line, sizeof(line), 2000);
            spent += 2000;
            if (r > 0) {
                if (json_id_is(line, i + 1)) { snprintf(out, cap, "%s", line); got = 1; break; }
                logline("cdp: 忽略事件帧 %.80s", line);
            } else if (r == -2) { logline("cdp: 对端 close 帧"); break; }
        }
        if (!got) {
            /* 输入类命令（Input.*）的回包只有 {"id":n,"result":{}}，丢了也不致命；
             * 但没收到就说明链路有问题，照样报出来 */
            snprintf(out, cap, "AI> 第 %d 条 30s 内没等到 id=%d 的回复", i + 1, i + 1);
            goto done;
        }
    }
    rc = 0;
done:
    ws_close(fd);
    return rc;
}

static int cdp_ws_call(const char *message, char *out, size_t cap)
{
    const char *one[1] = { message };
    return cdp_ws_seq(one, 1, out, cap);
}

/* ---- 输入注入：文本 / 单键 / 鼠标点击 ---- */

int cdp_type(const char *text, char *out, size_t cap)
{
    static char m[8192];
    char esc[4096];
    jesc2(text, esc, sizeof(esc));
    snprintf(m, sizeof(m),
             "{\"id\": 1, \"method\": \"Input.insertText\", \"params\": {\"text\": \"%s\"}}", esc);
    int rc = cdp_ws_seq((const char *const[]){ m }, 1, out, cap);
    if (rc == 0) snprintf(out, cap, "AI> 已输入 %zu 字节文本", strlen(text));
    return rc;
}

struct keyent { const char *name; const char *key; int vk; int code; };
static const struct keyent KEYS[] = {
    { "enter",     "Enter",     13, 13 }, { "return",  "Enter",  13, 13 },
    { "tab",       "Tab",        9,  9 }, { "escape",  "Escape", 27, 27 },
    { "esc",       "Escape",    27, 27 }, { "backspace","Backspace", 8, 8 },
    { "space",     " ",         32, 32 }, { "delete",  "Delete", 46, 46 },
    { "up",        "ArrowUp",   38, 38 }, { "down",    "ArrowDown", 40, 40 },
    { "left",      "ArrowLeft", 37, 37 }, { "right",   "ArrowRight", 39, 39 },
};

int cdp_key(const char *name, char *out, size_t cap)
{
    const struct keyent *k = NULL;
    for (size_t i = 0; i < sizeof(KEYS) / sizeof(KEYS[0]); i++)
        if (!strcasecmp(KEYS[i].name, name)) { k = &KEYS[i]; break; }
    if (!k) { snprintf(out, cap, "AI> 不认识的键：%s（支持 enter/tab/esc/backspace/space/delete/up/down/left/right）", name); return -1; }
    static char down[512], up[512];
    snprintf(down, sizeof(down),
             "{\"id\": 1, \"method\": \"Input.dispatchKeyEvent\", \"params\": {\"type\": \"keyDown\", \"key\": \"%s\", \"windowsVirtualKeyCode\": %d, \"nativeVirtualKeyCode\": %d}}",
             k->key, k->vk, k->code);
    snprintf(up, sizeof(up),
             "{\"id\": 2, \"method\": \"Input.dispatchKeyEvent\", \"params\": {\"type\": \"keyUp\", \"key\": \"%s\", \"windowsVirtualKeyCode\": %d, \"nativeVirtualKeyCode\": %d}}",
             k->key, k->vk, k->code);
    int rc = cdp_ws_seq((const char *const[]){ down, up }, 2, out, cap);
    if (rc == 0) snprintf(out, cap, "AI> 按键 %s 已发送（按下+抬起）", k->name);
    return rc;
}

int cdp_click(int x, int y, char *out, size_t cap)
{
    static char a[512], b[512];
    snprintf(a, sizeof(a),
             "{\"id\": 1, \"method\": \"Input.dispatchMouseEvent\", \"params\": {\"type\": \"mousePressed\", \"x\": %d, \"y\": %d, \"button\": \"left\", \"clickCount\": 1}}", x, y);
    snprintf(b, sizeof(b),
             "{\"id\": 2, \"method\": \"Input.dispatchMouseEvent\", \"params\": {\"type\": \"mouseReleased\", \"x\": %d, \"y\": %d, \"button\": \"left\", \"clickCount\": 1}}", x, y);
    int rc = cdp_ws_seq((const char *const[]){ a, b }, 2, out, cap);
    if (rc == 0) snprintf(out, cap, "AI> 已点击 (%d,%d)", x, y);
    return rc;
}

int cdp_eval(const char *expr, char *out, size_t cap)
{
    char expr_esc[1200], msg[1600];
    jesc2(expr, expr_esc, sizeof(expr_esc));
    snprintf(msg, sizeof(msg),
             "{\"id\":1,\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"%s\",\"returnByValue\":true,\"awaitPromise\":true}}",
             expr_esc);
    int rc = cdp_ws_call(msg, out, cap);
    if (rc == 0) logline("cdp: Runtime.evaluate → %d 字节", (int)strlen(out));
    return rc;
}

/* ---------------- 截图 ---------------- */
/* base64 解码（只处理 CDP 返回的连续 base64，不认空白外的花样） */
static int b64v(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static long b64dec(const char *in, unsigned char *out, size_t cap)
{
    size_t o = 0;
    int acc = 0, bits = 0;
    for (const char *p = in; *p && o < cap; p++) {
        if (*p == '=' ) break;
        int v = b64v(*p);
        if (v < 0) continue;              /* 跳过换行/空白 */
        acc = (acc << 6) | v; bits += 6;
        if (bits >= 8) { bits -= 8; out[o++] = (unsigned char)((acc >> bits) & 0xff); }
    }
    return (long)o;
}

/* /cdp shot：Page.captureScreenshot → 把 base64 解成 PNG 落盘，并读 IHDR 报尺寸。
 * 落盘位置：/var/agent 可写就写那儿（数据分区），否则 /tmp。 */
int cdp_shot(char *out, size_t cap)
{
    char js[65536];
    int rc = cdp_ws_call("{\"id\":1,\"method\":\"Page.captureScreenshot\",\"params\":{\"format\":\"png\"}}", js, sizeof(js));
    if (rc != 0) { snprintf(out, cap, "%s", js); return -1; }
    const char *d = strstr(js, "\"data\"");
    if (!d) { logline("cdp: 截图回复里没有 data 字段：%.120s", js); snprintf(out, cap, "AI> 回复里没有 data（浏览器可能没开 Page 域）"); return -1; }
    while (*d && *d != ':') d++;
    while (*d && *d != '"') d++;
    if (!*d) { snprintf(out, cap, "AI> data 字段格式不认识"); return -1; }
    d++;
    static unsigned char png[16 * 1024 * 1024];
    long n = b64dec(d, png, sizeof(png));
    if (n <= 0) { snprintf(out, cap, "AI> 截图数据解码失败"); return -1; }
    const char *dir = access("/var/agent", W_OK) == 0 ? "/var/agent" : "/tmp";
    char path[300];
    snprintf(path, sizeof(path), "%s/cdp-shot.png", dir);
    FILE *f = fopen(path, "wb");
    if (!f) { snprintf(out, cap, "AI> 写 %s 失败", path); return -1; }
    fwrite(png, 1, (size_t)n, f);
    fclose(f);
    int w = 0, h = 0;
    if (n > 24 && png[0] == 0x89 && png[1] == 'P') {
        w = (int)((unsigned)png[16] << 24 | (unsigned)png[17] << 16 | (unsigned)png[18] << 8 | png[19]);
        h = (int)((unsigned)png[20] << 24 | (unsigned)png[21] << 16 | (unsigned)png[22] << 8 | png[23]);
    }
    logline("cdp: 截图 %ld 字节 %dx%d → %s", n, w, h, path);
    snprintf(out, cap, "AI> 截图已存 %s（%ld 字节，%dx%d）", path, n, w, h);
    return 0;
}

/* ---- 批量动作：一条命令里跑一串动作，只握一次手 ----
 * 语法 `/cdp do click:200,120;type:hello;key:enter;eval:document.title`
 * 每条动作编译成 1~2 条 CDP 消息（按下=1、点=2），id 顺排，一次性在同一 WS 上发出。
 * 这么做不是为了好看：真浏览器里 click 的按下/抬起如果跨会话，元素状态会断；
 * 而每条命令都重连一次（第三十四轮之前甚至慢到 8s/条），在 40ms 级延迟下也纯属浪费。
 * 注意：AGO_CMD 会把 ',' 和 '|' 换成空格，所以坐标写成 "click:200 120" 也能解析。 */
int cdp_batch(const char *script, char *out, size_t cap)
{
    static char m[20][640];
    const char *msgs[20];
    int n = 0, acts = 0;
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", script);

    char *save = NULL;
    for (char *a = strtok_r(buf, ";", &save); a && n + 2 <= 20; a = strtok_r(NULL, ";", &save)) {
        while (*a == ' ') a++;
        if (!a[0]) continue;
        if (!strncmp(a, "type:", 5)) {
            char esc[420];
            jesc2(a + 5, esc, sizeof(esc));
            snprintf(m[n], sizeof(m[n]),
                     "{\"id\": %d, \"method\": \"Input.insertText\", \"params\": {\"text\": \"%s\"}}", n + 1, esc);
            msgs[n] = m[n]; n++; acts++;
        } else if (!strncmp(a, "key:", 4)) {
            const char *name = a + 4;
            const struct keyent *k = NULL;
            for (size_t i = 0; i < sizeof(KEYS) / sizeof(KEYS[0]); i++)
                if (!strcasecmp(KEYS[i].name, name)) { k = &KEYS[i]; break; }
            if (!k) { snprintf(out, cap, "AI> 批量里不认识的键：%s", name); return -1; }
            snprintf(m[n], sizeof(m[n]),
                     "{\"id\": %d, \"method\": \"Input.dispatchKeyEvent\", \"params\": {\"type\": \"keyDown\", \"key\": \"%s\", \"windowsVirtualKeyCode\": %d, \"nativeVirtualKeyCode\": %d}}",
                     n + 1, k->key, k->vk, k->code);
            msgs[n] = m[n]; n++;
            snprintf(m[n], sizeof(m[n]),
                     "{\"id\": %d, \"method\": \"Input.dispatchKeyEvent\", \"params\": {\"type\": \"keyUp\", \"key\": \"%s\", \"windowsVirtualKeyCode\": %d, \"nativeVirtualKeyCode\": %d}}",
                     n + 1, k->key, k->vk, k->code);
            msgs[n] = m[n]; n++; acts++;
        } else if (!strncmp(a, "click:", 6)) {
            int x = -1, y = -1;
            sscanf(a + 6, " %d %d", &x, &y);
            if (x < 0 || y < 0) { snprintf(out, cap, "AI> 批量里 click 坐标不合法：%s", a + 6); return -1; }
            snprintf(m[n], sizeof(m[n]),
                     "{\"id\": %d, \"method\": \"Input.dispatchMouseEvent\", \"params\": {\"type\": \"mousePressed\", \"x\": %d, \"y\": %d, \"button\": \"left\", \"clickCount\": 1}}", n + 1, x, y);
            msgs[n] = m[n]; n++;
            snprintf(m[n], sizeof(m[n]),
                     "{\"id\": %d, \"method\": \"Input.dispatchMouseEvent\", \"params\": {\"type\": \"mouseReleased\", \"x\": %d, \"y\": %d, \"button\": \"left\", \"clickCount\": 1}}", n + 1, x, y);
            msgs[n] = m[n]; n++; acts++;
        } else if (!strncmp(a, "eval:", 5)) {
            char esc[460];
            jesc2(a + 5, esc, sizeof(esc));
            snprintf(m[n], sizeof(m[n]),
                     "{\"id\": %d, \"method\": \"Runtime.evaluate\", \"params\": {\"expression\": \"%s\", \"returnByValue\": true, \"awaitPromise\": true}}", n + 1, esc);
            msgs[n] = m[n]; n++; acts++;
        } else {
            snprintf(out, cap, "AI> 批量里不认识的动作：%.40s（支持 type:/key:/click:/eval:）", a);
            return -1;
        }
    }
    if (n == 0) { snprintf(out, cap, "AI> 用法：/cdp do click:100 200;type:hello;key:enter;eval:document.title"); return -1; }

    /* 最后的回复先放独立缓冲：直接往 out 里拼会自己引用自己 */
    char last[1024];
    int rc = cdp_ws_seq(msgs, n, last, sizeof(last));
    if (rc != 0) { snprintf(out, cap, "%s", last); return rc; }
    snprintf(out, cap, "AI> 批量完成：%d 个动作 / %d 条消息（同一连接）\n%s", acts, n, last);
    return 0;
}
