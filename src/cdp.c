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
/* 会话原语：开一次 WS、发一条、等它自己的 id 回复。
 * cdp_ws_seq（固定序列）和 cdp_batch（带等待/轮询的脚本）都建在这两个函数上。 */
static int cdp_send_wait(int fd, const char *msg, int id, char *out, size_t cap);

/* 记住最近一次 size: 设定的视口。CDP 的 Emulation 覆盖是"会话级"的（实测：新连接又回到 800x521），
 * 所以每次新建连接时把记住的视口重新下发一遍，界面上就表现为"设一次，后面的截图都按这个尺寸"。 */
static int g_dev_w, g_dev_h;

static int cdp_open_ws(char *err, size_t errcap)
{
    char host[64] = "", path[512] = "";
    int port = 0;
    if (cdp_page_ws(host, sizeof(host), &port, path, sizeof(path)) != 0) {
        snprintf(err, errcap, "拿不到标签页 WebSocket（/json/list 失败）");
        return -1;
    }
    int fd = ws_connect(host, port, path, err, errcap);
    if (fd < 0) { logline("cdp: ws 连不上 %s", err); return -1; }
    if (g_dev_w > 0 && g_dev_h > 0) {
        char m[320], r[320];
        snprintf(m, sizeof(m), "{\"id\": 0, \"method\": \"Emulation.setDeviceMetricsOverride\", \"params\": {\"width\": %d, \"height\": %d, \"deviceScaleFactor\": 1, \"mobile\": false}}", g_dev_w, g_dev_h);
        if (cdp_send_wait(fd, m, 0, r, sizeof(r)) != 0) logline("cdp: 视口回放失败 %.80s", r);
    }
    return fd;
}

static int cdp_send_wait(int fd, const char *msg, int id, char *out, size_t cap)
{
    if (ws_send_text(fd, msg) != 0) { snprintf(out, cap, "AI> 发送失败"); return -1; }
    long spent = 0;
    /* 直接把回包收进调用方的缓冲区 —— 之前这里写死了 64KB 的栈缓冲，
     * 截图 base64 一旦超过就被 ws_recv_text 判"帧太大"丢掉，大缓冲通道形同虚设。 */
    while (spent < 30000) {
        int r = ws_recv_text(fd, out, cap, 2000);
        spent += 2000;
        if (r > 0) {
            if (json_id_is(out, id)) return 0;
            logline("cdp: 忽略事件帧 %.80s", out);
            out[0] = 0;
        } else if (r == -2) { logline("cdp: 对端 close 帧"); break; }
    }
    snprintf(out, cap, "AI> 30s 内没等到 id=%d 的回复", id);
    return -1;
}

/* 等一条 CDP 事件（不带 id 的帧）。用于 nav 之后精确知道"文档 load 完了"，
 * 比轮询 readyState 更省消息、也不用猜间隔。事件帧都很小，用 4KB 缓冲足够。 */
static int cdp_wait_event(int fd, const char *method, int ms, int *frames, char *err, size_t errcap)
{
    char line[4096];
    long spent = 0;
    *frames = 0;
    char pat[96];
    snprintf(pat, sizeof(pat), "\"method\":\"%s\"", method);
    while (spent < ms) {
        int r = ws_recv_text(fd, line, sizeof(line), 200);
        spent += 200;
        if (r == -2) { snprintf(err, errcap, "浏览器关了连接"); return -1; }
        if (r <= 0) continue;
        (*frames)++;
        if (strstr(line, pat)) return 0;
    }
    snprintf(err, errcap, "%d ms 内没等到 %s", ms, method);
    return -1;
}

static int cdp_ws_seq(const char *const *msgs, int n, char *out, size_t cap)
{
    char err[200] = "";
    int fd = cdp_open_ws(err, sizeof(err));
    if (fd < 0) { snprintf(out, cap, "AI> WebSocket 连不上（%s）", err); return -1; }
    int rc = -1;
    for (int i = 0; i < n; i++) {
        if (cdp_send_wait(fd, msgs[i], i + 1, out, cap) != 0) { goto done; }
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

/* 截图落盘位置与 IHDR 解析（流式版共用） */
static const char *cdp_shot_path(void)
{
    static char p[300];
    const char *dir = access("/var/agent", W_OK) == 0 ? "/var/agent" : "/tmp";
    snprintf(p, sizeof(p), "%s/cdp-shot.png", dir);
    return p;
}
static void png_size(const unsigned char *b, long n, int *w, int *h)
{
    *w = *h = 0;
    if (n >= 24 && b[0] == 0x89 && b[1] == 'P') {
        *w = (int)((unsigned)b[16] << 24 | (unsigned)b[17] << 16 | (unsigned)b[18] << 8 | b[19]);
        *h = (int)((unsigned)b[20] << 24 | (unsigned)b[21] << 16 | (unsigned)b[22] << 8 | b[23]);
    }
}

/* ---- 截图：流式落盘，内存不随图大小涨 ----
 * 早先的版本整条 base64 进内存再解码，于是被 64KB（后来 10MB）的缓冲卡死；4K 噪声图
 * 的 base64 就有二十几 MB。现在用 ws_recv_stream 分块喂进来，边扫 "data":" 边解码写文件，
 * 只保留前 24 字节（PNG 的 IHDR）用于报尺寸。 */
struct shot_st {
    FILE *f;
    int phase;            /* 0=找 "data":"  1=base64 中  2=结束  3=出错 */
    int frame_state;      /* 0=还没确定这帧是不是我们的回包 1=是 2=不是（整帧跳过） */
    char pre[160]; int pn;  /* 帧首若干字符，用来分辨 "id"（回包）与 "method"（事件） */
    char win[16]; int wn;   /* 滑动窗口：跨块匹配 "data":" 用 */
    char head[600]; size_t hn;   /* 出错时能报一句人话 */
    unsigned acc; int bits; long bytes; int pad; int ih_n; unsigned char ihdr[24];
};

/* 把一段字符喂进"找 data 并解码"的状态机 */
static void shot_feed(struct shot_st *s, const char *d, size_t n)
{
    for (size_t i = 0; i < n && s->phase == 1; i++) {
        char c = d[i];
        if (c == '"') { s->phase = 2; return; }
        int v = b64v(c);
        if (v < 0) { if (c == '=') s->pad++; continue; }
        s->acc = (s->acc << 6) | (unsigned)v;
        s->bits += 6;
        if (s->bits >= 8) {
            s->bits -= 8;
            unsigned char b = (unsigned char)((s->acc >> s->bits) & 0xff);
            if (fwrite(&b, 1, 1, s->f) != 1) { s->phase = 3; return; }
            if (s->ih_n < 24) s->ihdr[s->ih_n++] = b;
            s->bytes++;
        }
    }
}

static int shot_cb(void *ud, const char *d, size_t n, int new_frame)
{
    struct shot_st *s = ud;
    if (new_frame) { s->frame_state = 0; s->pn = 0; s->wn = 0; s->hn = 0; }

    if (s->frame_state == 0) {
        /* 一条连接上可能先来一堆 Page 事件（frameStoppedLoading…），只认带 "id" 的回包。
         * 帧首 160 字符足够分辨：事件是 {"method":…}，回包是 {"id":…}。 */
        for (size_t i = 0; i < n && s->pn < (int)sizeof(s->pre) - 1 && s->frame_state == 0; i++) {
            s->pre[s->pn++] = d[i];
            s->pre[s->pn] = 0;
            if (strstr(s->pre, "\"method\":")) { s->frame_state = 2; break; }
            if (strstr(s->pre, "\"id\":")) { s->frame_state = 1; s->wn = 0; s->hn = 0; }
        }
        if (s->frame_state == 2) return 1;              /* 事件帧，整帧跳过 */
        if (s->frame_state == 0) return 0;              /* 还没看够前缀，等下一块 */
        /* 认定是我们的回包：把这一块从头再过一遍找 "data":" */
    }

    if (s->phase == 1) { shot_feed(s, d, n); return 0; }   /* 已经在 base64 里：接着解 */
    if (s->phase == 0) {
        for (size_t i = 0; i < n && s->phase == 0; i++) {
            char c = d[i];
            if (s->hn < sizeof(s->head) - 1) s->head[s->hn++] = c;
            if (s->wn < (int)sizeof(s->win) - 1) s->win[s->wn++] = c;
            else { memmove(s->win, s->win + 1, sizeof(s->win) - 2); s->win[s->wn - 1] = c; }
            s->win[s->wn] = 0;
            static const char want[] = "\"data\":\"";
            if (s->wn >= (int)strlen(want) && !strcmp(s->win + s->wn - (int)strlen(want), want)) {
                s->phase = 1;
                /* 本块里 data 之后的部分直接解码 */
                if (i + 1 < n) shot_feed(s, d + i + 1, n - i - 1);
                return 0;
            }
        }
    }
    return 0;
}

/* 在已连好的 fd 上发一条截图请求并把结果流式写到 path。返回 0/-1，err 写错误原因。 */
static int shot_stream_fd(int fd, const char *msg, const char *path, long *bytes, int *w, int *h, char *err, size_t errcap)
{
    char tmp[340];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { snprintf(err, errcap, "写 %s 失败", tmp); return -1; }
    struct shot_st st;
    memset(&st, 0, sizeof(st));
    st.f = f;
    if (ws_send_text(fd, msg) != 0) { fclose(f); snprintf(err, errcap, "发送失败"); return -1; }
    /* ws_recv_stream 一次只收完一帧就返回；连接上可能先来若干 Page 事件，
     * 所以要循环到"我们的回包"解码结束（或超时）为止。 */
    long n = 0;
    time_t t0 = time(NULL); int frames = 0;
    while (st.phase != 2 && st.phase != 3 && (time(NULL) - t0) < 90 && frames < 200) {
        n = ws_recv_stream(fd, shot_cb, &st, 5000);
        frames++;
        if (n == -2) break;
        if (n < 0) { if (st.phase == 0 && frames < 2) continue; break; }
    }
    logline("cdp: 截图收到 %d 帧，phase=%d，解码 %ld 字节", frames, st.phase, st.bytes);
    fclose(f);
    if (st.phase != 2) {
        if (st.phase == 3) snprintf(err, errcap, "写盘中断");
        else if (n == -2) snprintf(err, errcap, "浏览器关了连接");
        else if (n < 0) snprintf(err, errcap, "没等到截图回包（%d 帧）", frames);
        else if (st.frame_state == 2 || st.pn == 0) snprintf(err, errcap, "连接上来的都是事件帧，没有 id 回包");
        else snprintf(err, errcap, "回包里没有 data（%.110s）", st.head);
        unlink(path);
        return -1;
    }
    if (rename(tmp, path) != 0) { snprintf(err, errcap, "改名 %s 失败", path); unlink(tmp); return -1; }
    *bytes = st.bytes;
    png_size(st.ihdr, st.ih_n, w, h);
    return 0;
}

/* /cdp shot：单发版（自己开连接，id=1） */
int cdp_shot(char *out, size_t cap)
{
    char err[200] = "";
    const char *path = cdp_shot_path();
    long bytes = 0; int w = 0, h = 0;
    int fd = cdp_open_ws(err, sizeof(err));
    if (fd < 0) { snprintf(out, cap, "AI> WebSocket 连不上（%s）", err); return -1; }
    int rc = shot_stream_fd(fd, "{\"id\":1,\"method\":\"Page.captureScreenshot\",\"params\":{\"format\":\"png\"}}",
                            path, &bytes, &w, &h, err, sizeof(err));
    ws_close(fd);
    if (rc != 0) { logline("cdp: 截图失败 %s", err); snprintf(out, cap, "AI> 截图失败：%s", err); return -1; }
    logline("cdp: 截图 %ld 字节 %dx%d → %s", bytes, w, h, path);
    snprintf(out, cap, "AI> 截图已存 %s（%ld 字节，%dx%d）", path, bytes, w, h);
    return 0;
}

/* ---- 批量动作：一条命令里跑一串动作，只握一次手 ----
 * 语法 `/cdp do click:200 120;type:hello;key:enter;wait:300;nav:http://x/;eval:document.title;shot`
 * 与上一版（预编译所有消息一次性发出）的区别：现在按动作**逐步**发送，因此可以插入
 * wait（睡一下）和 nav（Page.navigate 后真轮询 readyState 到 complete 再继续），
 * 也能把 shot 拿到的截图直接落盘 —— 这些都是"先发后等"的模式做不到的。
 * 注意 AGO_CMD 会把 ',' 和 '|' 换成空格，所以 click:200,120 与 click:200 120 等价。 */
struct cdp_op {
    char kind;          /* t=type k=key c=click e=eval n=nav w=wait s=shot u=until z=size l=load q=sel p=tap */
    int x, y, ms;
    char arg[420];
};

/* 从 CDP 回包里取一个字符串字段（只处理 "key": "value" 这种简单形态，够用） */
static int json_value_of(const char *line, const char *key, char *out, size_t cap)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(line, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    if (*p != '"') return -1;
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < cap) out[o++] = *p++;
    out[o] = 0;
    return 0;
}

int cdp_batch(const char *script, char *out, size_t cap)
{
    struct cdp_op ops[16];
    int nop = 0;
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", script);
    char *save = NULL;
    for (char *a = strtok_r(buf, ";", &save); a && nop < 16; a = strtok_r(NULL, ";", &save)) {
        while (*a == ' ') a++;
        if (!a[0]) continue;
        struct cdp_op *o = &ops[nop];
        memset(o, 0, sizeof(*o));
        if (!strncmp(a, "type:", 5)) { o->kind = 't'; snprintf(o->arg, sizeof(o->arg), "%s", a + 5); nop++; }
        else if (!strncmp(a, "key:", 4)) { o->kind = 'k'; snprintf(o->arg, sizeof(o->arg), "%s", a + 4); nop++; }
        else if (!strncmp(a, "click:", 6)) {
            if (sscanf(a + 6, " %d %d", &o->x, &o->y) != 2 || o->x < 0 || o->y < 0) {
                snprintf(out, cap, "AI> click 坐标不合法：%.30s", a + 6); return -1;
            }
            o->kind = 'c'; nop++;
        } else if (!strncmp(a, "eval:", 5)) { o->kind = 'e'; snprintf(o->arg, sizeof(o->arg), "%s", a + 5); nop++; }
        else if (!strncmp(a, "nav:", 4)) { o->kind = 'n'; snprintf(o->arg, sizeof(o->arg), "%s", a + 4); nop++; }
        else if (!strncmp(a, "wait:", 5)) { o->kind = 'w'; o->ms = atoi(a + 5); nop++; }
        else if (!strncmp(a, "until:", 6)) { o->kind = 'u'; snprintf(o->arg, sizeof(o->arg), "%s", a + 6); nop++; }
        else if (!strncmp(a, "size:", 5)) {
            if (sscanf(a + 5, " %dx%d", &o->x, &o->y) != 2 || o->x < 64 || o->y < 64 || o->x > 8192 || o->y > 8192) {
                snprintf(out, cap, "AI> size 参数不合法（应为 宽x高，64~8192）：%.20s", a + 5); return -1;
            }
            o->kind = 'z'; nop++;
        }
        else if (!strcmp(a, "load")) { o->kind = 'l'; nop++; }
        else if (!strncmp(a, "sel:", 4)) { o->kind = 'q'; snprintf(o->arg, sizeof(o->arg), "%s", a + 4); nop++; }
        else if (!strncmp(a, "tap:", 4)) { o->kind = 'p'; snprintf(o->arg, sizeof(o->arg), "%s", a + 4); nop++; }
        else if (!strcmp(a, "shot")) { o->kind = 's'; nop++; }
        else { snprintf(out, cap, "AI> 不认识的动作：%.30s（支持 type:/key:/click:/tap:/eval:/nav:/wait:/until:/sel:/load:/size:/shot）", a); return -1; }
    }
    if (!nop) { snprintf(out, cap, "AI> 用法：/cdp do click:100 200;type:hi;nav:http://a/;wait:500;eval:document.title;shot"); return -1; }

    char err[200] = "";
    int fd = cdp_open_ws(err, sizeof(err));
    if (fd < 0) { snprintf(out, cap, "AI> WebSocket 连不上（%s）", err); return -1; }

    int id = 0, sent = 0, rc = 0;
    char last[4096] = "", note[256] = "";
    char report[4096] = "";   /* 每个动作一行结论：截图/回包是二进制，绝不能原样往界面糊 */
    for (int i = 0; i < nop; i++) {
        struct cdp_op *o = &ops[i];
        char msg[1024];
        if (o->kind == 'l') {
            /* 事件驱动等 load：先保证 Page 域开着，再等 Page.loadEventFired */
            snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Page.enable\"}", id + 1);
            if (cdp_send_wait(fd, msg, id + 1, last, sizeof(last)) != 0) { rc = -1; goto done; }
            id++; sent++;
            int frames = 0;
            char eerr[160] = "";
            if (cdp_wait_event(fd, "Page.loadEventFired", 4000, &frames, eerr, sizeof(eerr)) != 0) {
                snprintf(report + strlen(report), sizeof(report) - strlen(report), "  load 等待失败：%s\n", eerr);
            } else {
                snprintf(report + strlen(report), sizeof(report) - strlen(report), "  load 事件已到（跳过 %d 帧其他消息）\n", frames - 1);
            }
            continue;
        }
        if (o->kind == 'z') {
            /* 改视口：device metrics override，用来触发比真机屏更大的截图 */
            snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Emulation.setDeviceMetricsOverride\", \"params\": {\"width\": %d, \"height\": %d, \"deviceScaleFactor\": 1, \"mobile\": false}}", id + 1, o->x, o->y);
            if (cdp_send_wait(fd, msg, id + 1, last, sizeof(last)) != 0) { rc = -1; goto done; }
            g_dev_w = o->x; g_dev_h = o->y;     /* 记住，后续新连接自动回放 */
            id++; sent++;
            snprintf(report + strlen(report), sizeof(report) - strlen(report), "  视口改为 %dx%d\n", o->x, o->y);
            continue;
        }
        if (o->kind == 'p') {
            /* tap:<css>：不用手填坐标 —— 取元素 getBoundingClientRect 的中心再点。
             * 真机调试时坐标写死是最容易踩的坑（页面一改版就点空）。 */
            char css[420], esc[460], expr[560];
            jesc2(o->arg, css, sizeof(css));
            snprintf(expr, sizeof(expr), "JSON.stringify(document.querySelector('%s').getBoundingClientRect())", css);
            jesc2(expr, esc, sizeof(esc));
            snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Runtime.evaluate\", \"params\": {\"expression\": \"%s\", \"returnByValue\": true}}", id + 1, esc);
            if (cdp_send_wait(fd, msg, id + 1, last, sizeof(last)) != 0) { rc = -1; goto done; }
            id++; sent++;
            /* 回包里的 value 是转义过的 JSON：{\"x\":100,\"y\":200,...} */
            double gx = -1, gy = -1, gw = 0, gh = 0;
            const char *sx = strstr(last, "x\\\":"), *sy = strstr(last, "y\\\":"), *sw = strstr(last, "width\\\":"), *sh = strstr(last, "height\\\":");
            if (sx && sy && sw && sh) {
                /* 偏移量必须数准：x\": 占 4 字符，width\": 8，height\": 9 —— 差一位就会把首数字吃掉 */
                gx = atof(sx + 4); gy = atof(sy + 4); gw = atof(sw + 8); gh = atof(sh + 9);
            }
            logline("cdp: tap 回包 %.300s", last);
            if (gx < 0 || gy < 0 || gw <= 0 || gh <= 0) {
                rc = -1; snprintf(out, cap, "AI> tap 找不到元素或没有尺寸：%.40s", o->arg); goto done;
            }
            int cx = (int)(gx + gw / 2), cy = (int)(gy + gh / 2);
            snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Input.dispatchMouseEvent\", \"params\": {\"type\": \"mousePressed\", \"x\": %d, \"y\": %d, \"button\": \"left\", \"clickCount\": 1}}", id + 1, cx, cy);
            if (cdp_send_wait(fd, msg, id + 1, last, sizeof(last)) != 0) { rc = -1; goto done; }
            id++; sent++;
            snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Input.dispatchMouseEvent\", \"params\": {\"type\": \"mouseReleased\", \"x\": %d, \"y\": %d, \"button\": \"left\", \"clickCount\": 1}}", id + 1, cx, cy);
            if (cdp_send_wait(fd, msg, id + 1, last, sizeof(last)) != 0) { rc = -1; goto done; }
            id++; sent++;
            snprintf(report + strlen(report), sizeof(report) - strlen(report),
                     "  tap(%.30s) 点在 (%d,%d)〔元素 %.0fx%.0f @%.0f,%.0f〕\n", o->arg, cx, cy, gw, gh, gx, gy);
            continue;
        }
        if (o->kind == 'q') {
            /* sel:<css>：等一个元素出现（等价 until:!!document.querySelector(...)），省得手写 JS */
            int rounds = 0, ok = 0;
            char css[420], esc[460], expr[520];
            jesc2(o->arg, css, sizeof(css));
            snprintf(expr, sizeof(expr), "document.querySelector('%s')?1:0", css);
            jesc2(expr, esc, sizeof(esc));
            for (; rounds < 20; rounds++) {
                if (rounds) usleep(150000);
                snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Runtime.evaluate\", \"params\": {\"expression\": \"%s\", \"returnByValue\": true}}", id + 1, esc);
                if (cdp_send_wait(fd, msg, id + 1, last, sizeof(last)) != 0) { rc = -1; goto done; }
                id++; sent++;
                char v[64] = "";
                json_value_of(last, "value", v, sizeof(v));
                if (!strcmp(v, "1") || strstr(last, "\"value\":1")) { ok = 1; break; }
            }
            snprintf(report + strlen(report), sizeof(report) - strlen(report),
                     "  sel(%.32s) %s（%d 轮）\n", o->arg, ok ? "出现了" : "3s 内没出现", rounds + 1);
            continue;
        }
        if (o->kind == 'u') {
            /* until:<js>：轮询表达式直到为真。nav 只等 readyState=complete，
             * SPA 常常在 complete 之后才渲染，得靠谓词等。150ms/轮，最多 20 轮（约 3s）。 */
            int rounds = 0, ok = 0;
            char esc[400]; jesc2(o->arg, esc, sizeof(esc));
            for (; rounds < 20; rounds++) {
                if (rounds) usleep(150000);
                snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Runtime.evaluate\", \"params\": {\"expression\": \"%s\", \"returnByValue\": true}}", id + 1, esc);
                if (cdp_send_wait(fd, msg, id + 1, last, sizeof(last)) != 0) { rc = -1; goto done; }
                id++; sent++;
                char v[64] = "";
                json_value_of(last, "value", v, sizeof(v));
                int truthy = (!v[0] && strstr(last, "\"value\":true")) ||
                             (v[0] && strcmp(v, "false") && strcmp(v, "0") && strcmp(v, "null") && strcmp(v, "undefined"));
                if (truthy) { ok = 1; break; }
            }
            snprintf(report + strlen(report), sizeof(report) - strlen(report),
                     "  until(%.32s) = %s（%d 轮）\n", o->arg, ok ? "真" : "3s 内未变真", rounds + 1);
            continue;
        }
        switch (o->kind) {
        case 'w':
            if (o->ms > 0) {
                if (o->ms > 5000) o->ms = 5000;
                usleep((useconds_t)o->ms * 1000);
            }
            continue;
        case 't': {
            char esc[400]; jesc2(o->arg, esc, sizeof(esc));
            snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Input.insertText\", \"params\": {\"text\": \"%s\"}}", id + 1, esc);
            break;
        }
        case 'c':
            snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Input.dispatchMouseEvent\", \"params\": {\"type\": \"mousePressed\", \"x\": %d, \"y\": %d, \"button\": \"left\", \"clickCount\": 1}}", id + 1, o->x, o->y);
            break;
        case 'e': {
            char esc[400]; jesc2(o->arg, esc, sizeof(esc));
            snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Runtime.evaluate\", \"params\": {\"expression\": \"%s\", \"returnByValue\": true, \"awaitPromise\": true}}", id + 1, esc);
            break;
        }
        case 'n':
            goto do_nav;   /* 导航自己发 Page.enable + navigate 并等事件，不走通用发送 */
        case 's':
            snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Page.captureScreenshot\", \"params\": {\"format\": \"png\"}}", id + 1);
            break;
        case 'k': {
            const struct keyent *k = NULL;
            for (size_t j = 0; j < sizeof(KEYS) / sizeof(KEYS[0]); j++)
                if (!strcasecmp(KEYS[j].name, o->arg)) { k = &KEYS[j]; break; }
            if (!k) { snprintf(out, cap, "AI> 批量里不认识的键：%s", o->arg); rc = -1; goto done; }
            /* keyDown + keyUp 两条：先发 down，再发 up，两条都等回复 */
            snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Input.dispatchKeyEvent\", \"params\": {\"type\": \"keyDown\", \"key\": \"%s\", \"windowsVirtualKeyCode\": %d, \"nativeVirtualKeyCode\": %d}}", id + 1, k->key, k->vk, k->code);
            if (cdp_send_wait(fd, msg, id + 1, last, sizeof(last)) != 0) { rc = -1; goto done; }
            id++; sent++;
            snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Input.dispatchKeyEvent\", \"params\": {\"type\": \"keyUp\", \"key\": \"%s\", \"windowsVirtualKeyCode\": %d, \"nativeVirtualKeyCode\": %d}}", id + 1, k->key, k->vk, k->code);
            break;
        }
        default: continue;
        }

        if (o->kind == 's') {
            /* 截图走流式落盘：不占内存，4K 也不怕 */
            char serr[200] = "";
            long sbytes = 0; int sw = 0, sh = 0;
            if (shot_stream_fd(fd, msg, cdp_shot_path(), &sbytes, &sw, &sh, serr, sizeof(serr)) != 0) {
                snprintf(out, cap, "AI> 截图失败：%s", serr); rc = -1; goto done;
            }
            id++; sent++;
            snprintf(note, sizeof(note), "截图 %ld 字节 %dx%d → %s", sbytes, sw, sh, cdp_shot_path());
            snprintf(report + strlen(report), sizeof(report) - strlen(report), "  %s\n", note);
            logline("cdp: shot note=[%s] report=%zu", note, strlen(report));
            continue;
        }
        if (cdp_send_wait(fd, msg, id + 1, last, sizeof(last)) != 0) { rc = -1; goto done; }
        id++; sent++;

        /* click 的抬起、以及 nav 的加载轮询，都在回复之后补发 */
        if (o->kind == 'e') {
            char val[200] = "";
            json_value_of(last, "value", val, sizeof(val));
            if (val[0] && strlen(report) + strlen(val) < sizeof(report) - 60)
                snprintf(report + strlen(report), sizeof(report) - strlen(report), "  eval(%.32s) = %.120s\n", o->arg, val);
        }
        if (o->kind == 'c') {
            snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Input.dispatchMouseEvent\", \"params\": {\"type\": \"mouseReleased\", \"x\": %d, \"y\": %d, \"button\": \"left\", \"clickCount\": 1}}", id + 1, o->x, o->y);
            if (cdp_send_wait(fd, msg, id + 1, last, sizeof(last)) != 0) { rc = -1; goto done; }
            id++; sent++;
        }
        do_nav:
        if (o->kind == 'n') {
            /* 先开 Page 域，事件才有来源 */
            snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Page.enable\"}", id + 1);
            if (cdp_send_wait(fd, msg, id + 1, last, sizeof(last)) != 0) { rc = -1; goto done; }
            id++; sent++;
            snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Page.navigate\", \"params\": {\"url\": \"%s\"}}", id + 1, o->arg);
            if (cdp_send_wait(fd, msg, id + 1, last, sizeof(last)) != 0) { rc = -1; goto done; }
            id++; sent++;
            /* 等 Page.loadEventFired 事件（真实 load 时刻），拿不到再退回 readyState 轮询 */
            int frames = 0;
            char eerr[160] = "";
            if (cdp_wait_event(fd, "Page.loadEventFired", 6000, &frames, eerr, sizeof(eerr)) == 0) {
                snprintf(report + strlen(report), sizeof(report) - strlen(report),
                         "  nav 完成（Page.loadEventFired，跳过 %d 帧）\n", frames - 1);
            } else {
                int rounds = 0, done = 0;
                for (; rounds < 34; rounds++) {
                    if (rounds) usleep(120000);
                    snprintf(msg, sizeof(msg), "{\"id\": %d, \"method\": \"Runtime.evaluate\", \"params\": {\"expression\": \"document.readyState\", \"returnByValue\": true}}", id + 1);
                    if (cdp_send_wait(fd, msg, id + 1, last, sizeof(last)) != 0) { rc = -1; goto done; }
                    id++; sent++;
                    char rs[64] = "";
                    json_value_of(last, "value", rs, sizeof(rs));
                    if (!strcmp(rs, "complete")) { done = 1; break; }
                }
                snprintf(report + strlen(report), sizeof(report) - strlen(report),
                         "  nav 完成（没等到 load 事件，退回 readyState 轮询，%d 轮）\n", rounds + 1);
                (void)done;
            }
        }
    }
    logline("cdp: 批量报告 %zu 字节 / out 上限 %zu", strlen(report), cap);
    if (report[0])
        snprintf(out, cap, "AI> 批量完成：%d 个动作 / %d 条消息（同一连接）\n%s", nop, sent, report);
    else if (strlen(last) <= 480)
        snprintf(out, cap, "AI> 批量完成：%d 个动作 / %d 条消息（同一连接）\n%s", nop, sent, last);
    else
        snprintf(out, cap, "AI> 批量完成：%d 个动作 / %d 条消息（同一连接，末条回包 %zu 字节，太大不显示）",
                 nop, sent, strlen(last));
done:
    ws_close(fd);
    return rc;
}
